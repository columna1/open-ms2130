/* SPDX-License-Identifier: MIT */
/*
 * How the Windows build of tools/open_ms2130_flash.c chooses its card: the tool's own _WIN32
 * code, compiled on Linux against the few declarations in tests/fakewin, with this file as
 * SetupAPI, hid.dll and the kernel. It lists HID interfaces whose queries can be made to fail
 * one by one. A card that is there but does not answer must stop the choice: nothing is
 * opened for writing unless it is certain which card that is.
 *
 * And how it starts a new image without a replug (start_image): the card answers the reload
 * command, then its handle gives errors, it goes out of the listing and comes back, or not.
 * The handle and the lock must be closed before the tool looks for the card again, and a card
 * that Windows is still setting up is waited for, not reported.
 */
#define _WIN32 1
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <wchar.h>

/* every block the tool allocates must come back */
static int sim_allocs;
static void *sim_malloc(size_t n) { void *p = malloc(n); if (p) sim_allocs++; return p; }
static void *sim_calloc(size_t n, size_t size) { void *p = calloc(n, size); if (p) sim_allocs++; return p; }
static void sim_free(void *p) { if (p) sim_allocs--; free(p); }

#define malloc sim_malloc
#define calloc sim_calloc
#define free sim_free
#define main flash_main
#include "../tools/open_ms2130_flash.c"
#undef main
#undef malloc
#undef calloc
#undef free
#undef strcasecmp       /* the tool made it _stricmp, which is below */

static int failed;
static FILE *report;
#define CHECK(x) do { if (!(x)) { fprintf(report, "FAILED line %d: %s\n", __LINE__, #x); failed = 1; } } while (0)

/* --- the HID interfaces Windows has --- */
#define P_2131   L"\\\\?\\hid#vid_345f&pid_2131&mi_04#7&1a2b3c4d&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}"
#define P_2131B  L"\\\\?\\hid#vid_345f&pid_2131&mi_04#7&2b3c4d5e&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}"
#define P_2130   L"\\\\?\\hid#vid_345f&pid_2130&mi_04#7&3c4d5e6f&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}"
#define P_2130B  L"\\\\?\\HID#VID_345F&PID_2130&MI_04#7&4d5e6f70&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}"
#define P_COL2   L"\\\\?\\hid#vid_345f&pid_2131&mi_04&col02#7&1a2b3c4d&0&0001#{4d1e55b2-f16f-11cf-88cb-001111000030}"
#define P_ROM    L"\\\\?\\hid#vid_534d&pid_2130#6&5e6f7081&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}"
#define P_ROM2   L"\\\\?\\hid#vid_534d&pid_2130#6&6f708192&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}"
#define P_MOUSE  L"\\\\?\\hid#vid_046d&pid_c52b&mi_01#8&6f708192&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}"
#define P_SHORT  L"\\\\?\\hid#vid_345f&pid_21"

struct sim_dev {
    const wchar_t *path;
    uint16_t vid, pid;
    const wchar_t *mf, *product, *serial;
    USHORT feat_len;            /* FeatureReportByteLength: the ID byte and the data, 0 = no feature report */
    USHORT nvalue, nbutton;
    uint8_t report_id;
    int no_create, no_attr, no_pp, no_caps, no_serial; /* the query that fails */
    NTSTATUS list_status;       /* what the value / button caps lists return, 0 = as Windows */
    int busy;                   /* another program has it open */
    int absent;                 /* not on USB now: in no listing, and its path opens nothing */
};
static struct sim_dev devs[8];
static unsigned ndevs;
static int enum_fails_at = -1;  /* the listing breaks at this index */
static int mutex_taken;         /* another open-ms2130 program holds the lock */

enum { H_DEV, H_MUTEX, H_EVENT };
struct sim_handle { int kind; struct sim_dev *dev; };
struct fake_preparsed { struct sim_dev *dev; };

/* The card that gets the reload command: what its firmware says, and what happens once the
 * answer was read. Its handle: rc_silent requests time out, then all fail with rc_gone_err.
 * The listings from then on: rc_stale with the card as it was, rc_away without it, rc_half
 * with an interface that does not answer yet (rc_half_kind: its path opens nothing, no
 * attributes, no serial number string), then as rc_back says. */
enum { BACK_FW, BACK_ROM, BACK_NEVER };
static struct sim_dev *rc;
static uint8_t rc_proto, rc_build, rc_result, rc_resp[8];
static int rc_stays, rc_silent, rc_stale, rc_away, rc_half, rc_half_kind, rc_back;
static DWORD rc_gone_err;
static int rc_armed, rc_leaving, rc_reloads, rc_ios, rc_relists, rc_held_at_relist;
static int rc_relist_fails;     /* that many of the listings after it left give no list */
static int rc_relist_breaks;    /* all listings after it left break off at the first entry */
static int list_fails;          /* so do the next listings, that many */
static int io_pending, mutex_releases;
static const wchar_t *rc_serial;

static DWORD last_err;
static int handles, preparsed, sets, rw_opens;
static unsigned sent_len;
static uint8_t sent_id;
static char mutex_name[64];

static HANDLE new_handle(int kind, struct sim_dev *dev) {
    struct sim_handle *h = malloc(sizeof *h);
    if (!h) exit(2);
    h->kind = kind;
    h->dev = dev;
    handles++;
    return h;
}
static struct sim_dev *dev_of(HANDLE h) {
    CHECK(h && h != INVALID_HANDLE_VALUE && ((struct sim_handle *)h)->kind == H_DEV);
    return ((struct sim_handle *)h)->dev;
}

DWORD GetLastError(void) { return last_err; }

HANDLE CreateFileW(const WCHAR *path, DWORD access, DWORD share, void *sec, DWORD how, DWORD flags, HANDLE tmpl) {
    (void)sec; (void)tmpl;
    CHECK(how == OPEN_EXISTING);
    for (unsigned i = 0; i < ndevs; i++) {
        if (wcscmp(path, devs[i].path)) continue;
        if (devs[i].no_create || devs[i].absent) break;
        if (access) {           /* the open for reports: alone on the interface */
            rw_opens++;
            CHECK(access == (GENERIC_READ | GENERIC_WRITE) && share == 0 && flags == FILE_FLAG_OVERLAPPED);
            if (devs[i].busy) { last_err = ERROR_SHARING_VIOLATION; return INVALID_HANDLE_VALUE; }
        }
        return new_handle(H_DEV, &devs[i]);
    }
    last_err = ERROR_GEN_FAILURE;
    return INVALID_HANDLE_VALUE;
}

BOOL CloseHandle(HANDLE h) {
    CHECK(h && h != INVALID_HANDLE_VALUE);
    handles--;
    free(h);
    return TRUE;
}

BOOL DeviceIoControl(HANDLE h, DWORD code, LPVOID in, DWORD in_len, LPVOID out, DWORD out_len, LPDWORD got, LPOVERLAPPED ov) {
    (void)out_len; (void)ov;
    struct sim_dev *d = dev_of(h);
    uint8_t *b = in;
    sent_len = in_len;
    sent_id = b[0];
    if (d == rc) {
        rc_ios++;
        if (rc_leaving && rc_silent > 0) { rc_silent--; io_pending = 1; last_err = ERROR_IO_PENDING; return FALSE; }
        if (rc_leaving) { last_err = rc_gone_err; return FALSE; }
    }
    if (in_len != d->feat_len || sent_id != d->report_id) { last_err = ERROR_INVALID_PARAMETER; return FALSE; }
    if (d == rc && code == IOCTL_HID_GET_FEATURE) {
        CHECK(out == in);
        memcpy(b + 1, rc_resp, 8);
        if (rc_armed && !rc_stays) rc_leaving = 1;
        rc_armed = 0;
    } else if (d == rc) {
        CHECK(code == IOCTL_HID_SET_FEATURE && !out);
        rc_armed = 0;
        if (b[1] == 0xA1) {
            memset(rc_resp, 0, 8);
            rc_resp[0] = 0xA1; rc_resp[1] = b[2];
            if (b[2] == 4) { rc_resp[2] = rc_proto; rc_resp[6] = rc_build; }
        }
        if (b[1] == 0xA4) {
            rc_reloads++;
            memset(rc_resp, 0, 8);
            rc_resp[0] = 0xA4; rc_resp[1] = b[2];
            rc_resp[2] = b[2] == 1 && b[3] == 'L' && b[4] == 'D' ? rc_result : 2;
            rc_armed = rc_resp[2] == 0;
        }
    }
    *got = in_len;
    return TRUE;
}
BOOL GetOverlappedResult(HANDLE h, LPOVERLAPPED ov, LPDWORD got, BOOL wait) { (void)h; (void)ov; (void)got; (void)wait; return TRUE; }
BOOL CancelIoEx(HANDLE h, LPOVERLAPPED ov) { (void)h; (void)ov; return TRUE; }
HANDLE CreateEventW(void *sec, BOOL manual, BOOL set, const WCHAR *name) {
    (void)sec; (void)manual; (void)set; (void)name;
    return new_handle(H_EVENT, NULL);
}
HANDLE CreateMutexA(void *sec, BOOL owned, const char *name) {
    (void)sec; (void)owned;
    snprintf(mutex_name, sizeof mutex_name, "%s", name);
    return new_handle(H_MUTEX, NULL);
}
BOOL ReleaseMutex(HANDLE h) { CHECK(((struct sim_handle *)h)->kind == H_MUTEX); mutex_releases++; return TRUE; }
DWORD WaitForSingleObject(HANDLE h, DWORD ms) {
    (void)ms;
    if (((struct sim_handle *)h)->kind == H_EVENT && io_pending) { io_pending = 0; return WAIT_TIMEOUT; }
    return ((struct sim_handle *)h)->kind == H_MUTEX && mutex_taken ? WAIT_TIMEOUT : WAIT_OBJECT_0;
}
void Sleep(DWORD ms) { (void)ms; }
BOOL QueryPerformanceCounter(LARGE_INTEGER *t) { t->QuadPart = 0; return TRUE; }
BOOL QueryPerformanceFrequency(LARGE_INTEGER *f) { f->QuadPart = 1; return TRUE; }
DWORD FormatMessageA(DWORD flags, const void *src, DWORD id, DWORD lang, char *buf, DWORD n, void *args) {
    (void)flags; (void)src; (void)id; (void)lang; (void)buf; (void)n; (void)args;
    return 0;
}
int WideCharToMultiByte(unsigned cp, DWORD flags, const WCHAR *w, int wn, char *out, int n, const char *def, BOOL *used) {
    (void)flags; (void)def; (void)used;
    size_t len = wcslen(w) + 1;
    CHECK(cp == CP_UTF8 && wn == -1);
    if (n < 0 || len > (size_t)n) return 0;
    for (size_t i = 0; i < len; i++) out[i] = (char)w[i];   /* the test's strings are ASCII */
    return (int)len;
}
int _stricmp(const char *a, const char *b) { return strcasecmp(a, b); }

HDEVINFO SetupDiGetClassDevsW(const GUID *guid, const WCHAR *enumerator, HANDLE parent, DWORD flags) {
    (void)guid; (void)enumerator; (void)parent;
    CHECK(flags == (DIGCF_PRESENT | DIGCF_DEVICEINTERFACE));
    if (rc_leaving) {
        int n = ++rc_relists - rc_stale;
        if (handles) rc_held_at_relist++;       /* the card's handle or its lock is still open */
        rc->absent = rc->no_create = rc->no_attr = 0;
        rc->serial = rc_serial;
        if (n <= 0) {
            /* still listed as it was */
        } else if (n <= rc_away) {
            rc->absent = 1;
        } else if (n <= rc_away + rc_half) {
            if (rc_half_kind == 0) rc->no_create = 1;
            if (rc_half_kind == 1) rc->no_attr = 1;
            if (rc_half_kind == 2) rc->serial = NULL;
        } else if (rc_back == BACK_NEVER) rc->absent = 1;
        else if (rc_back == BACK_ROM) {
            rc->path = P_ROM;
            rc->vid = rc->pid == 0x2132 ? 0x345F : 0x534D;
            rc->pid = rc->pid == 0x2132 ? 0x0001 : 0x2130;
            rc->serial = NULL; rc->report_id = 0;
        }
        if (rc_relist_breaks) enum_fails_at = 0;
        if (rc_relists <= rc_relist_fails) { last_err = ERROR_GEN_FAILURE; return INVALID_HANDLE_VALUE; }
    }
    if (list_fails > 0) { list_fails--; last_err = ERROR_GEN_FAILURE; return INVALID_HANDLE_VALUE; }
    sets++;
    return devs;
}
BOOL SetupDiEnumDeviceInterfaces(HDEVINFO set, void *info, const GUID *guid, DWORD index, SP_DEVICE_INTERFACE_DATA *ifd) {
    (void)info; (void)guid;
    CHECK(set == devs && ifd->cbSize == sizeof *ifd);
    if ((int)index == enum_fails_at) { last_err = ERROR_GEN_FAILURE; return FALSE; }
    for (unsigned i = 0; i < ndevs; i++) {
        if (devs[i].absent || index--) continue;
        ifd->Reserved = i;
        return TRUE;
    }
    last_err = ERROR_NO_MORE_ITEMS;
    return FALSE;
}
BOOL SetupDiGetDeviceInterfaceDetailW(HDEVINFO set, SP_DEVICE_INTERFACE_DATA *ifd, SP_DEVICE_INTERFACE_DETAIL_DATA_W *d,
                                      DWORD size, DWORD *need, void *info) {
    (void)set; (void)info;
    const wchar_t *path = devs[ifd->Reserved].path;
    size_t bytes = (wcslen(path) + 1) * sizeof *path;
    size_t all = offsetof(SP_DEVICE_INTERFACE_DETAIL_DATA_W, DevicePath) + bytes;
    if (need) *need = (DWORD)all;
    if (!d || size < all) { last_err = ERROR_INSUFFICIENT_BUFFER; return FALSE; }
    CHECK(d->cbSize == sizeof *d);
    memcpy((char *)d + offsetof(SP_DEVICE_INTERFACE_DETAIL_DATA_W, DevicePath), path, bytes);
    return TRUE;
}
BOOL SetupDiDestroyDeviceInfoList(HDEVINFO set) { CHECK(set == devs); sets--; return TRUE; }

void HidD_GetHidGuid(GUID *guid) { memset(guid, 0x4D, sizeof *guid); }
BOOLEAN HidD_GetAttributes(HANDLE h, HIDD_ATTRIBUTES *a) {
    struct sim_dev *d = dev_of(h);
    CHECK(a->Size == sizeof *a);
    if (d->no_attr) return FALSE;
    a->VendorID = d->vid;
    a->ProductID = d->pid;
    return TRUE;
}
BOOLEAN HidD_GetPreparsedData(HANDLE h, PHIDP_PREPARSED_DATA *pp) {
    struct sim_dev *d = dev_of(h);
    if (d->no_pp) return FALSE;
    if (!(*pp = malloc(sizeof **pp))) exit(2);
    (*pp)->dev = d;
    preparsed++;
    return TRUE;
}
BOOLEAN HidD_FreePreparsedData(PHIDP_PREPARSED_DATA pp) { preparsed--; free(pp); return TRUE; }

static BOOLEAN get_string(const wchar_t *s, void *buf, ULONG len) {
    if (!s || (wcslen(s) + 1) * sizeof *s > len) return FALSE;
    memcpy(buf, s, (wcslen(s) + 1) * sizeof *s);
    return TRUE;
}
BOOLEAN HidD_GetManufacturerString(HANDLE h, void *buf, ULONG len) { return get_string(dev_of(h)->mf, buf, len); }
BOOLEAN HidD_GetProductString(HANDLE h, void *buf, ULONG len) { return get_string(dev_of(h)->product, buf, len); }
BOOLEAN HidD_GetSerialNumberString(HANDLE h, void *buf, ULONG len) {
    if (dev_of(h)->no_serial) return FALSE;
    return get_string(dev_of(h)->serial, buf, len);
}

NTSTATUS HidP_GetCaps(PHIDP_PREPARSED_DATA pp, HIDP_CAPS *caps) {
    if (pp->dev->no_caps) return HIDP_STATUS_INVALID_PREPARSED_DATA;
    memset(caps, 0, sizeof *caps);
    caps->UsagePage = 0xFF00;
    caps->FeatureReportByteLength = pp->dev->feat_len;
    caps->NumberFeatureValueCaps = pp->dev->nvalue;
    caps->NumberFeatureButtonCaps = pp->dev->nbutton;
    return HIDP_STATUS_SUCCESS;
}
/* As Windows: fills what fits, and only calls it a success when that is all of them */
static NTSTATUS list_caps(struct sim_dev *d, HIDP_VALUE_CAPS *v, USHORT *n, USHORT have) {
    USHORT fit = *n < have ? *n : have;
    CHECK(have);
    for (USHORT i = 0; i < fit; i++) {
        memset(&v[i], 0, sizeof v[i]);
        v[i].ReportID = d->report_id;
    }
    if (d->list_status) return d->list_status;
    if (*n < have) return HIDP_STATUS_BUFFER_TOO_SMALL;
    *n = have;
    return HIDP_STATUS_SUCCESS;
}
NTSTATUS HidP_GetValueCaps(HIDP_REPORT_TYPE type, HIDP_VALUE_CAPS *v, USHORT *n, PHIDP_PREPARSED_DATA pp) {
    CHECK(type == HidP_Feature);
    return list_caps(pp->dev, v, n, pp->dev->nvalue);
}
NTSTATUS HidP_GetButtonCaps(HIDP_REPORT_TYPE type, HIDP_BUTTON_CAPS *b, USHORT *n, PHIDP_PREPARSED_DATA pp) {
    CHECK(type == HidP_Feature);
    return list_caps(pp->dev, b, n, pp->dev->nbutton);
}

/* --- the cases --- */
static char tmp[] = "/tmp/flash_win_select_testXXXXXX";
static char said[1024];

/* An interface as open-ms2130 has it: report ID 1 in front of 8 bytes, one value cap */
static struct sim_dev *add(const wchar_t *path, uint16_t vid, uint16_t pid, const wchar_t *serial) {
    struct sim_dev *d = &devs[ndevs++];
    memset(d, 0, sizeof *d);
    d->path = path; d->vid = vid; d->pid = pid; d->serial = serial;
    d->mf = L"MacroSilicon"; d->product = L"USB3 Video";
    d->feat_len = 9; d->nvalue = 1; d->report_id = 1;
    return d;
}

/* open_card with what it printed in `said`; whatever comes out, nothing may be left behind */
static int try_open(const char *serial) {
    FILE *f;
    size_t n = 0;
    close_card();               /* what an earlier try that should have failed left open */
    handles = rw_opens = 0;
    if (!freopen(tmp, "w", stderr)) exit(2);
    int r = open_card(serial);
    fflush(stderr);
    if ((f = fopen(tmp, "r"))) { n = fread(said, 1, sizeof said - 1, f); fclose(f); }
    said[n] = 0;
    CHECK(r == 0 || r == -1);
    CHECK(!sim_allocs && !preparsed && !sets);
    CHECK(handles == (r ? 0 : 2));              /* the card and its lock, or nothing */
    CHECK((r != 0) == (devh == INVALID_HANDLE_VALUE));
    return r;
}
static struct sim_dev *opened(void) { return devh == INVALID_HANDLE_VALUE ? NULL : dev_of(devh); }
static void done(void) {
    close_card();
    CHECK(!handles && devh == INVALID_HANDLE_VALUE);
    ndevs = 0;
    enum_fails_at = -1;
    mutex_taken = 0;
    rc = NULL;
    rc_proto = rc_build = rc_result = 0;
    rc_stays = rc_silent = rc_stale = rc_away = rc_half = rc_half_kind = rc_back = 0;
    rc_armed = rc_leaving = rc_reloads = rc_ios = rc_relists = rc_held_at_relist = rc_relist_fails = rc_relist_breaks = 0;
    list_fails = io_pending = mutex_releases = 0;
}

/* The board of the restart cases: restart_tests() runs for an MS2130 and for an MS2131 */
static uint16_t rc_pid = 0x2131;
#define RC_PATH   (rc_pid == 0x2131 ? P_2131 : P_2130)
#define RC_PATH_B (rc_pid == 0x2131 ? P_2131B : P_2130B)   /* a second card of that board */

/* A card of that board that runs open-ms2130 with the reload command, and leaves as a real one
 * does: errors on the handle, out of two listings, back in the third. The strings are the
 * firmware's (src/usb_hid.c): an MS2130 gives its manufacturer string as the product too. */
static struct sim_dev *add_reload_card(const wchar_t *serial) {
    rc = add(RC_PATH, VID, rc_pid, serial);
    rc->mf = L"open-ms2130";
    rc->product = rc_pid == 0x2131 ? L"MS2131 Capture" : L"open-ms2130";
    rc_serial = serial;
    rc_proto = 19; rc_build = 0x06;
    rc_gone_err = ERROR_DEVICE_NOT_CONNECTED;
    rc_away = 2;
    return rc;
}

/* start_image for the opened card and an image for board pid as the build makes it (catch =
 * with the hand-over catch at CODE 0xF6E3), with everything it printed in `said` */
static char tmp_out[] = "/tmp/flash_win_select_outXXXXXX";
static int try_start_for(uint16_t pid, int catch) {
    static struct image im;
    static const uint8_t c[8] = { 0x90, 0xFF, 0xFF, 0x74, 0x01, 0xF0, 0x80, 0xFE };
    unsigned h = 0, sum = 0, n = HEADER_LEN + 0xF6EB;
    FILE *f;
    size_t got = 0;
    memset(im.d, 0xFF, sizeof im.d);
    for (unsigned i = HEADER_LEN; i < n; i++) im.d[i] = (uint8_t)(i * 7 + (i >> 8));
    if (catch) memcpy(im.d + HEADER_LEN + 0xF6E3, c, sizeof c);
    im.d[0] = 0x3C; im.d[1] = 0xC3; im.d[2] = 0xF6; im.d[3] = 0xEB;
    for (unsigned i = 2; i < HEADER_LEN; i++) if (i < 0x0C || i > 0x0F) h += im.d[i];
    for (unsigned i = HEADER_LEN; i < n; i++) sum += im.d[i];
    im.d[n] = (uint8_t)(h >> 8); im.d[n + 1] = (uint8_t)h; im.d[n + 2] = (uint8_t)(sum >> 8); im.d[n + 3] = (uint8_t)sum;
    im.len = n + 4; im.s = 0; im.pid = pid;
    CHECK(image_len(im.d, im.len, 0) == im.len);

    mutex_releases = 0;
    if (!freopen(tmp, "w", stderr) || !freopen(tmp_out, "w", stdout)) exit(2);
    int r = start_image(&im, pid);
    fflush(stdout);
    fflush(stderr);
    if ((f = fopen(tmp_out, "r"))) { got = fread(said, 1, sizeof said - 1, f); fclose(f); }
    if ((f = fopen(tmp, "r"))) { got += fread(said + got, 1, sizeof said - 1 - got, f); fclose(f); }
    said[got] = 0;
    CHECK(!sim_allocs && !preparsed && !sets);
    return r;
}
static int try_start(int catch) { return try_start_for(rc_pid, catch); }

/* Came back: the command went out once, the handle and the lock were closed before the first
 * new listing and nothing was opened again, and the tool said nothing */
#define RESTARTED(r, lists) ((r) == 0 && rc_reloads == 1 && rc_relists == (lists) && !rc_held_at_relist && !handles \
                             && mutex_releases == 1 && rw_opens == 1 && devh == INVALID_HANDLE_VALUE && !said[0])
/* Tried, and the card is not back as firmware: all closed as well */
#define NOT_BACK(r, text) ((r) == -1 && rc_reloads == 1 && !rc_held_at_relist && !handles && mutex_releases == 1 \
                           && rw_opens == 1 && SAID(text))
/* Not tried, or the card never left: it is still open, for whatever main does next */
#define KEPT(r) ((r) == 1 && handles == 2 && !mutex_releases && rw_opens == 1 && opened() == rc && !rc_leaving)

#define SAID(s)    (strstr(said, s) != NULL)
/* refused before any open for writing, with the message for it */
#define UNSURE(r)  ((r) == -1 && !rw_opens && SAID("Nothing was opened") && !SAID("Several") && !SAID("No matching"))
#define NONE(r)    ((r) == -1 && !rw_opens && SAID("No matching card"))
#define SEVERAL(r) ((r) == -1 && !rw_opens && SAID("Several cards match"))

static void restart_tests(void);

int main(void) {
    static const uint8_t cmd[8] = { 0xB5 };
    struct sim_dev *a, *b;
    int fd = mkstemp(tmp);
    report = fdopen(dup(1), "w");               /* the tool's own messages are not shown */
    if (fd < 0 || !report) return 1;
    close(fd);

    /* one card with open-ms2130: report ID 1, 9 bytes */
    a = add(P_2131, VID, 0x2131, L"20250001");
    CHECK(try_open(NULL) == 0 && opened() == a && rw_opens == 1);
    CHECK(feat_id == 1 && feat_len == 9 && card.board && card.board->pid == 0x2131 && !card.s);
    CHECK(SAID("MS2131: MacroSilicon USB3 Video"));
    CHECK(!strncmp(mutex_name, "Local\\open-ms2130-hid-", 22) && strlen(mutex_name) == 38);
    CHECK(hid_set(cmd, TIMEOUT) == 0 && sent_len == 9 && sent_id == 1);
    done();

    /* stock firmware: no report IDs, Windows still wants 9 bytes with a 0 in front */
    a = add(P_2130, VID, 0x2130, NULL);
    a->report_id = 0;
    CHECK(try_open(NULL) == 0 && opened() == a && feat_id == 0 && feat_len == 9 && card.board->pid == 0x2130);
    CHECK(hid_set(cmd, TIMEOUT) == 0 && sent_len == 9 && sent_id == 0);
    done();

    /* the ROM loader, a report made of buttons, one of padding only, a longer one */
    a = add(P_ROM, 0x534D, 0x2130, NULL);
    a->report_id = 0;
    CHECK(try_open(NULL) == 0 && opened() == a && !card.board && SAID("ROM loader"));
    done();
    a = add(P_2131, VID, 0x2131, NULL);
    a->nvalue = 0; a->nbutton = 3; a->report_id = 1;
    CHECK(try_open(NULL) == 0 && opened() == a && feat_id == 1 && feat_len == 9);
    done();
    a = add(P_2131, VID, 0x2131, NULL);
    a->nvalue = 0; a->report_id = 0;
    CHECK(try_open(NULL) == 0 && opened() == a && feat_id == 0 && feat_len == 9);
    done();
    a = add(P_2131, VID, 0x2131, NULL);
    a->feat_len = 65; a->report_id = 2;
    CHECK(try_open(NULL) == 0 && feat_id == 2 && feat_len == 65);
    CHECK(hid_set(cmd, TIMEOUT) == 0 && sent_len == 65 && sent_id == 2);
    done();

    /* more value caps than the 8 the fixed array once had */
    a = add(P_2131, VID, 0x2131, NULL);
    a->nvalue = 12;
    CHECK(try_open(NULL) == 0 && opened() == a && feat_id == 1 && feat_len == 9);
    done();
    a = add(P_2131, VID, 0x2131, NULL);
    a->nvalue = 0; a->nbutton = 300;
    CHECK(try_open(NULL) == 0 && opened() == a && feat_id == 1);
    done();

    /* no card: nothing at all, only other devices, only collections that can't hold the 8 bytes */
    CHECK(NONE(try_open(NULL)));
    done();
    add(P_MOUSE, 0x046D, 0xC52B, NULL);
    CHECK(NONE(try_open(NULL)));
    done();
    for (int len = 0; len < 3; len++) {
        a = add(P_2131, VID, 0x2131, NULL);
        a->feat_len = (USHORT)(len == 0 ? 0 : len == 1 ? 8 : 66);
        CHECK(NONE(try_open(NULL)));
        done();
    }

    /* two cards: none without -s, the right one with it, none for a serial nobody has */
    for (int swap = 0; swap < 2; swap++) {
        a = add(P_2131, VID, 0x2131, swap ? L"BBBB" : L"AAAA");
        b = add(P_2130, VID, 0x2130, swap ? L"AAAA" : L"BBBB");
        b->report_id = 0;
        CHECK(SEVERAL(try_open(NULL)));
        done();
        ndevs = 2;
        CHECK(try_open("AAAA") == 0 && opened() == (swap ? b : a) && rw_opens == 1);
        CHECK(feat_id == (swap ? 0 : 1) && card.board->pid == (swap ? 0x2130 : 0x2131));
        done();
        ndevs = 2;
        CHECK(NONE(try_open("CCCC")));
        done();
        ndevs = 2;
        devs[0].serial = devs[1].serial = L"AAAA";      /* as stock cards are */
        CHECK(SEVERAL(try_open("AAAA")));
        done();
        /* ... and when one of the two does not give its serial number, the other is not "the
         * one with that number": nothing is opened. Without -s nothing depends on the number. */
        for (int q = 0; q < 2; q++) {
            ndevs = 2;
            devs[q].no_serial = 1;
            CHECK(UNSURE(try_open("AAAA")) && SAID("no serial number"));
            done();
            ndevs = 2;
            CHECK(SEVERAL(try_open(NULL)));
            done();
            devs[q].no_serial = 0;
        }
        /* the same with different numbers: the silent one could be the one that was asked for */
        ndevs = 2;
        devs[0].serial = L"AAAA"; devs[1].serial = L"BBBB";
        devs[1].no_serial = 1;
        CHECK(UNSURE(try_open("AAAA")));
        done();
        /* a foreign device that gives no serial number is not asked */
        ndevs = 1;
        devs[0].no_serial = 0;
        {
            struct sim_dev *f = add(L"\\\\?\\hid#vid_046d&pid_c52b#7&1&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}", 0x046D, 0xC52B, NULL);
            f->no_serial = 1;
            CHECK(try_open("AAAA") == 0 && rw_opens == 1);
            done();
        }
    }

    /*
     * The case of the review: two cards, and Windows has no report details for one. It was
     * left out of the count, and the other was opened for writing without -s. Each query
     * that can fail, the silent card first and last, without and with -s for the good card.
     */
    for (int q = 0; q < 5; q++) for (int last = 0; last < 2; last++) for (int s = 0; s < 2; s++) {
        struct sim_dev *bad;
        if (last) add(P_2130, VID, 0x2130, L"GOOD");
        bad = add(P_2131, VID, 0x2131, L"BAD");
        if (!last) add(P_2130, VID, 0x2130, L"GOOD");
        if (q == 0) bad->no_pp = 1;
        if (q == 1) bad->no_caps = 1;
        if (q == 2) bad->list_status = HIDP_STATUS_INVALID_PREPARSED_DATA;
        if (q == 3) bad->list_status = HIDP_STATUS_BUFFER_TOO_SMALL;
        if (q == 4) { bad->nvalue = 0; bad->nbutton = 2; bad->list_status = HIDP_STATUS_BUFFER_TOO_SMALL; }
        int r = try_open(s ? "GOOD" : NULL);
        if (!UNSURE(r)) fprintf(report, "  query %d, silent card %s, %s: r=%d, %d opened for writing, said: %s",
                                q, last ? "last" : "first", s ? "-s GOOD" : "no -s", r, rw_opens, said);
        CHECK(UNSURE(r));
        done();
    }

    /* a card that does not even give its IDs, known by its path alone, next to a good one */
    for (int q = 0; q < 2; q++) for (int last = 0; last < 2; last++) for (int upper = 0; upper < 2; upper++) {
        struct sim_dev *bad;
        if (last) add(P_2131, VID, 0x2131, L"GOOD");
        bad = add(upper ? P_2130B : P_2130, VID, 0x2130, L"BAD");
        if (!last) add(P_2131, VID, 0x2131, L"GOOD");
        if (q) bad->no_attr = 1; else bad->no_create = 1;
        CHECK(UNSURE(try_open(NULL)));
        CHECK(UNSURE(try_open("GOOD")));
        done();
    }
    a = add(P_ROM, 0x534D, 0x2130, NULL);       /* a silent ROM loader too, and on its own */
    a->no_attr = 1;
    CHECK(UNSURE(try_open(NULL)));
    add(P_2131, VID, 0x2131, NULL);
    CHECK(UNSURE(try_open(NULL)));
    done();

    /* other devices must not be in the way, whatever they refuse */
    for (int q = 0; q < 5; q++) for (int last = 0; last < 2; last++) {
        if (last) a = add(P_2131, VID, 0x2131, NULL);
        b = add(q == 4 ? P_SHORT : P_MOUSE, 0x046D, 0xC52B, NULL);
        if (!last) a = add(P_2131, VID, 0x2131, NULL);
        if (q == 0) b->no_create = 1;
        if (q == 1 || q == 4) b->no_attr = 1;   /* 4: a path that ends inside the ID */
        if (q == 2) b->no_pp = 1;
        if (q == 3) b->no_caps = 1;
        CHECK(try_open(NULL) == 0 && opened() == a && rw_opens == 1);
        done();
    }

    /* a second top-level collection without the feature report: one card, not two, not none */
    for (int last = 0; last < 2; last++) for (int len = 0; len < 2; len++) {
        if (last) a = add(P_2131, VID, 0x2131, NULL);
        b = add(P_COL2, VID, 0x2131, NULL);
        if (!last) a = add(P_2131, VID, 0x2131, NULL);
        b->feat_len = len ? 5 : 0;
        b->nvalue = len ? 1 : 0;
        CHECK(try_open(NULL) == 0 && opened() == a && rw_opens == 1 && feat_len == 9);
        done();
    }
    /* but one whose details are missing could be the one with the report */
    a = add(P_2131, VID, 0x2131, NULL);
    b = add(P_COL2, VID, 0x2131, NULL);
    b->no_pp = 1;
    CHECK(UNSURE(try_open(NULL)));
    done();

    /* a listing that breaks opens nothing, even after it found the card */
    add(P_2131, VID, 0x2131, NULL);
    enum_fails_at = 1;
    CHECK(try_open(NULL) == -1 && !rw_opens && SAID("Cannot list HID devices"));
    done();

    /* the interface or the lock in use elsewhere */
    a = add(P_2131, VID, 0x2131, NULL);
    a->busy = 1;
    CHECK(try_open(NULL) == -1 && rw_opens == 1 && SAID("another program has the card's HID interface open"));
    done();
    add(P_2131, VID, 0x2131, NULL);
    mutex_taken = 1;
    CHECK(try_open(NULL) == -1 && SAID("another open-ms2130 program is using the card"));
    done();

    /* --- starting the new image without a replug --- */
    int fd_out = mkstemp(tmp_out);
    if (fd_out < 0) return 1;
    close(fd_out);

    for (int n = 0; n < 2; n++) {
        rc_pid = n ? 0x2131 : 0x2130;
        restart_tests();
    }
    /* an MS2130S: any image for it, without the catch, and its ROM loader has its own ID */
    for (int n = 0; n < 2; n++) {
        rc_pid = 0x2131;
        add_reload_card(L"20250001");
        rc->path = L"\\\\?\\hid#vid_345f&pid_2132&mi_04#7&7081929a&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}";
        rc->pid = 0x2132;
        if (n) rc_back = BACK_ROM;
        CHECK(try_open(NULL) == 0 && card.s);
        if (n) CHECK(NOT_BACK(try_start_for(0x2132, 0), "-b ms2130s"));
        else CHECK(RESTARTED(try_start_for(0x2132, 0), 3));
        done();
    }

    if (!freopen("/dev/null", "w", stderr) || !freopen("/dev/null", "w", stdout)) return 1;
    remove(tmp_out);
    remove(tmp);
    if (!failed) fputs("flash tool, Windows card selection and restart: all tests passed\n", report);
    return failed;
}

/* --- starting the new image without a replug, for the board rc_pid --- */
static void restart_tests(void) {
    struct sim_dev *b;

    /* the card leaves and comes back: every error Windows may give for a device that left,
       and before it some requests without an answer, while the loader reads the flash */
    for (int e = 0; e < 5; e++) for (int silent = 0; silent < 5; silent += 4) {
        static const DWORD errs[5] = { ERROR_DEVICE_NOT_CONNECTED, ERROR_GEN_FAILURE, 22 /* ERROR_BAD_COMMAND */,
                                       433 /* ERROR_NO_SUCH_DEVICE */, 6 /* ERROR_INVALID_HANDLE */ };
        add_reload_card(L"20250001");
        rc_gone_err = errs[e];
        rc_silent = silent;
        CHECK(try_open(NULL) == 0 && card_open_fw && !strcmp(card_sn, "20250001"));
        CHECK(SAID(rc_pid == 0x2131 ? "MS2131: open-ms2130 MS2131 Capture" : "MS2130: open-ms2130 open-ms2130"));
        CHECK(RESTARTED(try_start(1), 3));
        CHECK(rc_ios == 2 + 2 + silent + 1);    /* status, command, the waiting, one error: nothing after it */
        CHECK(sent_len == 9 && sent_id == 1);
        done();
    }
    /* Windows still lists the old device after the error: that is not the card being back */
    add_reload_card(L"20250001");
    rc_stale = 3;
    CHECK(try_open(NULL) == 0 && RESTARTED(try_start(1), 6));
    done();
    /* it is back, but Windows is still setting it up: waited for, no word about another card */
    for (int kind = 0; kind < 3; kind++) for (int with_s = 0; with_s < 2; with_s++) {
        add_reload_card(L"20250001");
        rc_half = 4; rc_half_kind = kind;
        CHECK(try_open(with_s ? "20250001" : NULL) == 0 && RESTARTED(try_start(1), 7));
        done();
    }
    /* a listing that fails says nothing and is asked again */
    add_reload_card(L"20250001");
    rc_relist_fails = 1;
    CHECK(try_open(NULL) == 0 && RESTARTED(try_start(1), 3));
    done();
    add_reload_card(L"20250001");
    rc_stale = 2; rc_away = 4; rc_relist_fails = 4;
    CHECK(try_open(NULL) == 0 && RESTARTED(try_start(1), 7));
    done();
    /* when no listing shows the card gone (here: they all break off), it is not called restarted */
    add_reload_card(L"20250001");
    rc_relist_breaks = 1;
    CHECK(try_open(NULL) == 0);
    CHECK(try_start(1) == 1 && rc_reloads == 1 && rc_relists == 100 && !handles && !rc_held_at_relist
          && SAID("did not leave the list of USB devices"));
    done();

    /* it comes back as the ROM loader, also after a while of not answering; or never */
    for (int half = 0; half < 4; half += 3) {
        add_reload_card(L"20250001");
        rc_back = BACK_ROM; rc_half = half; rc_half_kind = 1;
        CHECK(try_open(NULL) == 0);
        CHECK(NOT_BACK(try_start(1), "came back as the ROM loader (534d:2130)") && rc_relists == 3 + half);
        CHECK(SAID(rc_pid == 0x2131 ? "with -b ms2131." : "with -b ms2130.") && !SAID(rc_pid == 0x2131 ? "ms2130." : "ms2131."));
        done();
    }
    add_reload_card(L"20250001");
    rc_back = BACK_NEVER;
    CHECK(try_open(NULL) == 0);
    CHECK(NOT_BACK(try_start(1), "did not come back within 10 s") && rc_relists == 100);
    done();
    add_reload_card(L"20250001");
    rc_half = 1000; rc_half_kind = 2;           /* listed again, but it never gives its serial number */
    CHECK(try_open(NULL) == 0);
    CHECK(NOT_BACK(try_start(1), "did not come back within 10 s") && rc_relists == 100);
    done();
    /* an error on the handle, but it stays in the listing: nothing to wait for, replug */
    add_reload_card(L"20250001");
    rc_stale = 1000;
    CHECK(try_open(NULL) == 0);
    CHECK(try_start(1) == 1 && rc_reloads == 1 && rc_relists == 100 && !handles && !rc_held_at_relist
          && SAID("did not leave the list of USB devices"));
    done();

    /* a second card is connected all the time: another serial number, none, the ROM loader of
       a third; the card is found again in each order, and the other is never taken for it */
    for (int other = 0; other < 4; other++) for (int back = BACK_FW; back <= BACK_NEVER; back++)
        for (int first = 0; first < 2; first++) {
            if (!first) add_reload_card(L"20250001");
            if (other < 3) {
                b = add(RC_PATH_B, VID, rc_pid, other == 0 ? L"20250002" : NULL);
                b->mf = L"open-ms2130";
                if (other == 2) { b->mf = L"MacroSilicon"; b->report_id = 0; }  /* stock */
            } else {
                b = add(P_ROM2, 0x534D, 0x2130, NULL);
                b->report_id = 0;
            }
            if (first) add_reload_card(L"20250001");
            rc_back = back;
            /* -s refuses while a card that gives no serial number is connected (see above), so
             * the other card gives one for the open and none afterwards, in the listings */
            const wchar_t *others = b->serial;
            if (!others) b->serial = L"20250009";
            CHECK(try_open("20250001") == 0 && opened() == rc);
            b->serial = others;
            int r = try_start(1);
            if (back == BACK_FW) CHECK(RESTARTED(r, 3));
            if (back == BACK_ROM) CHECK(NOT_BACK(r, "came back as the ROM loader") && rc_relists == 3);
            if (back == BACK_NEVER) CHECK(NOT_BACK(r, "did not come back within 10 s") && rc_relists == 100);
            done();
        }
    /* two cards with the same serial number, the second plugged in during the write */
    for (int back = BACK_FW; back <= BACK_NEVER; back += 2) {
        add_reload_card(L"20250001");
        rc_back = back;
        CHECK(try_open(NULL) == 0);
        b = add(RC_PATH_B, VID, rc_pid, L"20250001");
        int r = try_start(1);
        CHECK(back == BACK_FW ? RESTARTED(r, 3) : NOT_BACK(r, "did not come back within 10 s"));
        done();
    }
    /* cards without a serial number string are known by their number */
    for (int back = BACK_FW; back <= BACK_NEVER; back += 2) {
        add_reload_card(NULL);
        rc_back = back;
        CHECK(try_open(NULL) == 0 && !card_sn[0]);
        b = add(RC_PATH_B, VID, rc_pid, NULL);
        int r = try_start(1);
        CHECK(back == BACK_FW ? RESTARTED(r, 3) : NOT_BACK(r, "did not come back within 10 s"));
        done();
    }

    /* not tried: no capability, an older protocol, not open-ms2130, an image without the
       catch, no listing to compare with later. The card stays open. */
    for (int why = 0; why < 5; why++) {
        add_reload_card(L"20250001");
        if (why == 0) rc_build = 0x03;
        if (why == 1) { rc_proto = 18; rc_build = 0x07; }
        if (why == 2) rc->mf = L"MacroSilicon";
        CHECK(try_open(NULL) == 0);
        if (why == 4) list_fails = 1;
        CHECK(KEPT(try_start(why != 3)) && rc_reloads == 0 && !said[0]);
        CHECK(rc_ios == (why < 2 || why == 4 ? 2 : 0) && rc_relists == 0);
        done();
    }
    /* not tried either: the card is another board than the one the image was written for
       (-b corrected it). The old firmware would start an image that is not its board's. */
    add_reload_card(L"20250001");
    CHECK(try_open(NULL) == 0);
    CHECK(KEPT(try_start_for(rc_pid == 0x2131 ? 0x2130 : 0x2131, 1)) && rc_reloads == 0 && rc_ios == 0 && !said[0]);
    done();
    /* a card of the other board with the same serial number is not this card coming back */
    add_reload_card(L"20250001");
    rc_back = BACK_NEVER;
    CHECK(try_open(NULL) == 0);
    b = add(rc_pid == 0x2131 ? P_2130 : P_2131, VID, rc_pid == 0x2131 ? 0x2130 : 0x2131, L"20250001");
    b->mf = L"open-ms2130";
    CHECK(NOT_BACK(try_start(1), "did not come back within 10 s") && rc_relists == 100);
    done();
    /* refused by the firmware; or agreed and then it stays (still answering, silent for good) */
    for (int why = 1; why <= 5; why++) {
        add_reload_card(L"20250001");
        rc_result = (uint8_t)why;
        CHECK(try_open(NULL) == 0 && KEPT(try_start(1)) && rc_reloads == 1 && rc_ios == 4 && !said[0]);
        done();
    }
    add_reload_card(L"20250001");
    rc_stays = 1;
    CHECK(try_open(NULL) == 0 && KEPT(try_start(1)) && rc_reloads == 1 && SAID("The card did not restart."));
    done();
    add_reload_card(L"20250001");
    rc_silent = 1000;
    CHECK(try_open(NULL) == 0);
    CHECK(try_start(1) == 1 && handles == 2 && rc_reloads == 1 && rc_relists == 0 && SAID("stopped answering but did not leave USB"));
    done();
}
