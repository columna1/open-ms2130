/* SPDX-License-Identifier: MIT */
#ifndef HOST_COMMON_H
#define HOST_COMMON_H

/*
 * What open-ms2130-ctl and open-ms2130-flash share. Both are one source file, so these are static functions,
 * to be included after the system headers.
 */

/* --- the cards --- */
#define VID           0x345F
#define PID_MS2130    0x2130    /* the stock firmware uses these IDs too */
#define PID_MS2131    0x2131
#define PID_MS2130S   0x2132
#define PID_MS2131S   0x2133
#define VID_ROM       0x534D    /* the mask ROM's own USB device, which a card with an invalid image starts as */
#define PID_ROM       0x2130
#define PID_ROM_S     0x0001    /* that of an MS2130S or MS2131S: 345f:0001 */
#define FW_MANUFACTURER "open-ms2130"   /* how our firmware differs from stock with the same ID */

/* MS2130S and MS2131S: the same chip type, image format and firmware, apart from the product ID */
static int is_s_pid(uint16_t pid) { return pid == PID_MS2130S || pid == PID_MS2131S; }

/* Is this the ROM loader of a card with that product ID? */
static int is_rom_of(uint16_t pid, uint16_t v, uint16_t p) {
    return is_s_pid(pid) ? v == VID && p == PID_ROM_S : v == VID_ROM && p == PID_ROM;
}

/* The name of a board for open-ms2130-flash -b */
static const char *board_arg(uint16_t pid) {
    return pid == PID_MS2131S ? "ms2131s" : pid == PID_MS2130S ? "ms2130s" : pid == PID_MS2131 ? "ms2131" : "ms2130";
}

/* --- the HID protocol: the first byte of an 8-byte report (src/hid_cmd.c, docs/registers.md) --- */
#define OP_STATUS      0xA1
#define OP_RELOAD      0xA4     /* restart through the ROM's flash loader: PROTO_RELOAD and BUILD_RELOAD */
#define OP_WRITE_XDATA 0xB6
#define OP_FLASH_READ  0xF7
#define PROTO_RELOAD   19       /* status page 4 d0 at least ... */
#define PROTO_RELOAD_6 25       /* its answers 5 and 6 are told apart on the MS2130 and MS2131 */
#define BUILD_RELOAD   0x04     /* ... and this bit in d4 */

/* --- waiting for a card that reloads --- */
#define STEP_MS        100
#define LEAVE_STEPS    30       /* each up to STEP_TIMEOUT longer while the card is silent */
#define BACK_STEPS     100      /* 10 s */
#define STEP_TIMEOUT   300
/* An MS2130S ends its streams first and leaves up to 0.8 s after it agreed. Don't ask it anything before that: over
 * USB 3.0 a PC with a request in progress takes 5 s to notice that the card has gone */
#define S_LEAVE_MS     1000

#ifdef _WIN32

static void sleep_ms(unsigned ms) { Sleep(ms); }

#ifndef IOCTL_HID_GET_FEATURE /* hidclass.h, not always installed with the user-mode headers */
#define IOCTL_HID_GET_FEATURE CTL_CODE(FILE_DEVICE_KEYBOARD, 100, METHOD_OUT_DIRECT, FILE_ANY_ACCESS)
#define IOCTL_HID_SET_FEATURE CTL_CODE(FILE_DEVICE_KEYBOARD, 100, METHOD_IN_DIRECT, FILE_ANY_ACCESS)
#endif

static int last_error(void) {
    DWORD e = GetLastError();
    return -(int)(e ? e : ERROR_GEN_FAILURE);
}

/* One lock per HID interface in this Windows session, which llmon takes too: the name must not change. Hash the
   path so names stay short even when the serial is unavailable. See docs/DEVELOPMENT.md. */
static HANDLE open_mutex(const wchar_t *path) {
    uint64_t hash = UINT64_C(14695981039346656037);
    char name[64];
    for (; *path; ++path) {
        wchar_t c = *path;
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        hash = (hash ^ c) * UINT64_C(1099511628211);
    }
    snprintf(name, sizeof(name), "Local\\open-ms2130-hid-%016llx", (unsigned long long)hash);
    return CreateMutexA(NULL, FALSE, name);
}

/* Take that lock. WAIT_ABANDONED also grants it, e.g. after Ctrl+C in watch */
#define LOCK_WAIT_MS 3000
static int lock_device(HANDLE mutex, int busy) {
    DWORD r = WaitForSingleObject(mutex, LOCK_WAIT_MS);
    return r == WAIT_TIMEOUT ? busy : r == WAIT_FAILED ? last_error() : 0;
}

/* One feature report with a timeout: the handle is overlapped, so a card that stops answering can't hang the tool
 * (HidD_SetFeature / HidD_GetFeature would block without limit) */
static int feature_ioctl(HANDLE h, int get, uint8_t *report, DWORD len, DWORD timeout) {
    OVERLAPPED ov;
    DWORD got = 0, err = 0;
    memset(&ov, 0, sizeof(ov));
    if (!(ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL))) return last_error();
    BOOL ok = get ? DeviceIoControl(h, IOCTL_HID_GET_FEATURE, report, len, report, len, &got, &ov)
                  : DeviceIoControl(h, IOCTL_HID_SET_FEATURE, report, len, NULL, 0, &got, &ov);
    if (!ok && (err = GetLastError()) == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, timeout) != WAIT_OBJECT_0) {
            CancelIoEx(h, &ov);
            GetOverlappedResult(h, &ov, &got, TRUE);    /* the buffer is ours again only after this */
            err = ERROR_TIMEOUT;
        } else {
            err = GetOverlappedResult(h, &ov, &got, FALSE) ? 0 : GetLastError();
        }
    }
    CloseHandle(ov.hEvent);
    return err ? -(int)err : 0;
}

/* Windows' text for an error of last_error() */
static const char *windows_error(int r) {
    static char msg[256];
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, (DWORD)-r,
                             0, msg, sizeof(msg), NULL);
    while (n && (msg[n - 1] == '\n' || msg[n - 1] == '\r' || msg[n - 1] == '.')) msg[--n] = 0;
    if (!n) snprintf(msg, sizeof(msg), "Windows error %d", -r);
    return msg;
}

/* All HID interfaces: list_hid(), then next_hid() with i = 0, 1, ... until it isn't 1, then end_hid().
 * 1 = *d is the next one, to be freed; 0 = no more; else an error: the listing isn't complete */
static HDEVINFO list_hid(GUID *guid) {
    HidD_GetHidGuid(guid);
    return SetupDiGetClassDevsW(guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
}
static int next_hid(HDEVINFO set, const GUID *guid, DWORD i, SP_DEVICE_INTERFACE_DETAIL_DATA_W **d) {
    SP_DEVICE_INTERFACE_DATA ifd;
    DWORD need = 0;
    int r;
    ifd.cbSize = sizeof(ifd);
    if (!SetupDiEnumDeviceInterfaces(set, NULL, guid, i, &ifd))
        return GetLastError() == ERROR_NO_MORE_ITEMS ? 0 : last_error();
    SetupDiGetDeviceInterfaceDetailW(set, &ifd, NULL, 0, &need, NULL);
    if (!need) return last_error();
    if (!(*d = malloc(need))) return -(int)ERROR_NOT_ENOUGH_MEMORY;
    (*d)->cbSize = sizeof(**d);
    if (SetupDiGetDeviceInterfaceDetailW(set, &ifd, *d, need, NULL, NULL)) return 1;
    r = last_error();
    free(*d);
    return r;
}

/* No access rights: enough for the attribute and string queries, and never refused */
static HANDLE query_hid(const wchar_t *path) {
    return CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
}

/* Composite device: IF 4's HID collection has "&MI_04" in its device path. */
static int is_if4(const wchar_t *path) {
    wchar_t low[512];
    size_t i;
    for (i = 0; path[i] && i + 1 < sizeof(low) / sizeof(low[0]); i++) low[i] = (wchar_t)towlower((wint_t)path[i]);
    low[i] = 0;
    return wcsstr(low, L"&mi_04") != NULL;
}

static void utf8_of(const wchar_t *w, char *out, int n) {
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, n, NULL, NULL)) out[0] = 0;
}

/*
 * How many cards with this product ID have this serial number ("" = a card without one), for a tool that waits for
 * one to come back. all = those with any serial number. roms = ROM loaders of that board, counted per HID interface:
 * only a change of the number is used. -1 = the listing failed. our_fw: an MS2131 with stock firmware doesn't count.
 *
 * Opens nothing for reports, so it also works while this program holds the card. An interface that does not answer is
 * in no number: Windows may still be setting the card up, and the caller asks again. So a card that has a serial
 * number and is not ready to give it does not count either.
 */
static int count_cards(uint16_t pid, const char *serial, int our_fw, int *all, int *roms) {
    GUID guid;
    SP_DEVICE_INTERFACE_DETAIL_DATA_W *d;
    int r, same = 0;
    *all = *roms = 0;
    HDEVINFO set = list_hid(&guid);
    if (set == INVALID_HANDLE_VALUE) return -1;
    for (DWORD i = 0; (r = next_hid(set, &guid, i, &d)) == 1; i++) {
        HIDD_ATTRIBUTES a;
        wchar_t w[128];
        char sn[64] = "";
        HANDLE h = query_hid(d->DevicePath);
        int if4 = is_if4(d->DevicePath);
        free(d);
        if (h == INVALID_HANDLE_VALUE) continue;
        a.Size = sizeof(a);
        if (!HidD_GetAttributes(h, &a)) {
            /* not answering */
        } else if (is_rom_of(pid, a.VendorID, a.ProductID)) {
            ++*roms;
        } else if (a.VendorID == VID && a.ProductID == pid
                   && (!our_fw || (if4 && (pid != PID_MS2131 || (HidD_GetManufacturerString(h, w, sizeof(w))
                                                                 && wcscmp(w, L"" FW_MANUFACTURER) == 0))))) {
            ++*all;
            if (HidD_GetSerialNumberString(h, w, sizeof(w))) utf8_of(w, sn, sizeof(sn));
            if (strcmp(sn, serial) == 0) same++;
        }
        CloseHandle(h);
    }
    SetupDiDestroyDeviceInfoList(set);
    return r < 0 ? -1 : same;
}

#else

static void sleep_ms(unsigned ms) {
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

#ifndef FLASH_SIM_HIDCLASS   /* libusb */

/*
 * Linux: keep the USB controller of a card's bus awake until this program ends. With nothing else on it, a
 * controller powers down the moment a restarting card leaves, and some then miss its return: the card
 * runs, but the PC does not list it until a replug (seen on a laptop's USB-C port, about 1 restart in
 * 10; never behind a hub). An open file on the bus's root hub is enough to keep it awake, and reading
 * it needs no rights. Without it the restart works as before.
 */
static void keep_bus_awake(unsigned bus) {
#ifdef __linux__
    static int fd = -1;
    char path[32];
    if (fd >= 0) return;
    snprintf(path, sizeof(path), "/dev/bus/usb/%03u/001", bus);
    fd = open(path, O_RDONLY | O_CLOEXEC);
#else
    (void)bus;
#endif
}

/* As above. A card that cannot be opened yet (just enumerated) has no serial number yet either */
static int count_cards(uint16_t pid, const char *serial, int our_fw, int *all, int *roms) {
    libusb_device **list;
    /* Without hotplug events (e.g. in a container), the original context can keep
       listing the disconnected device. A new context enumerates the current bus. */
    libusb_context *ctx = NULL;
    int same = 0;
    *all = *roms = 0;
    if (libusb_init(&ctx) < 0) return -1;
    ssize_t n = libusb_get_device_list(ctx, &list);
    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor dd;
        libusb_device_handle *h;
        char sn[64] = "", mf[32] = "";
        if (libusb_get_device_descriptor(list[i], &dd) != 0) continue;
        if (is_rom_of(pid, dd.idVendor, dd.idProduct)) { ++*roms; continue; }
        if (dd.idVendor != VID || dd.idProduct != pid) continue;
        ++*all;
        if (libusb_open(list[i], &h) != 0) continue;
        if (our_fw && dd.iManufacturer)
            libusb_get_string_descriptor_ascii(h, dd.iManufacturer, (unsigned char *)mf, sizeof(mf));
        if (dd.iSerialNumber) libusb_get_string_descriptor_ascii(h, dd.iSerialNumber, (unsigned char *)sn, sizeof(sn));
        libusb_close(h);
        if ((!our_fw || pid != PID_MS2131 || strcmp(mf, FW_MANUFACTURER) == 0) && strcmp(sn, serial) == 0) same++;
    }
    if (n >= 0) libusb_free_device_list(list, 1);
    libusb_exit(ctx);
    return n < 0 ? -1 : same;
}

#endif
#endif

#endif /* HOST_COMMON_H */
