/* SPDX-License-Identifier: MIT */
/*
 * open-ms2130-flash: write, verify and back up MS2130 / MS2131 / MS2130S firmware over USB.
 *
 * open-ms2130 has vendor requests that move whole flash pages (see ep0_vendor_request() in
 * src/usb_hid.c). Older versions, stock firmware and the mask ROM loaders only have the HID
 * protocol of ms213x_flash, 6 bytes per write and 8 per read. The tool uses whichever the card
 * answers. HID protocol facts: https://github.com/steve-m/ms213x_flash
 *
 * The chips have no known ID register, and all three boards accept each other's bytes. So the
 * tool compares the USB ID the card enumerates with against the one in the image's own device
 * descriptors (stock images have them too) and writes nothing unless they agree.
 *
 * Linux/macOS: libusb. Windows (`make flash-tool-win`): the Windows HID driver that already
 * serves the card, so no libusb, no Zadig and no driver change. That driver only passes feature
 * reports on, no vendor requests, so the Windows build uses the HID protocol for every card.
 *
 * A card that runs open-ms2130 with the reload command (HID 0xA4, src/reload.h, src/restart.h)
 * starts the new image without a replug: see start_image().
 */
#if defined(_WIN32) && !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0601
#endif
#include <getopt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <wchar.h>
#include <wctype.h>
#define strcasecmp _stricmp
#else
#include <strings.h>
#ifndef FLASH_SIM_HIDCLASS
#include <libusb.h>
#endif
#endif

#define VID         0x345F
#define VID_ROM     0x534D      /* the mask ROM's own USB device, 534d:2130 */
#define PID_ROM     0x2130
#define PID_ROM_S   0x0001      /* that of an MS2130S: 345f:0001 */

/* Is this the ROM loader of a card with that product ID? */
static int is_rom_of(uint16_t pid, uint16_t v, uint16_t p) {
    return pid == 0x2132 ? v == VID && p == PID_ROM_S : v == VID_ROM && p == PID_ROM;
}
#define HEADER_LEN  0x30u
#define PAGE        256u
#define FLASH_LEN   0x10000u    /* MS2130 / MS2131: the image and the MS2131's serial number */
#define S_IMAGE_LEN 0x18034u    /* MS2130S: header, 96 KB code, two checksums */
#define BUF_LEN     0x18100u
#define READ_MAX    1024u
#define SERIAL_ADDR 0xFC40u     /* MS2131 cards: their serial number, 8 bytes of 0..9 */

#define REQ_BEGIN   1
#define REQ_WRITE   2
#define REQ_READ    3
#define REQ_STATUS  4
#define ST_DONE     2

#define TIMEOUT       2000
#define ERASE_TIMEOUT 15000     /* the ROM erases the whole chip before it answers */

#define DIR_OUT 0x00            /* bmRequestType bit 7 */
#define DIR_IN  0x80

struct board { uint16_t pid; uint8_t s; const char *name; };
static const struct board boards[] = {
    { 0x2130, 0, "MS2130" },
    { 0x2131, 0, "MS2131" },
    { 0x2132, 1, "MS2130S" },
};
#define NBOARDS (sizeof boards / sizeof *boards)

struct card {
    uint8_t s;                  /* an MS2130S type chip */
    const struct board *board;  /* what it enumerates as; NULL = ROM loader, which can't tell */
};

struct image {
    uint8_t d[BUF_LEN];         /* padded with 0xFF */
    unsigned len;               /* of the file */
    uint8_t s;
    uint16_t pid;               /* 0 = none found */
};

static struct card card;
static int listed;              /* scan_cards(): cards with that product ID, whatever their serial number */
static char card_sn[64];        /* its USB serial number: how start_image() knows it again */
static int card_open_fw;        /* HID_ONLY: its manufacturer string is open-ms2130's */

static const struct board *board_by_pid(uint16_t pid) {
    for (unsigned i = 0; i < NBOARDS; i++) if (boards[i].pid == pid) return &boards[i];
    return NULL;
}

static const struct board *board_by_name(const char *name) {
    for (unsigned i = 0; i < NBOARDS; i++) if (!strcasecmp(boards[i].name, name)) return &boards[i];
    return NULL;
}

#ifdef _WIN32
static double now(void) {
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return (double)t.QuadPart / (double)f.QuadPart;
}

static void pause_ms(unsigned ms) { Sleep(ms); }

/* A new file only: "x" in the mode is not known to every Windows C library */
static FILE *create_new(const char *name) {
    int fd = _open(name, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
    return fd < 0 ? NULL : _fdopen(fd, "wb");
}
#else
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static void pause_ms(unsigned ms) {
    nanosleep(&(struct timespec){ .tv_nsec = (long)ms * 1000000 }, NULL);
}

static FILE *create_new(const char *name) { return fopen(name, "wbx"); }
#endif

static void progress(const char *what, unsigned done, unsigned total) {
    static int last = -1;
    int pct = (int)(done * 100u / total);
    if (pct == last) return;
    last = done == total ? -1 : pct;
    fprintf(stderr, "\r%s %3d%%%s", what, pct, done == total ? "\n" : "");
}

/* --- device --- */

static int find_card(uint16_t vid, uint16_t pid, struct card *c) {
    c->board = vid == VID ? board_by_pid(pid) : NULL;
    c->s = c->board ? c->board->s : vid == VID;
    return c->board || (vid == VID && pid == 0x0001) || (vid == 0x534D && pid == 0x2130);
}

/*
 * The transport, one of two:
 *   usb_init                 once, before anything else
 *   open_card / close_card   find the one card (-s SERIAL), print what it is, fill in `card`,
 *                            and keep it for this program until close_card
 *   hid_set / hid_get        one 8-byte HID feature report to / from the card; 0 or an error < 0
 *   vendor                   one vendor request of the fast protocol; bytes moved or an error < 0
 *   usb_strerror             the text for an error
 *   HID_ONLY                 1 = there are no vendor requests, so no fast protocol
 * and for start_image(), which lets the card restart and looks for it again:
 *   card_gone                whether an error of hid_set says that the card has left USB
 *   release_card             let go of the card as close_card does; scan_cards still works after
 *   scan_cards               a new listing: how many cards have this product ID and the serial
 *                            number of the opened card (a card without one counts for a card
 *                            without one), and how many ROM loaders there are; -1 = no listing
 *   LEFT_BY_LISTING          1 = card_gone alone is no proof: the card has left when a listing
 *                            is without it
 */
#if defined(_WIN32) || defined(FLASH_SIM_HIDCLASS)

/*
 * A HID class driver between the tool and the card (Windows: hidclass.sys). It only passes on
 * reports that fit the card's report descriptor: the buffer is always the report ID and the
 * data, with ID 0 for a descriptor without IDs, which the driver then leaves off the wire. So
 * open-ms2130 (ID 1) gets 9 bytes, the stock firmware of the MS2130 and MS2131 (no ID) gets 8,
 * as from the libusb build. Vendor requests don't get through at all.
 */
#define HID_ONLY        1
#define LEFT_BY_LISTING 1
#define REPORT_MAX      65
#define ERR_IO          (-0x20000000)   /* below every -(Win32 error code) */
#define ERR_BUSY        (-0x20000001)
#define ERR_UNSUPPORTED (-0x20000002)

static uint8_t feat_id;         /* from the report descriptor, 0 = it has no report IDs */
static unsigned feat_len = 9;   /* the ID and the data */

#ifdef FLASH_SIM_HIDCLASS       /* tests/flash_tool_test.c is the driver and the card */
static int usb_init(void);
static int open_card(const char *serial);
static void close_card(void);
static int os_feature(int get, uint8_t *report, unsigned len, unsigned timeout);
static const char *usb_strerror(int r);
static int card_gone(int r);
static void release_card(void);
static int scan_cards(uint16_t pid, int *roms);
#else

#ifndef IOCTL_HID_GET_FEATURE /* hidclass.h, not always installed with the user-mode headers */
#define IOCTL_HID_GET_FEATURE CTL_CODE(FILE_DEVICE_KEYBOARD, 100, METHOD_OUT_DIRECT, FILE_ANY_ACCESS)
#define IOCTL_HID_SET_FEATURE CTL_CODE(FILE_DEVICE_KEYBOARD, 100, METHOD_IN_DIRECT, FILE_ANY_ACCESS)
#endif

static HANDLE devh = INVALID_HANDLE_VALUE;
static HANDLE device_mutex;
static int claimed;

static int usb_init(void) { return 0; }

static const char *usb_strerror(int r) {
    static char msg[256];
    if (r == ERR_IO) return "the reply has the wrong length";
    if (r == ERR_BUSY) return "another open-ms2130 program is using the card. Wait until it is done, or close it";
    if (r == ERR_UNSUPPORTED) return "the Windows HID driver has no vendor requests";
    if (-r == ERROR_SHARING_VIOLATION)
        return "another program has the card's HID interface open (llmon's settings window, open-ms2130-ctl watch,"
               " ms2130_reg?). Close it and try again";
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, (DWORD)-r,
                             0, msg, sizeof msg, NULL);
    while (n && (msg[n - 1] == '\n' || msg[n - 1] == '\r' || msg[n - 1] == '.')) msg[--n] = 0;
    if (!n) snprintf(msg, sizeof msg, "Windows error %d", -r);
    return msg;
}

static int last_error(void) {
    DWORD e = GetLastError();
    return -(int)(e ? e : ERROR_GEN_FAILURE);
}

/* One feature report with a timeout: the handle is overlapped, so a card that stops answering
 * can't hang the tool (HidD_SetFeature / HidD_GetFeature would block without limit). */
static int os_feature(int get, uint8_t *report, unsigned len, unsigned timeout) {
    OVERLAPPED ov;
    DWORD got = 0, err = 0;
    memset(&ov, 0, sizeof ov);
    if (!(ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL))) return last_error();
    BOOL ok = get ? DeviceIoControl(devh, IOCTL_HID_GET_FEATURE, report, len, report, len, &got, &ov)
                  : DeviceIoControl(devh, IOCTL_HID_SET_FEATURE, report, len, NULL, 0, &got, &ov);
    if (!ok && (err = GetLastError()) == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, timeout) != WAIT_OBJECT_0) {
            CancelIoEx(devh, &ov);
            GetOverlappedResult(devh, &ov, &got, TRUE); /* the buffer is ours again only after this */
            err = ERROR_TIMEOUT;
        } else err = GetOverlappedResult(devh, &ov, &got, FALSE) ? 0 : GetLastError();
    }
    CloseHandle(ov.hEvent);
    return err ? -(int)err : 0;
}

/* The lock that open-ms2130-ctl and llmon take for each command, see docs/DEVELOPMENT.md.
 * Held here from open_card to close_card. */
static HANDLE open_mutex(const wchar_t *path) {
    uint64_t hash = UINT64_C(14695981039346656037);
    char name[64];
    for (; *path; ++path) {
        wchar_t c = *path;
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        hash = (hash ^ c) * UINT64_C(1099511628211);
    }
    snprintf(name, sizeof name, "Local\\open-ms2130-hid-%016llx", (unsigned long long)hash);
    return CreateMutexA(NULL, FALSE, name);
}

static void utf8_of(const wchar_t *w, char *out, int n) {
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, n, NULL, NULL)) out[0] = 0;
}

/* The length and ID of the feature report of the HID collection behind h. 0 = the collection
 * has no feature report that holds 8 bytes, so it is not the one to use. -1 = Windows did not
 * say: the caller must not go on as if the collection were not there. */
static int feature_shape(HANDLE h, uint8_t *id) {
    PHIDP_PREPARSED_DATA pp;
    HIDP_CAPS caps;
    int len = -1;
    if (!HidD_GetPreparsedData(h, &pp)) return -1;
    if (HidP_GetCaps(pp, &caps) != HIDP_STATUS_SUCCESS) {
        /* len stays -1 */
    } else if (caps.FeatureReportByteLength < 9 || caps.FeatureReportByteLength > REPORT_MAX) {
        len = 0;
    } else if (caps.NumberFeatureValueCaps) {
        USHORT n = caps.NumberFeatureValueCaps;
        HIDP_VALUE_CAPS *v = calloc(n, sizeof *v);
        if (v && HidP_GetValueCaps(HidP_Feature, v, &n, pp) == HIDP_STATUS_SUCCESS && n) {
            *id = v[0].ReportID;
            len = caps.FeatureReportByteLength;
        }
        free(v);
    } else if (caps.NumberFeatureButtonCaps) {
        USHORT n = caps.NumberFeatureButtonCaps;
        HIDP_BUTTON_CAPS *b = calloc(n, sizeof *b);
        if (b && HidP_GetButtonCaps(HidP_Feature, b, &n, pp) == HIDP_STATUS_SUCCESS && n) {
            *id = b[0].ReportID;
            len = caps.FeatureReportByteLength;
        }
        free(b);
    } else {
        *id = 0;                /* only padding in it: nothing more to ask, and no ID known */
        len = caps.FeatureReportByteLength;
    }
    HidD_FreePreparsedData(pp);
    return len;
}

/* The USB ID in a device path ("...vid_345f&pid_2131..."), for a device that does not answer */
static int path_ids(const wchar_t *path, unsigned *vid, unsigned *pid) {
    wchar_t low[sizeof "vid_0000&pid_0000"];
    for (; *path; path++) {
        size_t i;
        for (i = 0; i < sizeof "vid_0000&pid_0000" - 1 && path[i]; i++) low[i] = (wchar_t)towlower((wint_t)path[i]);
        low[i] = 0;
        if (swscanf(low, L"vid_%4x&pid_%4x", vid, pid) == 2) return 1;
    }
    return 0;
}

static void close_card(void) {
    if (claimed) ReleaseMutex(device_mutex);
    claimed = 0;
    if (device_mutex) CloseHandle(device_mutex);
    device_mutex = NULL;
    if (devh != INVALID_HANDLE_VALUE) CloseHandle(devh);
    devh = INVALID_HANDLE_VALUE;
}

/* The handle is the only one allowed on the interface, and Windows may not be done with a device
 * that has left while one is open. So start_image() closes it, and the lock with it, before it
 * looks for the card again. */
static void release_card(void) { close_card(); }

/* Windows has many errors for a device that has left, and which one comes is not written down
 * anywhere. So every error but a timeout ends the wait on the handle; a card that is still
 * there after one is found out by the listings (LEFT_BY_LISTING). */
static int card_gone(int r) {
    return r < 0 && -r != ERROR_TIMEOUT && -r != ERROR_SEM_TIMEOUT && -r != ERROR_OPERATION_ABORTED;
}

/* Opens nothing for reports, so it also works while this program holds the card. An interface
 * that does not answer is in neither number: Windows may still be setting the card up, and
 * the caller asks again. */
static int scan_cards(uint16_t pid, int *roms) {
    GUID guid;
    SP_DEVICE_INTERFACE_DATA ifd = { .cbSize = sizeof ifd };
    int same = 0;
    *roms = listed = 0;
    HidD_GetHidGuid(&guid);
    HDEVINFO set = SetupDiGetClassDevsW(&guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return -1;
    for (DWORD i = 0;; i++) {
        SP_DEVICE_INTERFACE_DETAIL_DATA_W *d;
        HIDD_ATTRIBUTES a = { .Size = sizeof a };
        wchar_t w[128];
        char sn[64] = "";
        DWORD need = 0;
        if (!SetupDiEnumDeviceInterfaces(set, NULL, &guid, i, &ifd)) {
            if (GetLastError() != ERROR_NO_MORE_ITEMS) same = -1;
            break;
        }
        SetupDiGetDeviceInterfaceDetailW(set, &ifd, NULL, 0, &need, NULL);
        if (!need || !(d = malloc(need))) { same = -1; break; }
        d->cbSize = sizeof *d;
        if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, d, need, NULL, NULL)) { free(d); same = -1; break; }
        HANDLE h = CreateFileW(d->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        free(d);
        if (h == INVALID_HANDLE_VALUE) continue;
        if (!HidD_GetAttributes(h, &a)) {
            /* not answering */
        } else if (is_rom_of(pid, a.VendorID, a.ProductID)) {
            ++*roms;
        } else if (a.VendorID == VID && a.ProductID == pid) {
            listed++;
            /* The string comes from the card itself, so a card that has one and is not ready
             * to give it does not count yet */
            if (HidD_GetSerialNumberString(h, w, sizeof w)) utf8_of(w, sn, sizeof sn);
            if (!strcmp(sn, card_sn)) same++;
        }
        CloseHandle(h);
    }
    SetupDiDestroyDeviceInfoList(set);
    return same;
}

/* All from one listing, and a listing that fails opens nothing. The card is then opened
 * without sharing: no other program can send it reports until close_card. */
static int open_card(const char *serial) {
    GUID guid;
    SP_DEVICE_INTERFACE_DATA ifd = { .cbSize = sizeof ifd };
    SP_DEVICE_INTERFACE_DETAIL_DATA_W *pick = NULL;
    int count = 0, err = 0, unsure = 0;
    HidD_GetHidGuid(&guid);
    HDEVINFO set = SetupDiGetClassDevsW(&guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "Cannot list HID devices: %s\n", usb_strerror(last_error()));
        return -1;
    }
    for (DWORD i = 0;; i++) {
        SP_DEVICE_INTERFACE_DETAIL_DATA_W *d;
        HIDD_ATTRIBUTES a = { .Size = sizeof a };
        struct card c;
        wchar_t w[128];
        char mf[64] = "", name[64] = "", sn[64] = "";
        uint8_t id = 0;
        int len;
        DWORD need = 0;
        if (!SetupDiEnumDeviceInterfaces(set, NULL, &guid, i, &ifd)) {
            if (GetLastError() != ERROR_NO_MORE_ITEMS) err = last_error();
            break;
        }
        SetupDiGetDeviceInterfaceDetailW(set, &ifd, NULL, 0, &need, NULL);
        if (!need || !(d = malloc(need))) { err = need ? -(int)ERROR_NOT_ENOUGH_MEMORY : last_error(); break; }
        d->cbSize = sizeof *d;
        if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, d, need, NULL, NULL)) { err = last_error(); free(d); break; }
        /* No access rights: enough for the attribute and string queries, and never refused */
        HANDLE h = CreateFileW(d->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE || !HidD_GetAttributes(h, &a)) {
            /* Not answering. If its path says it is a card, it must not be left out of the
             * count: another card would then look like the only one. */
            unsigned vid, pid;
            if (path_ids(d->DevicePath, &vid, &pid) && find_card((uint16_t)vid, (uint16_t)pid, &c)) unsure = 1;
            len = 0;
        } else if (!find_card(a.VendorID, a.ProductID, &c)) {
            len = 0;
        } else if ((len = feature_shape(h, &id)) < 0) {
            unsure = 1;
        }
        if (len <= 0) {
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            free(d);
            if (unsure) break;
            continue;
        }
        if (HidD_GetManufacturerString(h, w, sizeof w)) utf8_of(w, mf, sizeof mf);
        if (HidD_GetProductString(h, w, sizeof w)) utf8_of(w, name, sizeof name);
        /* With -s, a card that does not give its serial number could be the one that was asked
         * for, or the second of two with that number: not to be left out either. Without -s
         * the number is only used to know the card again after a restart. */
        if (HidD_GetSerialNumberString(h, w, sizeof w)) utf8_of(w, sn, sizeof sn);
        else if (serial) unsure = 2;
        CloseHandle(h);
        if (unsure) { free(d); break; }
        fprintf(stderr, "%s: %s %s\n", c.board ? c.board->name : "ROM loader", mf, name);
        if ((serial && strcmp(serial, sn)) || (count++, pick)) { free(d); continue; }
        pick = d;
        card = c;
        memcpy(card_sn, sn, sizeof card_sn);
        card_open_fw = !strcmp(mf, "open-ms2130");
        feat_id = id;
        feat_len = (unsigned)len;
    }
    SetupDiDestroyDeviceInfoList(set);
    if (err) {
        fprintf(stderr, "Cannot list HID devices: %s\n", usb_strerror(err));
        free(pick);
        return -1;
    }
    if (unsure) {
        fprintf(stderr, unsure == 2
            ? "A card is connected that Windows gives no serial number for, so it is not certain which\n"
              "card -s means. Nothing was opened. Unplug the other cards or replug this one.\n"
            : "A card is connected that Windows gives no HID report details for, so it is not certain\n"
              "which card would be used. Nothing was opened. Unplug the other cards or replug this one.\n");
        free(pick);
        return -1;
    }
    if (count != 1) {
        fprintf(stderr, count ? "Several cards match. Choose one with -s SERIAL.\n" : "No matching card or ROM loader found\n");
        free(pick);
        return -1;
    }
    devh = CreateFileW(pick->DevicePath, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (devh == INVALID_HANDLE_VALUE) err = last_error();
    else if (!(device_mutex = open_mutex(pick->DevicePath))) err = last_error();
    else {
        DWORD r = WaitForSingleObject(device_mutex, 3000);
        if (r == WAIT_TIMEOUT) err = ERR_BUSY;
        else if (r == WAIT_FAILED) err = last_error();
        else claimed = 1;       /* WAIT_ABANDONED also grants ownership */
    }
    free(pick);
    if (err) {
        fprintf(stderr, "Cannot open the card's HID interface: %s\n", usb_strerror(err));
        close_card();
        return -1;
    }
    return 0;
}

#endif /* Windows */

static int hid_set(const uint8_t cmd[8], unsigned timeout) {
    uint8_t b[REPORT_MAX] = { 0 };
    b[0] = feat_id;
    memcpy(b + 1, cmd, 8);
    return os_feature(0, b, feat_len, timeout);
}

static int hid_get(uint8_t resp[8]) {
    uint8_t b[REPORT_MAX] = { 0 };
    b[0] = feat_id;
    int r = os_feature(1, b, feat_len, TIMEOUT);
    if (r) return r;
    memcpy(resp, b + 1, 8);
    return 0;
}

static int vendor(uint8_t dir, uint8_t req, uint16_t value, uint8_t *buf, uint16_t len, unsigned timeout) {
    (void)dir; (void)req; (void)value; (void)buf; (void)len; (void)timeout;
    return ERR_UNSUPPORTED;
}

#else /* libusb */

#define HID_ONLY 0
#define LEFT_BY_LISTING 0

static libusb_device_handle *devh;
static int iface;

static int usb_init(void) { return libusb_init(NULL); }
static const char *usb_strerror(int r) { return libusb_strerror((enum libusb_error)r); }

static int vendor(uint8_t dir, uint8_t req, uint16_t value, uint8_t *buf, uint16_t len, unsigned timeout) {
    return libusb_control_transfer(devh, (uint8_t)(dir | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_INTERFACE),
                                   req, value, (uint16_t)iface, buf, len, timeout);
}

/* The MS2130S chips put the report ID in front of the 8 data bytes, the others leave it out */
static int hid_set(const uint8_t cmd[8], unsigned timeout) {
    uint8_t b[9] = { 1 };
    uint16_t n = card.s ? 9 : 8;
    memcpy(b + n - 8, cmd, 8);
    int r = libusb_control_transfer(devh, LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE | LIBUSB_ENDPOINT_OUT,
                                    9, 0x0301, (uint16_t)iface, b, n, timeout);
    return r == n ? 0 : r < 0 ? r : LIBUSB_ERROR_IO;
}

static int hid_get(uint8_t resp[8]) {
    uint8_t b[64];
    int skip = card.s ? 1 : 0;
    int r = libusb_control_transfer(devh, LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE | LIBUSB_ENDPOINT_IN,
                                    1, 0x0301, (uint16_t)iface, b, card.s ? sizeof b : 8, TIMEOUT);
    if (r < 8 + skip) return r < 0 ? r : LIBUSB_ERROR_IO;
    memcpy(resp, b + skip, 8);
    return 0;
}

/* The interface with the 0x84 interrupt endpoint is HID on both the firmware and the ROM loader;
 * find it by class so that stock, open-ms2130 and the ROM all work. */
static int find_hid(libusb_device *dev) {
    struct libusb_config_descriptor *c;
    int n = -1;
    if (libusb_get_active_config_descriptor(dev, &c)) return -1;
    for (int i = 0; i < c->bNumInterfaces; i++)
        if (c->interface[i].num_altsetting && c->interface[i].altsetting[0].bInterfaceClass == LIBUSB_CLASS_HID)
            n = c->interface[i].altsetting[0].bInterfaceNumber;
    libusb_free_config_descriptor(c);
    return n;
}

static int open_card(const char *serial) {
    libusb_device **list;
    libusb_device_handle *found = NULL;
    int count = 0, unsure = 0;
    ssize_t n = libusb_get_device_list(NULL, &list);
    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor dd;
        libusb_device_handle *h;
        struct card c;
        char mf[64] = "", name[64] = "", sn[64] = "";
        if (libusb_get_device_descriptor(list[i], &dd) || !find_card(dd.idVendor, dd.idProduct, &c)) continue;
        int r = libusb_open(list[i], &h);
        /* A card that cannot be opened, or that does not give the serial number -s asks about,
         * must not be left out of the count: another card would then look like the only one. */
        if (r) { fprintf(stderr, "Found a card but cannot open it: %s\n", usb_strerror(r)); unsure = 1; break; }
        if (dd.iManufacturer) libusb_get_string_descriptor_ascii(h, dd.iManufacturer, (unsigned char *)mf, sizeof mf);
        if (dd.iProduct) libusb_get_string_descriptor_ascii(h, dd.iProduct, (unsigned char *)name, sizeof name);
        fprintf(stderr, "%s: %s %s\n", c.board ? c.board->name : "ROM loader", mf, name);
        /* read without -s too: the number is how the card is known again after a restart */
        if (dd.iSerialNumber
            && (r = libusb_get_string_descriptor_ascii(h, dd.iSerialNumber, (unsigned char *)sn, sizeof sn)) < 0
            && serial) {
            fprintf(stderr, "Cannot read this card's serial number: %s\n", usb_strerror(r));
            libusb_close(h);
            unsure = 1;
            break;
        }
        if (serial && strcmp(serial, sn)) { libusb_close(h); continue; }
        count++;
        if (found) { libusb_close(h); continue; }
        found = h;
        card = c;
        memcpy(card_sn, sn, sizeof card_sn);
        iface = find_hid(list[i]);
    }
    if (n >= 0) libusb_free_device_list(list, 1);
    if (unsure) {
        fprintf(stderr, "So it is not certain which card would be used. Nothing was opened.\n"
                        "Unplug the other cards or replug this one.\n");
        if (found) libusb_close(found);
        return -1;
    }
    if (count != 1) {
        fprintf(stderr, count ? "Several cards match. Choose one with -s SERIAL.\n" : "No matching card or ROM loader found\n");
        if (found) libusb_close(found);
        return -1;
    }
    devh = found;
    if (iface < 0) { fprintf(stderr, "The card has no HID interface\n"); return -1; }
    libusb_set_auto_detach_kernel_driver(devh, 1);
    int r = libusb_claim_interface(devh, iface);
    if (r) fprintf(stderr, "\nClaiming the HID interface failed: %s\n", usb_strerror(r));
    return r ? -1 : 0;
}

static void release_card(void) {
    if (devh) { libusb_release_interface(devh, iface); libusb_close(devh); }
    devh = NULL;
}

static void close_card(void) {
    release_card();
    libusb_exit(NULL);
}

static int card_gone(int r) { return r == LIBUSB_ERROR_NO_DEVICE; }

static int scan_cards(uint16_t pid, int *roms) {
    libusb_device **list;
    int same = 0;
    /* Without hotplug events (e.g. in a container), the original context can keep
       listing the disconnected device. A new context enumerates the current bus. */
    libusb_context *ctx = NULL;
    *roms = listed = 0;
    if (libusb_init(&ctx) < 0) return -1;
    ssize_t n = libusb_get_device_list(ctx, &list);
    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor dd;
        libusb_device_handle *h;
        char sn[64] = "";
        if (libusb_get_device_descriptor(list[i], &dd)) continue;
        if (is_rom_of(pid, dd.idVendor, dd.idProduct)) { ++*roms; continue; }
        if (dd.idVendor != VID || dd.idProduct != pid) continue;
        listed++;
        if (libusb_open(list[i], &h)) continue;
        if (dd.iSerialNumber) libusb_get_string_descriptor_ascii(h, dd.iSerialNumber, (unsigned char *)sn, sizeof sn);
        libusb_close(h);
        if (!strcmp(sn, card_sn)) same++;
    }
    if (n >= 0) libusb_free_device_list(list, 1);
    libusb_exit(ctx);
    return n < 0 ? -1 : same;
}

#endif

static int fail(const char *what, int r) {
    fprintf(stderr, "\n%s failed: %s\n", what, r < 0 ? usb_strerror(r) : "short transfer");
    return -1;
}

/* --- whole-page vendor requests --- */

static int fast_state(void) {
    uint8_t s[8];
    int r = vendor(DIR_IN, REQ_STATUS, 0, s, sizeof s, TIMEOUT);
    if (r != (int)sizeof s || s[0] != 'O' || s[1] != 'F' || s[2] != 1) return -1;
    return s[3];
}

static int page_blank(const uint8_t *p) {
    for (unsigned i = 0; i < PAGE; i++) if (p[i] != 0xFF) return 0;
    return 1;
}

static int fast_write(uint8_t *img, unsigned len, uint16_t pid) {
    unsigned pages = (len + PAGE - 1u) / PAGE;
    int r = vendor(DIR_OUT, REQ_BEGIN, pid, NULL, 0, ERASE_TIMEOUT);
    if (r < 0) return fail("Starting the update", r);
    for (unsigned n = 1; n <= pages; n++) {
        /* The header goes last, so that a replug after a break starts the ROM loader and not
         * half an image. An MS2130S wants the pages in order and does this by itself. */
        unsigned p = card.s ? n - 1u : n % pages;
        if (card.s || !page_blank(img + p * PAGE)) {
            r = vendor(DIR_OUT, REQ_WRITE, (uint16_t)p, img + p * PAGE, PAGE, TIMEOUT);
            if (r != (int)PAGE) {
                fprintf(stderr, "\nAt page %u of %u: ", p, pages);
                return fail("writing", r);
            }
        }
        progress("Writing  ", n, pages);
    }
    if (card.s && fast_state() != ST_DONE) {
        fprintf(stderr, "The card did not accept the finished image\n");
        return -1;
    }
    return 0;
}

static int fast_read(uint8_t *buf, unsigned len) {
    len = (len + PAGE - 1u) / PAGE * PAGE;
    for (unsigned off = 0; off < len;) {
        unsigned n = len - off;
        if (n > READ_MAX) n = READ_MAX;
        int r = vendor(DIR_IN, REQ_READ, (uint16_t)(off / PAGE), buf + off, (uint16_t)n, TIMEOUT);
        if (r != (int)n) return fail("Reading", r);
        off += n;
        progress("Reading  ", off, len);
    }
    return 0;
}

/* --- the HID protocol --- */

static int sfr_mod(uint8_t sfr, uint8_t clear, uint8_t set) {
    uint8_t v[8];
    int r = hid_set((uint8_t[8]){ 0xC5, sfr }, TIMEOUT);
    if (!r) r = hid_get(v);
    if (!r) r = hid_set((uint8_t[8]){ 0xC6, sfr, (uint8_t)((v[2] & ~clear) | set) }, TIMEOUT);
    return r;
}

/* Hand the flash pins to the SPI controller, in the order ms213x_flash uses */
static int hid_setup(void) {
    int r = hid_set((uint8_t[8]){ 0xB6, 0xF0, 0x1F, 0x00 }, TIMEOUT);
    if (!r) r = sfr_mod(0xB0, 0x1C, 0x20);
    if (!r) r = sfr_mod(0xA0, 0x00, 0x1C);
    if (!r) r = hid_set((uint8_t[8]){ 0xB6, 0xF0, 0x1F, 0x10 }, TIMEOUT);
    return r ? fail("Setting up the flash pins", r) : 0;
}

static int hid_page_cmd(uint8_t op, unsigned page) {
    return hid_set((uint8_t[8]){ op, 1, (uint8_t)(page >> 8), (uint8_t)page, 0, PAGE >> 8, 0 }, TIMEOUT);
}

static int hid_read(uint8_t *buf, unsigned addr, unsigned len) {
    unsigned pages = (len + PAGE - 1u) / PAGE;
    for (unsigned p = 0; p < pages; p++) {
        int r = hid_page_cmd(0xF7, addr / PAGE + p);
        for (unsigned off = 0; !r && off < PAGE; off += 8) {
            r = hid_set((uint8_t[8]){ 0xF7, 0, 0, 0, 0, 0, (uint8_t)off }, TIMEOUT);
            if (!r) r = hid_get(buf + p * PAGE + off);
        }
        if (r) return fail("Reading", r);
        progress("Reading  ", p + 1, pages);
    }
    return 0;
}

/* Without the fast protocol: firmware that does not know the report framing of a HID class
 * driver answers every report with zeros. No image and no erased flash starts like that. */
static int hid_check(void) {
    static const uint8_t none[8] = { 0 };
    uint8_t v[8];
    int r = hid_page_cmd(0xF7, 0);
    if (!r) r = hid_set((uint8_t[8]){ 0xF7 }, TIMEOUT);
    if (!r) r = hid_get(v);
    if (r) return fail("Reading", r);
    if (memcmp(v, none, 8)) return 0;
    fprintf(stderr, "REFUSED: the card answers with zeros only. Nothing was written. open-ms2130 from before the\n"
                    "report ID fix (7083cd8) can't be read or written through the Windows HID driver: update it\n"
                    "once with this tool on Linux or macOS.\n");
    return -1;
}

/* Stock firmware may acknowledge the erase before the flash is ready. Check
 * both ends of the firmware region, even for a short input image. (open-ms2130 on the MS2130S
 * erases the later sectors only when their first page comes.) */
static int hid_wait_erased(void) {
    uint8_t page[PAGE];
    unsigned last = !card.s ? FLASH_LEN / PAGE - 1u : fast_state() >= 0 || (HID_ONLY && card_open_fw) ? 0 : (S_IMAGE_LEN - 1u) / PAGE;
    double deadline = now() + ERASE_TIMEOUT / 1000.0;
    do {
        if (hid_read(page, 0, PAGE)) return -1;
        if (page_blank(page)) {
            if (hid_read(page, last * PAGE, PAGE)) return -1;
            if (page_blank(page)) return 0;
        }
        pause_ms(50);
    } while (now() < deadline);
    fprintf(stderr, "Timed out waiting for the flash to erase\n");
    return -1;
}

static int hid_write(uint8_t *img, unsigned len) {
    unsigned pages = (len + PAGE - 1u) / PAGE;
    int r = hid_set((uint8_t[8]){ 0xFE }, ERASE_TIMEOUT);
    if (r) return fail("Erasing", r);
    if (hid_wait_erased()) return -1;
    for (unsigned n = 1; n <= pages; n++) {
        /* Keep the S protocol sequential. On other cards commit the header last. */
        unsigned p = card.s ? n - 1u : n % pages;
        if (!card.s && page_blank(img + p * PAGE)) continue;
        r = hid_page_cmd(0xF8, p);
        for (unsigned off = 0; !r && off < PAGE; off += 6) {
            uint8_t cmd[8] = { 0xF8, 0 };
            memcpy(cmd + 2, img + p * PAGE + off, PAGE - off < 6 ? PAGE - off : 6);
            r = hid_set(cmd, TIMEOUT);
        }
        if (r) return fail("Writing", r);
        progress("Writing  ", n, pages);
    }
    return 0;
}

/* --- image files --- */

/* Length of the image at d (which has len bytes), 0 = bad header, length or checksums */
static unsigned image_len(const uint8_t *d, unsigned len, int s) {
    uint16_t h = 0, c = 0;
    unsigned n;
    if (len < HEADER_LEN + 4 || d[0] != 0x3C || d[1] != 0xC3) return 0;
    n = s ? S_IMAGE_LEN : HEADER_LEN + (unsigned)(d[2] << 8 | d[3]) + 4u;
    if (n > len) return 0;
    for (unsigned i = 2; i < HEADER_LEN; i++) if (i < 0x0C || i > 0x0F) h = (uint16_t)(h + d[i]);
    for (unsigned i = HEADER_LEN; i < n - 4; i++) c = (uint16_t)(c + d[i]);
    d += n - 4;
    return d[0] == h >> 8 && d[1] == (h & 0xFF) && d[2] == c >> 8 && d[3] == (c & 0xFF) ? n : 0;
}

/* The product ID in the image's USB device descriptors, 0 = none, or more than one */
static uint16_t image_pid(const uint8_t *d, unsigned len) {
    uint16_t pid = 0;
    for (unsigned i = 0; i + 18 <= len; i++) {
        const uint8_t *p = d + i;
        if (p[0] != 18 || p[1] != 1 || (p[3] != 2 && p[3] != 3) || (p[7] != 9 && p[7] != 64)
            || (p[8] | p[9] << 8) != VID || p[17] != 1) continue;
        uint16_t v = (uint16_t)(p[10] | p[11] << 8);
        if (pid && pid != v) return 0;
        pid = v;
    }
    return pid;
}

static int load_image(const char *name, struct image *m) {
    FILE *f = fopen(name, "rb");
    unsigned n;
    if (!f) { perror(name); return -1; }
    memset(m->d, 0xFF, sizeof m->d);
    m->len = (unsigned)fread(m->d, 1, sizeof m->d, f);
    fclose(f);
    m->s = m->len == S_IMAGE_LEN;
    if (!m->s && m->len > FLASH_LEN) {
        fprintf(stderr, "%s: not the size of a firmware image\n", name);
        return -1;
    }
    n = image_len(m->d, m->len, m->s);
    if (!n) {
        fprintf(stderr, "%s: not a firmware image, or damaged (header, length or checksums)\n", name);
        return -1;
    }
    m->pid = image_pid(m->d, n);
    return 0;
}

/* May this image go on this card? forced = the board the user names with -b, or NULL.
 * Returns the board, or NULL after printing why not. */
static const struct board *check_target(const struct card *c, const struct image *m, const struct board *forced) {
    const struct board *ib = board_by_pid(m->pid);
    const struct board *b = forced ? forced : c->board;

    if (m->pid && !ib) {
        fprintf(stderr, "REFUSED: the image is for %04x:%04x, which this tool does not know\n", VID, m->pid);
        return NULL;
    }
    if (!b) {
        fprintf(stderr, "REFUSED: the ROM loader does not say which board this is. Read the marking on the chip\n"
                        "or the card's label, then name it with -b (%s).\n", c->s ? "ms2130s" : "ms2130 or ms2131");
        return NULL;
    }
    if (c->s != b->s || m->s != b->s || (ib && ib != b)) {
        fprintf(stderr, "REFUSED: the image is for the %s, the card is an %s. Nothing was written.\n",
                ib ? ib->name : m->s ? "MS2130S" : "MS2130 or MS2131",
                c->s != b->s ? c->s ? "MS2130S" : "MS2130 or MS2131" : b->name);
        return NULL;
    }
    if (!ib && !forced) {
        fprintf(stderr, "REFUSED: the image does not say which board it is for. If you are sure that it is for the\n"
                        "%s, name the board with -b.\n", b->name);
        return NULL;
    }
    if (c->board && c->board != b)
        fprintf(stderr, "WARNING: the card says it is an %s. Going on because -b says it is an %s.\n", c->board->name, b->name);
    return b;
}

/* Use the destination serial for both programming and verification. Stock firmware
 * erases it, while open firmware restores it before accepting any pages. */
static int keep_serial(struct image *m, int fast) {
    uint8_t p[PAGE];
    unsigned off = SERIAL_ADDR % PAGE;

    if (fast) {
        int r = vendor(DIR_IN, REQ_READ, SERIAL_ADDR / PAGE, p, PAGE, TIMEOUT);
        if (r != (int)PAGE) return fail("Reading the serial number", r);
    } else if (hid_read(p, SERIAL_ADDR - off, PAGE)) return -1;
    for (unsigned i = 0; i < 8; i++) if (p[off + i] > 9) return 0;
    if (image_len(m->d, m->len, m->s) > SERIAL_ADDR) {
        fprintf(stderr, "REFUSED: the firmware overlaps the card's serial number\n");
        return -1;
    }
    memcpy(m->d + SERIAL_ADDR, p + off, 8);
    if (m->len < SERIAL_ADDR + 8) m->len = SERIAL_ADDR + 8;
    fprintf(stderr, "Keeping the card's serial number\n");
    return 0;
}

/* --- starting the new image without a replug --- */

#define CATCH_ADDR   0xF6E3u    /* CODE address of the hand-over catch, src/reload_catch.c */
#define STEP_MS      100
#define LEAVE_STEPS  30         /* each up to STEP_TIMEOUT longer while the card is silent */
#define BACK_STEPS   100        /* 10 s */
#define STEP_TIMEOUT 300
static const uint8_t catch_code[8] = { 0x90, 0xFF, 0xFF, 0x74, 0x01, 0xF0, 0x80, 0xFE };

/* The reload ends in a card that hangs until a replug when the image it loads has other bytes
 * here, like the image of an older release. An MS2130S enters its ROM by a reset instead, which works
 * with any image. */
static int image_has_catch(const struct image *m) {
    unsigned n = image_len(m->d, m->len, m->s);
    return !m->s && n >= HEADER_LEN + CATCH_ADDR + sizeof catch_code + 4u
        && !memcmp(m->d + HEADER_LEN + CATCH_ADDR, catch_code, sizeof catch_code);
}

/*
 * After a verified write: ask the running firmware to restart through the ROM's flash loader,
 * which loads the new image as a replug does. It is the OLD firmware that does this, so it must
 * be open-ms2130 (it has the fast protocol; where that can't be asked, HID_ONLY, its manufacturer
 * string says so) and have the command (status protocol >= 19 and page 4 d4 bit 2), and the NEW
 * image must have the catch (not on an MS2130S). Only when the card says it is the board the image is for: not with a -b that corrects
 * the card. Returns 0 = the new firmware runs, 1 = not possible here, nothing was done (the
 * caller prints the replug line), -1 = tried and the card is not back as firmware (message
 * printed).
 *
 * The card is back when as many cards with its product ID and serial number are listed as
 * before, so a second card with the same serial number, or without one, is not taken for it.
 * With LEFT_BY_LISTING that only counts after a listing with fewer: the old device may still be
 * listed for a moment after the first error. The card is let go of before the first of these
 * listings, and not opened again.
 */
static int start_image(const struct image *m, uint16_t pid) {
    uint8_t v[8];
    int same_before, same, roms_before, roms, left = !LEFT_BY_LISTING, r = 0;

    const int s = pid == 0x2132;

    if (!card.board || card.board->pid != pid || (!s && !image_has_catch(m))
        || !(HID_ONLY ? card_open_fw : fast_state() >= 0)) return 1;
    if (hid_set((uint8_t[8]){ 0xA1, 4 }, TIMEOUT) || hid_get(v) || v[0] != 0xA1 || v[1] != 4 || v[2] < 19 || !(v[6] & 0x04))
        return 1;
    if ((same_before = scan_cards(pid, &roms_before)) < 0) return 1;
    if (!same_before) same_before = 1;
    if (hid_set((uint8_t[8]){ 0xA4, 1, 'L', 'D' }, TIMEOUT) || hid_get(v) || v[0] != 0xA4 || v[1] != 1 || v[2] != 0)
        return 1;
    /* An MS2130S ends its streams first and leaves up to 0.8 s later. Don't ask before that: over USB 3.0
     * a PC with a request in progress takes 5 s to notice that the card has gone */
    if (s) pause_ms(1000);
    /* It leaves once it has answered: silent while the loader reads the flash, then off USB */
    for (int i = 0; i < LEAVE_STEPS && !card_gone(r); i++) {
        pause_ms(STEP_MS);
        r = hid_set((uint8_t[8]){ 0xA1, 0 }, STEP_TIMEOUT);
    }
    if (!card_gone(r)) {
        puts(r ? "The card stopped answering but did not leave USB." : "The card did not restart.");
        return 1;
    }
    release_card();
    for (int i = 0; i < BACK_STEPS; i++) {
        if ((same = scan_cards(pid, &roms)) >= 0) {
            if (same < same_before) left = 1;
            else if (left) return 0;
            if (roms > roms_before) {
                printf("The card came back as the ROM loader (%s): its loader did not accept the image.\n"
                       "Run this again with -b %s. No replug is needed for that.\n", s ? "345f:0001" : "534d:2130",
                       s ? "ms2130s" : pid == 0x2131 ? "ms2131" : "ms2130");
                return -1;
            }
        }
        pause_ms(STEP_MS);
    }
    if (!left) {
        puts("The card stopped answering, but it did not leave the list of USB devices.");
        return 1;
    }
    printf("The card did not come back within %d s. Unplug and replug it to start the new firmware.\n",
           BACK_STEPS * STEP_MS / 1000);
    return -1;
}

/*
 * The same for an MS2130S in the ROM loader, whose SFR write command reaches the 8051's reset (0xFE, with
 * 0xFA = 0: start the ROM, which loads the flash; src/ms2130_regs.h). The new firmware has another serial
 * number than the loader, so the card is back when the loader has gone and one more MS2130S is listed.
 * Returns as start_image().
 */
static int start_from_rom(void) {
    int roms_before, roms, before, left = 0;

    if (scan_cards(0x2132, &roms_before) < 0 || roms_before < 1) return 1;
    before = listed;
    if (hid_set((uint8_t[8]){ 0xC6, 0xFA, 0 }, TIMEOUT)) return 1;
    (void)hid_set((uint8_t[8]){ 0xC6, 0xFE, 1 }, STEP_TIMEOUT);     /* no answer: the reset comes first */
    release_card();
    for (int i = 0; i < BACK_STEPS; i++) {
        if (scan_cards(0x2132, &roms) >= 0) {
            if (roms < roms_before) left = 1;
            if (left && listed > before) return 0;
        }
        pause_ms(STEP_MS);
    }
    if (!left) return 1;
    printf("The card did not come back within %d s. Unplug and replug it to start the new firmware.\n",
           BACK_STEPS * STEP_MS / 1000);
    return -1;
}

static void usage(void) {
    puts("open-ms2130-flash [options] IMAGE     write a firmware image and verify it\n"
         "open-ms2130-flash [options] -v IMAGE  only compare the flash with an image\n"
         "open-ms2130-flash [options] -r FILE   save the firmware region to a new file\n"
         "  -s SERIAL  choose a card\n"
         "  -b BOARD   ms2130, ms2131 or ms2130s: what the card really is. Needed for a card in\n"
         "             the ROM loader, or one that got the firmware of another board\n"
         "  -c         use the slow HID protocol even if the card has the fast one\n"
         "  -n         do not start the new firmware: it starts at the next replug. Without -n a\n"
         "             card that runs open-ms2130 with the reload command starts it right away;\n"
         "             every other card needs the replug as before\n"
         "The image must be for the same board as the card, otherwise nothing is written.\n"
         "Works with open-ms2130, the stock firmware and the ROM loaders (345f:0001, 534d:2130).");
    if (HID_ONLY)
        puts("This build talks through the Windows HID driver, which only has the slow HID protocol:\n"
             "about 15 s to write and 22 s to read 62 KiB. Close other programs that use the card first.");
}

int main(int argc, char **argv) {
    static struct image img;
    static uint8_t got[BUF_LEN];
    const char *serial = NULL, *out = NULL;
    const struct board *forced = NULL, *target;
    int verify_only = 0, compat = 0, no_start = 0, opt, r = -1, fast;
    unsigned len;
    double t0, t1;

    while ((opt = getopt(argc, argv, "s:b:r:vcnh")) != -1) {
        if (opt == 's') serial = optarg;
        else if (opt == 'b' && (forced = board_by_name(optarg))) ;
        else if (opt == 'r') out = optarg;
        else if (opt == 'v') verify_only = 1;
        else if (opt == 'c') compat = 1;
        else if (opt == 'n') no_start = 1;
        else { usage(); return opt == 'h' ? 0 : 2; }
    }
    if (argc - optind != (out ? 0 : 1) || (out && verify_only)) { usage(); return 2; }
    if (!out && load_image(argv[optind], &img)) return 1;
    if (usb_init()) { fprintf(stderr, "libusb does not start\n"); return 1; }
    if (open_card(serial)) goto done;

    target = card.board;
    if (!out && !(target = check_target(&card, &img, forced))) goto done;

    /* The fast protocol makes its own check of the board, which would refuse a corrected one */
    fast = !compat && target == card.board && fast_state() >= 0;
    fprintf(stderr, "Using the %s protocol\n", fast ? "fast" : "slow HID");
    if (!fast && hid_setup()) goto done;
    if (HID_ONLY && hid_check()) goto done;
    if (!out && !verify_only && target->pid == 0x2131 && keep_serial(&img, fast)) goto done;
    len = !out ? img.len : card.s ? S_IMAGE_LEN : FLASH_LEN;

    t0 = now();
    if (!out && !verify_only && (fast ? fast_write(img.d, len, target->pid) : hid_write(img.d, len))) {
        fprintf(stderr, "The card may have no valid image now. Leave it plugged in and run this again.\n");
        goto done;
    }
    t1 = now();
    if (fast ? fast_read(got, len) : hid_read(got, 0, len)) goto done;
    if (!out && !verify_only) fprintf(stderr, "Write %.1f s, ", t1 - t0);
    fprintf(stderr, "read %.1f s\n", now() - t1);
    if (out) {
        FILE *f = create_new(out);
        if (!f) { perror(out); goto done; }
        size_t n = fwrite(got, 1, len, f);
        if (fclose(f) || n != len) { perror(out); goto done; }
        printf("Saved %u bytes to %s (%s)\n", len, out, image_len(got, len, card.s) ? "valid image" : "not a bootable image");
        r = 0;
    } else {
        unsigned i = 0;
        while (i < len && got[i] == img.d[i]) i++;
        if (i == len) {
            puts("Verified: the flash matches the image");
            r = 0;
            if (!verify_only) {
                int started = no_start ? 1 : !card.board && card.s ? start_from_rom() : start_image(&img, target->pid);
                if (started == 0) puts("The card restarted and runs the new firmware");
                else if (started > 0) puts("Unplug and replug the card to start it");
                else r = 1;
            }
        } else if (target->pid == 0x2131 && i >= SERIAL_ADDR && i < SERIAL_ADDR + 8)
            puts("DIFFERENT: MS2131 serial number");
        else printf("DIFFERENT at 0x%05x: flash %02x, image %02x\n", i, got[i], img.d[i]);
    }
done:
    close_card();
    return r ? 1 : 0;
}
