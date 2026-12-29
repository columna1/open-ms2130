/* SPDX-License-Identifier: MIT */
/*
 * open-ms2130-ctl - live signal telemetry for open-ms213x capture sticks.
 *
 * Talks to the HID vendor interface (IF 4) with the open-ms213x 0xA1 status op, so it
 * works while UVC video / UAC audio are streaming. Build: `make ctl`.
 *
 *   open-ms2130-ctl [-s SERIAL | -i INDEX] [status|watch [ms]|json|list|flash|version|
 *                   latency [low|tearfree|extreme] [--save]|pillarbox [on|off|native] [--save]|settings [reset]|
 *                   usb2 [on|off]|hpd [always|on-stream] [--save]|fit [on|off] [--save]|
 *                   first-copy [on|off] [--save]|fast-sdram [on|off] [--save]|
 *                   fast-usb [on|off] [--save]|
 *                   hdr [on|off] [--save]|
 *                   blank [off|on|COLOUR] [--out|--capture] [--mute]|pattern [off|NAME]|
 *                   jack-level [DB|mute] [--save]|line-in [on|off] [--save]|
 *                   edid [info|get [FILE]|set PRESET|FILE [--save]|default [--save]|presets|
 *                   export PRESET FILE]|flashread ADDR LEN|restart [--reload]|backup FILE]
 *
 * Linux/macOS: libusb (claims IF 4). Windows: the Windows HID driver through hid.dll, so no
 * libusb and no driver change; build with `make ctl-win` (mingw-w64 or zig) or `make ctl` in MSYS2.
 */
#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <wchar.h>
#include <wctype.h>
#else
#include <libusb.h>
#ifdef __linux__
#include <fcntl.h>
#include <unistd.h>
#endif
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "host_common.h"

#define HID_IF 4
#define HID_GET_REPORT 0x01
#define HID_SET_REPORT 0x09
#define CTRL_TIMEOUT_MS 300
#define FLASH_ADDR_END 0x1000000uL /* the 0xF7 op has a 24-bit address */
#define FLASHREAD_MAX 0x100000uL   /* most for one flashread: 1 MB */
#define OP_CONFIG 0xA2
#define OP_EDID 0xA3
#define OP_DBG_SPI 0xDA
#define SAVE_TIMEOUT_MS 3000     /* a saved setting or EDID can erase a flash sector */
#define CFG_LOW_LATENCY 0x01   /* 0 = tearfree, 1 = low, protocol >= 20: 2 = extreme */
#define CFG_PILLARBOX 0x02
#define CFG_FORCE_USB2 0x03 /* live = this boot's link mode (read-only); saved = next boot */
#define CFG_HPD_ON_STREAM 0x04 /* protocol >= 10: 1 = HPD high only while a UVC/UAC stream is open */
#define CFG_FIT 0x05           /* protocol >= 11: 1 = fit over-budget inputs, 0 = OUT OF RANGE */
#define CFG_FAST_SDRAM 0x09    /* protocol >= 16: 1 = 282 MHz SDRAM clock at 2560x1440 (low latency) */
#define CFG_FAST_USB 0x0C      /* protocol >= 20: 1 = 320 MHz USB bus clock at 2560x1440 YUY2 (low latency) */
#define CFG_FIRST_COPY 0x06    /* protocol >= 15: 1 = first-copy search (low latency) */
#define CFG_HDR 0x07           /* MS2131, MS2131S: 1 = pass the monitor's HDR support on to the source */
#define CFG_OUT_LEVEL 0x08     /* MS2131, MS2131S with a codec: output jack level, 0x7F = +6 dB, 1 dB steps */
#define CFG_LINE_IN 0x0D       /* MS2131S with a codec: 1 = line-in jack mixed into the USB audio */
#define CFG_PATTERN 0x0A       /* live only: 0 = off, else pattern code + 1 */
#define CFG_BLANK 0x0B         /* live only: colour | BLANK_OUT | BLANK_CAPTURE | BLANK_MUTE, see blank_cmd */
#define BLANK_COLOUR 0x07      /* 0 = off, 1 black, 2 white, 3 red, 4 green, 5 blue */
#define BLANK_OUT 0x10         /* HDMI OUT */
#define BLANK_CAPTURE 0x20     /* USB capture; neither scope bit set = both */
#define BLANK_MUTE 0x40        /* the audio of the blanked side(s) too */
#define BLANK_HAS_OUT 0x80     /* read back only: the chip has an HDMI OUT */
#define CFG_SAVED 0x80       /* key | 0x80 = saved boot default (protocol >= 5) */
#define CFG_RESET_SAVED 0xFE
#define SAVED_UNSET 0xFF

static const char *const sdram_mhz[8] = { "180", "210", "282", "?", "273", "?", "?", "?" };   /* ?: PLL2 not locked */
static const char *const usb_mhz[4] = { "250", "320", "309", "?" };

/* status_t.flags */
#define ST_LOCKED     0x01
#define ST_5V         0x02
#define ST_CLOCK      0x04
#define ST_STREAMING  0x08
#define ST_SCREEN     0x10     /* the NO SIGNAL or OUT OF RANGE screen is on */
#define ST_SUPERSPEED 0x20
#define ST_AUDIO      0x40
#define ST_ASPECT     0x80
/* .build_flags, with BUILD_RELOAD */
#define BUILD_DIRTY   0x01
#define BUILD_GIT     0x02     /* the git ID is valid */
/* .edid_flags: bits 1:0 = live source */
#define EDID_SAVED     0x04
#define EDID_PULSE     0x08
#define EDID_ON_STREAM 0x10    /* HPD policy */
#define EDID_HPD_HIGH  0x20
/* .fit_flags */
#define FIT_ON        0x01
#define FIT_OOR       0x02     /* the screen says OUT OF RANGE */
#define FIT_NO_FRAMES 0x04
/* .sdram_clock: bits 2:0 = clock */
#define SDRAM_TESTED  0x40     /* for 282 MHz at boot */
#define SDRAM_PASSED  0x80
/* .aud_health */
#define AUD_WEDGED    0x01
#define AUD_BAD_RATE  0x02

typedef struct {
    uint8_t flags;
    uint16_t in_w, in_h;
    uint8_t colorspace;
    /* protocol >= 7: AVI Q1:Q0 (0xFF = DVI), AVI VIC, RGB input treated as full range */
    uint8_t avi_q, avi_vic, rgb_full, bpc;
    uint32_t frame_ticks;
    uint16_t clk_raw;
    uint32_t audio_rate;
    uint8_t audio_mute, audio_alt;
    uint8_t fmt_idx, frame_idx;
    uint32_t interval_100ns;
    uint8_t proto, uid_valid;
    uint8_t uid[16];
    int uid_len; /* 8 before protocol 3, then 16 */
    /* protocol >= 2 */
    uint32_t jpeg_last, jpeg_avg, jpeg_peak;
    uint8_t sdram_clock;      /* protocol >= 16: b2..0 = 180/210/282 MHz/unknown/273 (>= 21), b6 = tested for 282 at boot, b7 = passed */
    uint8_t usb_fast;         /* protocol >= 20: USB bus clock now: 0 = 250 MHz, 1 = 320, 2 = 309 (>= 21) */
    uint8_t pclk_div, hw_live;
    uint16_t htot, vtot;
    /* protocol >= 4 */
    uint8_t extreme;          /* protocol >= 20: the latency setting is extreme (low_latency is 1 as well) */
    uint8_t low_latency, build_flags;
    /* protocol >= 6: b0..1 live EDID source, b2 saved EDID present, b3 HPD pulse active;
     * protocol >= 10: b4 HPD policy on-stream, b5 HPD high now */
    uint8_t edid_flags;
    uint32_t git_hash;
    uint16_t git_count;
    /* protocol >= 8: UAC volume (1/256 dB), 0xF0A3 gain, health (b0 RX FIFO wedged,
     * b1 rate > 48 kHz unsupported; protocol >= 18: 88.2 / 96 kHz are resampled and b1 is
     * set above 96 kHz only), FIFO wedge recoveries, raw 0xE27C */
    int16_t volume;
    uint8_t aud_gain, aud_health, aud_recovers, aud_fifo_sts;
    uint16_t link_err[3];   /* TMDS errors per channel since the last DMI reset; 0x7FFF = or more, 0xFFFF = no count */
    /* protocol >= 11: input state for the committed mode (0 no signal, 1 live, 2 fitted,
     * 3 OUT OF RANGE size, 4 OUT OF RANGE bandwidth), b0 fit on / b1 OUT OF RANGE screen shown,
     * stored SDRAM width, unfitted SDRAM load (Mpx/s), raw input size and htot */
    uint8_t in_state, fit_flags;
    uint16_t mem_w, sdram_load, raw_w, raw_h, in_htot;
    /* protocol >= 22: the picture in the UVC frame (MS2130/MS2131): size, b0 at (0, 0) / b1 1:1, layout setting */
    uint16_t disp_w, disp_h;
    uint8_t layout_flags, layout;
} status_t;

static const char *edid_src_name(uint8_t src);

/* What the firmware reports for a flash without a unique ID: the one serial that several sticks can share */
#define SERIAL_FALLBACK "00000001"
static char dev_serial[64]; /* iSerial of the opened stick: how `restart --reload` knows it again */
static uint16_t dev_pid;    /* its product ID: which board to name when it comes back as the ROM loader */

/* Is this one of our boards? */
static int is_board(uint16_t v, uint16_t p) {
    return v == VID && (p == PID_MS2130 || p == PID_MS2131 || is_s_pid(p));
}

static void tell_none_found(int seen) {
    fprintf(stderr, "No matching open-ms213x device (%04x:%04x, %04x, %04x or %04x), found %d\n", VID, PID_MS2130,
            PID_MS2131, PID_MS2130S, PID_MS2131S, seen);
}

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t le24(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16); }
static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/*
 * Transport. Every function returns < 0 on a transport error (libusb error code, or minus the
 * Win32 error code), so the callers and hid_strerror() don't care which one is built:
 *   hid_init / hid_exit     library setup (no-op on Windows)
 *   open_device             find and open a stick (see below), hid_close undoes it; -2 when
 *                           several are connected and none was chosen, with nothing opened
 *   hid_xfer                one SET_REPORT + GET_REPORT feature pair (8 data bytes each)
 *   hid_claim / hid_release hold IF 4 only while talking, so `watch` leaves gaps for llmon
 *                           (Windows: a per-device mutex shared by cooperating clients)
 *   retry_claim             whether watch should wait and try again
 */
#ifdef _WIN32

#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#define HID_REPORT_ID 0x01 /* the firmware's report descriptor: one 8-byte feature report, ID 1 */
#define HID_REPORT_MAX 65

/* A change ran, but another program took its reply and reading the state back can't confirm it */
#define HID_ERR_UNKNOWN_RESULT (-0x20000000) /* below every -(Win32 error code) */

#define HID_ERR_BUSY (-0x20000001)
#define HID_ERR_ZERO_REPLY (-0x20000002)

static HANDLE device_mutex;
static int claimed;
static HANDLE devh = INVALID_HANDLE_VALUE;
static DWORD report_len = 9; /* report ID + 8 data bytes; HidP_GetCaps confirms it at open */

static int hid_init(void) { return 0; }
static void hid_exit(void) {}

static int hid_claim(void) {
    int r = lock_device(device_mutex, HID_ERR_BUSY);
    if (r < 0) return r;
    claimed = 1;
    return 0;
}

static void hid_release(void) {
    if (claimed) ReleaseMutex(device_mutex);
    claimed = 0;
}

static int retry_claim(int r) { return r == HID_ERR_BUSY; }
/* The errors Windows gives for a device that has left USB */
static int hid_gone(int r) {
    return -r == ERROR_DEVICE_NOT_CONNECTED || -r == ERROR_GEN_FAILURE || -r == ERROR_BAD_COMMAND
        || -r == ERROR_NOT_READY || -r == ERROR_INVALID_HANDLE || -r == ERROR_FILE_NOT_FOUND;
}

static const char *hid_strerror(int r) {
    if (r == HID_ERR_BUSY)
        return "device busy, another program may be using the HID interface. Try again";
    if (r == HID_ERR_ZERO_REPLY)
        return "empty HID replies. Check the firmware version. Windows needs the report ID fix "
               "(7083cd8). Reflash if using older firmware";
    if (r == HID_ERR_UNKNOWN_RESULT)
        return "could not confirm the change. Check the setting or 'edid info' before trying again";
    if (-r == ERROR_SHARING_VIOLATION)
        return "another program has the stick's HID interface open (llmon's settings window, ms2130_reg?): "
               "close it and try again";
    return windows_error(r);
}

/* Whether resp is the reply to cmd, for the requests whose reply echoes them: A1/A2 op and
   page/key, A3 op and sub (and the offset for 01/02/04), A4 op and go, DA op. Other replies can't be told
   apart from another program's, so they always count as ours. */
static int reply_matches(const uint8_t cmd[8], const uint8_t resp[8]) {
    switch (cmd[0]) {
    case OP_STATUS: case OP_CONFIG: case OP_RELOAD: return resp[0] == cmd[0] && resp[1] == cmd[1];
    case OP_EDID:
        return resp[0] == cmd[0] && resp[1] == cmd[1]
            && (cmd[1] == 0x00 || cmd[1] == 0x03 || resp[2] == cmd[2]);
    case OP_DBG_SPI: return resp[0] == cmd[0];
    default: return 1;
    }
}

/* Requests that change nothing when run twice: reads, EDID staging (RAM, at a fixed offset), and
   a reload, which only starts once its own answer has been read.
   Setting writes (A2 with set = 1) and EDID apply (A3 03) can erase and program flash. */
static int safe_to_resend(const uint8_t cmd[8]) {
    switch (cmd[0]) {
    case OP_STATUS: case OP_RELOAD: case OP_DBG_SPI: return 1;
    case OP_CONFIG: return cmd[2] == 0;
    case OP_EDID: return cmd[1] != 0x03;
    default: return 0;
    }
}

static int hid_pair(const uint8_t cmd[8], uint8_t resp[8], unsigned timeout_ms) {
    uint8_t buf[HID_REPORT_MAX];
    int r;
    memset(buf, 0, sizeof(buf));
    buf[0] = HID_REPORT_ID;
    memcpy(buf + 1, cmd, 8);
    if ((r = feature_ioctl(devh, 0, buf, report_len, timeout_ms)) < 0) return r;
    memset(buf, 0, sizeof(buf));
    buf[0] = HID_REPORT_ID;
    if ((r = feature_ioctl(devh, 1, buf, report_len, timeout_ms)) < 0) return r;
    memcpy(resp, buf + 1, 8);
    return 0;
}

static void retry_pause(void) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    Sleep(5 + ((now.LowPart ^ GetCurrentProcessId()) % 16));
}

/* Other programs may ignore the mutex. Retry reads and EDID staging with
   jitter to avoid another client's burst of status requests. Old firmware
   returns all zeros. A foreign reply is evidence of contention instead. */
static int hid_xfer(const uint8_t cmd[8], uint8_t resp[8], unsigned timeout_ms) {
    static const uint8_t empty[8] = {0};
    int r, foreign = 0;
    for (int attempt = 0; attempt < 4; attempt++) {
        if (attempt) retry_pause();
        if ((r = hid_pair(cmd, resp, timeout_ms)) < 0) return r;
        if (reply_matches(cmd, resp)) return 0;
        if (memcmp(resp, empty, sizeof(empty))) foreign = 1;
        if (!safe_to_resend(cmd)) break;
    }
    if (safe_to_resend(cmd)) return foreign ? HID_ERR_BUSY : HID_ERR_ZERO_REPLY;

    /* The SET may already have changed flash. Only retry the readback. */
    retry_pause();
    uint8_t q[8] = { cmd[0], cmd[0] == OP_EDID ? 0 : cmd[1] }, now[8];
    r = hid_xfer(q, now, CTRL_TIMEOUT_MS);
    if (r == HID_ERR_ZERO_REPLY && !foreign) return r;
    if (r < 0) return HID_ERR_UNKNOWN_RESULT;
    if (cmd[0] == OP_EDID) { /* A3 00 reports the last apply result, source and saved state */
        uint8_t out[8] = { OP_EDID, 0x03, now[5], now[2], now[3] };
        memcpy(resp, out, 8);
        return 0;
    }
    if (cmd[1] == CFG_RESET_SAVED || now[3] != 1 || now[2] != cmd[3]) return HID_ERR_UNKNOWN_RESULT;
    memcpy(resp, now, 8);
    return 0;
}

/* Open the HID interface at `path` (of the stick with serial `sn`) and take its mutex. */
static int open_path(const wchar_t *path, const char *sn, int exclusive) {
    devh = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, exclusive ? 0 : FILE_SHARE_READ | FILE_SHARE_WRITE,
                       NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (devh == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "Stick %s: cannot open its HID interface: %s\n", sn, hid_strerror(last_error()));
        return -1;
    }
    PHIDP_PREPARSED_DATA pp;
    HIDP_CAPS caps;
    if (HidD_GetPreparsedData(devh, &pp)) {
        if (HidP_GetCaps(pp, &caps) == HIDP_STATUS_SUCCESS && caps.FeatureReportByteLength >= 9
            && caps.FeatureReportByteLength <= HID_REPORT_MAX)
            report_len = caps.FeatureReportByteLength;
        HidD_FreePreparsedData(pp);
    }
    snprintf(dev_serial, sizeof(dev_serial), "%s", sn);
    device_mutex = open_mutex(path);
    int r = device_mutex ? hid_claim() : last_error();
    if (r < 0) {
        fprintf(stderr, "Stick %s: %s\n", sn, hid_strerror(r));
        if (device_mutex) CloseHandle(device_mutex);
        device_mutex = NULL;
        CloseHandle(devh);
        devh = INVALID_HANDLE_VALUE;
        return -1;
    }
    return 0;
}

/* Open the stick whose iSerial matches `serial` (if given), else the index-th stick; index < 0:
   the only stick, and none (-2) when several are connected. A serial that several sticks have
   (the fallback serial of flash chips without a UID) opens none either (-3), and nor does that serial
   while another stick cannot be read: it could be a second one (-4). All from one listing,
   and a listing that fails opens nothing. exclusive: no other program may open the interface meanwhile (fails
   if one has it open already). list_only: print the sticks instead. */
static int open_device(const char *serial, int index, int list_only, int exclusive) {
    GUID guid;
    HDEVINFO set = list_hid(&guid);
    if (set == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "Cannot list HID devices: %s\n", hid_strerror(last_error()));
        return -1;
    }
    SP_DEVICE_INTERFACE_DETAIL_DATA_W *d, *pick = NULL;
    char pick_sn[64] = "";
    int seen = 0, ret = -1, err = 0, twins = 0, unread = 0, only = !serial && index < 0 && !list_only;
    for (DWORD i = 0; !pick || only || serial; i++) {
        if ((err = next_hid(set, &guid, i, &d)) != 1) break;
        err = 0;
        if (!is_if4(d->DevicePath)) {
            free(d);
            continue;
        }
        HANDLE h = query_hid(d->DevicePath);
        HIDD_ATTRIBUTES a;
        a.Size = sizeof(a);
        if (h == INVALID_HANDLE_VALUE || !HidD_GetAttributes(h, &a) || !is_board(a.VendorID, a.ProductID)) {
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            free(d);
            continue;
        }
        wchar_t w[128];
        char sn[64] = "";
        if (a.ProductID != PID_MS2130) {   /* skip MS2131 and MS2130S cards still on the stock firmware */
            /* An unreadable card could be a second open-ms213x stick. */
            if (!HidD_GetManufacturerString(h, w, sizeof(w)) || !w[0]) {
                CloseHandle(h);
                free(d);
                if (only) {
                    err = -(int)ERROR_INVALID_DATA;
                    break;
                }
                unread++;
                continue;
            }
            if (wcscmp(w, L"" FW_MANUFACTURER) != 0) {
                CloseHandle(h);
                free(d);
                continue;
            }
        }
        if (HidD_GetSerialNumberString(h, w, sizeof(w))) utf8_of(w, sn, sizeof(sn));
        else unread++;
        CloseHandle(h);
        if (list_only) {
            printf("%d: serial %s\n", seen, sn);
        } else if (serial ? strcmp(sn, serial) == 0 : !pick && seen == (only ? 0 : index)) {
            if (pick) {
                twins = 1;  /* a second stick with this serial: -s does not say which one */
            } else {
                pick = d;   /* opened below, once the listing is complete */
                dev_pid = a.ProductID;
                memcpy(pick_sn, sn, sizeof(pick_sn));
            }
        }
        seen++;
        if (d != pick) free(d);
    }
    SetupDiDestroyDeviceInfoList(set);
    if (err)
        fprintf(stderr, "Cannot list HID devices: %s\n", hid_strerror(err));
    else if (list_only)
        ret = seen ? 0 : -1;
    else if (only && seen > 1)
        ret = -2;
    else if (twins)
        ret = -3;
    else if (pick && unread && serial && strcmp(serial, SERIAL_FALLBACK) == 0)
        ret = -4;
    else if (pick)
        ret = open_path(pick->DevicePath, pick_sn, exclusive);
    else
        tell_none_found(seen);
    free(pick);
    return ret;
}

static void hid_close(void) {
    hid_release();
    if (device_mutex) CloseHandle(device_mutex);
    device_mutex = NULL;
    if (devh != INVALID_HANDLE_VALUE) CloseHandle(devh);
    devh = INVALID_HANDLE_VALUE;
}

static void host_awake(void) {}  /* see the libusb one */

#else /* libusb */

static libusb_device_handle *devh;

static int hid_init(void) { return libusb_init(NULL); }
static void hid_exit(void) { libusb_exit(NULL); }
static int hid_claim(void) { return libusb_claim_interface(devh, HID_IF); }
static void hid_release(void) { libusb_release_interface(devh, HID_IF); }
static int retry_claim(int r) { return r != LIBUSB_ERROR_NO_DEVICE; }
/* The error libusb gives for a device that has left USB. IO and PIPE can also come from one
   that is still there, so they don't count. */
static int hid_gone(int r) { return r == LIBUSB_ERROR_NO_DEVICE; }
static const char *hid_strerror(int r) { return libusb_strerror(r); }
/* See keep_bus_awake() */
static void host_awake(void) {
    if (devh) keep_bus_awake(libusb_get_bus_number(libusb_get_device(devh)));
}

/* One 8-byte feature report SET (cmd) + GET (resp) pair on the HID interface. */
static int hid_xfer(const uint8_t cmd[8], uint8_t resp[8], unsigned timeout_ms) {
    uint8_t c[8];
    memcpy(c, cmd, 8);
    memset(resp, 0, 8);
    int r = libusb_control_transfer(devh,
        LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE | LIBUSB_ENDPOINT_OUT,
        HID_SET_REPORT, (3 << 8) | 0x01, HID_IF, c, 8, timeout_ms);
    if (r != 8) return r < 0 ? r : LIBUSB_ERROR_IO;
    r = libusb_control_transfer(devh,
        LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE | LIBUSB_ENDPOINT_IN,
        HID_GET_REPORT, (3 << 8) | 0x01, HID_IF, resp, 8, timeout_ms);
    return r == 8 ? 0 : (r < 0 ? r : LIBUSB_ERROR_IO);
}

/* Open the stick whose iSerial matches `serial` (if given), else the index-th stick; index < 0:
   the only stick, and none (-2) when several are connected, with the ones that cannot be
   opened. A serial that several sticks have (the fallback serial of flash chips without a UID)
   opens none either (-3), and nor does that serial while another stick cannot be opened or read: it
   could be a second one (-4). All from one listing, and a listing that fails opens nothing. The claim is always
   exclusive among libusb programs, so `exclusive` changes nothing here.
   list_only: print the sticks instead. */
static int open_device(const char *serial, int index, int list_only, int exclusive) {
    (void)exclusive;
    libusb_device **list, *locked = NULL;
    ssize_t n = libusb_get_device_list(NULL, &list);
    int seen = 0, n_locked = 0, ret = -1, twins = 0, unread = 0, only = !serial && index < 0 && !list_only;
    if (n < 0) {
        fprintf(stderr, "Cannot list USB devices: %s\n", libusb_strerror((int)n));
        return -1;
    }
    for (ssize_t i = 0; i < n && (ret != 0 || only || serial); i++) {
        struct libusb_device_descriptor dd;
        libusb_device_handle *h;
        char sn[64] = "";
        if (libusb_get_device_descriptor(list[i], &dd) != 0 || !is_board(dd.idVendor, dd.idProduct)) continue;
        if (libusb_open(list[i], &h) != 0) {
            /* Counted as attached, so that it makes "several"; else its message comes below */
            if (only) {
                locked = list[i];
                n_locked++;
            } else {
                fprintf(stderr, "bus %u addr %u: cannot open (permissions?)\n",
                        libusb_get_bus_number(list[i]), libusb_get_device_address(list[i]));
                unread++;
            }
            continue;
        }
        if (dd.idProduct != PID_MS2130) {   /* skip MS2131 and MS2130S cards still on the stock firmware */
            char mf[32] = "";
            int len = dd.iManufacturer
                ? libusb_get_string_descriptor_ascii(h, dd.iManufacturer, (unsigned char *)mf, sizeof(mf)) : 0;
            if (len <= 0 || !mf[0]) {
                libusb_close(h);
                if (!only) {
                    unread++;
                    continue;
                }
                fprintf(stderr, "Cannot read a card's manufacturer. Choose a stick with -s or -i.\n");
                if (ret == 0) libusb_close(devh);
                libusb_free_device_list(list, 1);
                return -1;
            }
            if (strcmp(mf, FW_MANUFACTURER) != 0) {
                libusb_close(h);
                continue;
            }
        }
        if (dd.iSerialNumber
            && libusb_get_string_descriptor_ascii(h, dd.iSerialNumber, (unsigned char *)sn, sizeof(sn)) < 0) {
            sn[0] = 0;
            unread++;
        }
        if (list_only) {
            printf("%d: bus %u addr %u serial %s\n", seen, libusb_get_bus_number(list[i]),
                   libusb_get_device_address(list[i]), sn);
            libusb_close(h);
        } else if (ret == 0 && serial && strcmp(sn, serial) == 0) {
            twins = 1;      /* a second stick with this serial: -s does not say which one */
            libusb_close(h);
        } else if (ret != 0 && (serial ? strcmp(sn, serial) == 0 : seen == (only ? 0 : index))) {
            devh = h;
            dev_pid = dd.idProduct;
            snprintf(dev_serial, sizeof(dev_serial), "%s", sn);
            ret = 0;
        } else {
            libusb_close(h);
        }
        seen++;
    }
    if (twins || (only && seen + n_locked > 1)) {
        if (ret == 0) libusb_close(devh);
        libusb_free_device_list(list, 1);
        return twins ? -3 : -2;
    }
    if (ret == 0 && unread && serial && strcmp(serial, SERIAL_FALLBACK) == 0) {
        libusb_close(devh);
        libusb_free_device_list(list, 1);
        return -4;
    }
    if (locked)
        fprintf(stderr, "bus %u addr %u: cannot open (permissions?)\n", libusb_get_bus_number(locked),
                libusb_get_device_address(locked));
    libusb_free_device_list(list, 1);
    if (list_only) return seen ? 0 : -1;
    if (ret != 0) {
        tell_none_found(seen);
        return -1;
    }
    libusb_set_auto_detach_kernel_driver(devh, 1);
    int r = libusb_claim_interface(devh, HID_IF);
    if (r < 0) {
        fprintf(stderr, "claim_interface(%d) failed: %s\n", HID_IF, libusb_strerror(r));
        libusb_close(devh);
        return -1;
    }
    return 0;
}

static void hid_close(void) {
    libusb_release_interface(devh, HID_IF);
    libusb_close(devh);
}

#endif

/* Sticks like the opened one, and ROM loaders of its board */
static int scan_cards(const char *serial, int *roms) {
    int all;
    return count_cards(dev_pid, serial, 1, &all, roms);
}

static int read_page(uint8_t page, uint8_t out[6]) {
    uint8_t cmd[8] = { OP_STATUS, page };
    uint8_t resp[8];
    int r = hid_xfer(cmd, resp, CTRL_TIMEOUT_MS);
    if (r < 0) return r;
    if (resp[0] != OP_STATUS || resp[1] != page) return 1; /* firmware lacks the status op */
    memcpy(out, resp + 2, 6);
    return 0;
}

/*
 * Settings op 0xA2: set (if do_set) and read back one key. Returns 1 if unsupported,
 * 3 if saving to flash failed (message printed). Saved keys can erase a flash sector, so
 * they get a longer timeout.
 */
static int config_op(uint8_t key, int do_set, uint8_t val, uint8_t *out) {
    static const char *err[] = { "ok", "no settings store (flash smaller than 128 KB?)",
                                 "flash write/verify failed", "unknown field" };
    uint8_t cmd[8] = { OP_CONFIG, key, (uint8_t)(do_set ? 1 : 0), val };
    uint8_t resp[8];
    int r = hid_xfer(cmd, resp, (key & CFG_SAVED) ? SAVE_TIMEOUT_MS : CTRL_TIMEOUT_MS);
    if (r < 0) return r;
    if (resp[0] != OP_CONFIG || resp[1] != key || resp[3] != 1) return 1;
    *out = resp[2];
    if (do_set && (key & CFG_SAVED) && resp[4] != 0) {
        fprintf(stderr, "Saving failed: %s\n", resp[4] < 4 ? err[resp[4]] : "unknown error");
        return 3;
    }
    return 0;
}

static const char *saved_name(uint8_t v, const char *on, const char *off) {
    return v == SAVED_UNSET ? "not saved (built-in default)" : v ? on : off;
}

#define PB_ON_DESC "on (pillarbox/letterbox)"
#define PB_OFF_DESC "off (stretch)"
#define PB_NATIVE_DESC "native (1:1 in the top-left corner; larger inputs fitted there)"
static const char *pillarbox_saved(uint8_t v) {
    return v == 2 ? PB_NATIVE_DESC : saved_name(v, PB_ON_DESC, PB_OFF_DESC);
}
static const char *layout_name(uint8_t v) {
    return v == 2 ? "native" : v ? "pillarbox" : "stretch";
}
#define LAT_LOW_DESC "low (shortest latency)"
#define LAT_TF_DESC "tearfree (two buffers)"
#define LAT_EX_DESC "extreme (low, with first-copy, fast-sdram and fast-usb on)"
static const char *latency_saved(uint8_t v) {
    return v == 2 ? LAT_EX_DESC : saved_name(v, LAT_LOW_DESC, LAT_TF_DESC);
}

/* CFG_OUT_LEVEL */
#define OUT_0DB 0x79
#define OUT_MIN 0x30           /* -73 dB, mute below */
#define OUT_MAX 0x7F           /* +6 dB */

static const char *level_name(uint8_t v) {
    static char buf[16];
    if (v == SAVED_UNSET) return "not saved (built-in default)";
    if (v < OUT_MIN) return "mute";
    snprintf(buf, sizeof buf, "%+d dB", (v > OUT_MAX ? OUT_MAX : v) - OUT_0DB);
    return buf;
}

/* pattern [off|NAME]: the chip's pattern generator in the USB capture of a locked HDMI input (not saved).
   HDMI OUT is tapped before it and keeps the live picture. */
static const char *const pattern_names[] = { "off", "black", "blue", "green", "red", "white", "grid", "hgradient",
    "vgradient", "bars", "hgrey", "vgrey", "greybars", "rgbw", "stripes", "redramp", "greenramp", "blueramp" };
#define N_PATTERNS ((int)(sizeof pattern_names / sizeof *pattern_names))

static int pattern_cmd(int argc, char **argv, int argi) {
    int set = 0, r;
    uint8_t v = 0, b = 0;
    if (argi < argc) {
        for (int i = 0; i < N_PATTERNS && !set; i++)
            if (strcmp(argv[argi], pattern_names[i]) == 0) { set = 1; v = (uint8_t)i; }
        if (!set || argi + 1 < argc) {
            fprintf(stderr, "Patterns:");
            for (int i = 0; i < N_PATTERNS; i++) fprintf(stderr, " %s", pattern_names[i]);
            fprintf(stderr, "\n");
            return 3;
        }
    }
    if ((r = config_op(CFG_PATTERN, set, v, &v)) == 1) {
        fprintf(stderr, "Firmware has no test pattern setting\n");
        return 3;
    }
    if (r != 0) return r;
    if (v && config_op(CFG_BLANK, 0, 0, &b) != 0) b = 0;    /* only for whether there is an HDMI OUT */
    printf("pattern: %s%s%s%s\n", v < N_PATTERNS ? pattern_names[v] : "?",
           v ? " (in the USB capture while an input is locked; " : "",
           (v && (b & BLANK_HAS_OUT)) ? "HDMI OUT keeps the live picture; " : "",
           v ? "off again after a replug)" : "");
    return 0;
}

/*
 * blank [off|on|COLOUR] [--out|--capture] [--mute]: a solid colour in place of the picture, on HDMI
 * OUT and in the USB capture together unless one is named. Not saved: a stick always boots showing
 * its input. With one side blanked the other is still live, and the output says so every time.
 */
static const char *const blank_colours[6] = { "off", "black", "white", "red", "green", "blue" };

static int no_blank(void) {
    fprintf(stderr, "Firmware has no blank setting (update the firmware)\n");
    return 3;
}

static void print_blank(uint8_t v, uint8_t pattern) {
    uint8_t c = v & BLANK_COLOUR;
    int out = (v & BLANK_OUT) != 0, cap = (v & BLANK_CAPTURE) != 0, has_out = (v & BLANK_HAS_OUT) != 0;
    const char *name = c < 6 ? blank_colours[c] : "?";
    if (c == 0 || (!out && !cap)) {
        if (pattern) printf("blank: off (the USB capture shows the test pattern%s)\n", has_out ? ", HDMI OUT the live picture" : "");
        else printf("blank: off (%s the live picture)\n", has_out ? "HDMI OUT and the USB capture show" : "the USB capture shows");
        return;
    }
    if (out && cap) printf("blank: %s on HDMI OUT and in the USB capture", name);
    else if (out) printf("blank: %s on HDMI OUT only", name);
    else printf("blank: %s in the USB capture%s", name, has_out ? " only" : "");
    if (!(v & BLANK_MUTE)) printf(", audio still on\n");
    else printf(", %saudio off too\n", (out && cap) ? "" : out ? "HDMI OUT " : has_out ? "capture " : "");
    if (out && !cap) printf("WARNING: the USB capture still shows the %s.\n", pattern ? "test pattern" : "live picture");
    if (cap && !out && has_out) printf("WARNING: HDMI OUT still shows the live picture.\n");
    printf("Off again with \"blank off\" or a replug.\n");
}

static int blank_cmd(int argc, char **argv, int argi) {
    int set = 0, r;
    uint8_t v = 0, scope = 0, mute = 0, got = 0, pat = 0;
    for (int i = argi; i < argc; i++) {
        const char *a = strcmp(argv[i], "on") == 0 ? "black" : argv[i];
        int k = 0;
        if (strcmp(a, "--out") == 0) scope |= BLANK_OUT;
        else if (strcmp(a, "--capture") == 0) scope |= BLANK_CAPTURE;
        else if (strcmp(a, "--mute") == 0) mute = BLANK_MUTE;
        else {
            while (k < 6 && strcmp(a, blank_colours[k]) != 0) k++;
            if (k == 6 || set) {
                fprintf(stderr, "blank [off|on|black|white|red|green|blue] [--out|--capture] [--mute]\n");
                return 3;
            }
            set = 1;
            v = (uint8_t)k;
        }
    }
    if (!set && (scope || mute)) {
        fprintf(stderr, "blank: say what to show as well: on, off or a colour (for example \"blank on --mute\")\n");
        return 3;
    }
    if (scope == (BLANK_OUT | BLANK_CAPTURE)) {
        fprintf(stderr, "blank: --out or --capture, not both (without either, both are blanked)\n");
        return 3;
    }
    if (set && !v && (scope || mute)) {
        fprintf(stderr, "blank off takes no option: it ends the blank on HDMI OUT and in the USB capture, and the mute\n");
        return 3;
    }
    if (set && v) v |= (uint8_t)(scope | mute);
    if (scope == BLANK_OUT) {           /* ask first: a stick without HDMI OUT is sent nothing */
        if ((r = config_op(CFG_BLANK, 0, 0, &got)) == 1) return no_blank();
        if (r != 0) return r;
        if (!(got & BLANK_HAS_OUT)) {
            fprintf(stderr, "This stick has no HDMI OUT: nothing was changed\n");
            return 3;
        }
    }
    if ((r = config_op(CFG_BLANK, set, v, &got)) == 1) return no_blank();
    if (r != 0) return r;
    if (config_op(CFG_PATTERN, 0, 0, &pat) != 0) pat = 0;
    print_blank(got, pat);
    return 0;
}

static int jack_level_cmd(int argc, char **argv, int argi) {
    int save = 0, set = 0, r;
    uint8_t v = 0, sv = SAVED_UNSET;
    for (int i = argi; i < argc; i++) {
        char *end;
        long db = strtol(argv[i], &end, 10);
        if (strcmp(argv[i], "--save") == 0) save = 1;
        else if (!set && strcmp(argv[i], "mute") == 0) set = 1;
        else if (!set && end != argv[i] && *end == '\0' && db >= OUT_MIN - OUT_0DB && db <= OUT_MAX - OUT_0DB) {
            set = 1;
            v = (uint8_t)(db + OUT_0DB);
        } else {
            fprintf(stderr, "Level: %d to %+d (dB) or mute\n", OUT_MIN - OUT_0DB, OUT_MAX - OUT_0DB);
            return 3;
        }
    }
    if ((r = config_op(CFG_OUT_LEVEL, set, v, &v)) == 1) {
        fprintf(stderr, "No output jack level here (needs an MS2131 or MS2131S card with jacks and a build that has it)\n");
        return 3;
    }
    if (r != 0) return r;
    if ((r = config_op((uint8_t)(CFG_OUT_LEVEL | CFG_SAVED), save, v, &sv)) != 0) return r;
    printf("live : %s\n", level_name(v));
    printf("saved: %s\n", level_name(sv));
    return 0;
}

static int no_setting(uint8_t key) {
    fputs(key == CFG_HDR ? "Firmware has no HDR setting (MS2131 and MS2131S builds with HDR support only)\n"
          : "This card's firmware does not have this setting (other board or older firmware)\n", stderr);
    return 3;
}

/* Does the firmware know this? 0, or 3 after printing why not */
static int need_proto(const status_t *s, uint8_t least, const char *what) {
    if (s->proto >= least) return 0;
    fprintf(stderr, "Firmware status protocol %u has no %s (needs >= %u)\n", s->proto, what, least);
    return 3;
}

/* One of the words, --save, or both, in any order: *val = which word, -1 = none. 0, or 2 for anything else */
static int parse_choice(int argc, char **argv, int argi, const char *const *words, int n, int *val, int *save) {
    *val = -1;
    *save = 0;
    for (int i = argi; i < argc; i++) {
        int k = 0;
        if (strcmp(argv[i], "--save") == 0) { *save = 1; continue; }
        while (k < n && strcmp(argv[i], words[k]) != 0) k++;
        if (k == n || *val >= 0) return 2;
        *val = k;
    }
    return 0;
}

/* The boot default of a setting, after storing v there if asked to */
static int saved_default(uint8_t key, int save, uint8_t v, uint8_t *sv) {
    int r = save ? config_op((uint8_t)(key | CFG_SAVED), 1, v, sv) : config_op((uint8_t)(key | CFG_SAVED), 0, 0, sv);
    if (r == 1 && !save) {
        *sv = SAVED_UNSET;      /* firmware predates the settings store */
        r = 0;
    }
    return r;
}

#define FIT_ON_DESC "on (over-budget inputs are stored narrower: softer, but shown)"
#define FIT_OFF_DESC "off (over-budget inputs show OUT OF RANGE)"
#define FS_ON_DESC "on (282 MHz SDRAM clock at 2560x1440 with latency low, if the chip passed the boot test)"
#define FS_OFF_DESC "off (up to 210 MHz unless latency is extreme; 273 for 2560x1440 at 60 fps)"
#define FU_ON_DESC "on (320 MHz USB bus clock at 2560x1440 YUY2 with latency low)"
#define FU_OFF_DESC "off (250 MHz unless latency is extreme; 309 for 2560x1440 at 60 fps)"
#define FC_ON_DESC "on (finds the first copy of 30 fps games in 30 fps YUY2 with latency low)"
#define FC_OFF_DESC "off (no search unless latency is extreme)"
#define HPD_ON_DESC "on-stream (HPD only while a UVC/UAC stream is open, lowest idle power)"
#define HPD_OFF_DESC "always (source always sees a display)"
#define HDR_ON_DESC "on (the source sees the HDMI OUT monitor's HDR support)"
#define HDR_OFF_DESC "off (HDR removed from the EDID, as stock)"
#define LI_ON_DESC "on (mixed into the USB audio)"
#define LI_OFF_DESC "off"

/*
 * The settings with two values. No value = show live and saved; a value sets the live setting; --save
 * also stores it (or, with no value, the current live one) as the boot default.
 */
typedef struct {
    const char *name;
    uint8_t key;
    const char *words[2];               /* off, on */
    const char *off_desc, *on_desc;
    uint8_t proto;                      /* status protocol it needs, 0 = the answer to the key says it */
    const char *what;                   /* for need_proto() */
    int latency;                        /* 1 = latency extreme forces it on */
} setting_t;
static const setting_t settings[] = {
    { "hpd", CFG_HPD_ON_STREAM, { "always", "on-stream" }, HPD_OFF_DESC, HPD_ON_DESC, 10, "HPD policy", 0 },
    { "fit", CFG_FIT, { "off", "on" }, FIT_OFF_DESC, FIT_ON_DESC, 11, "fit setting", 0 },
    { "first-copy", CFG_FIRST_COPY, { "off", "on" }, FC_OFF_DESC, FC_ON_DESC, 15, "first-copy setting", 1 },
    { "fast-sdram", CFG_FAST_SDRAM, { "off", "on" }, FS_OFF_DESC, FS_ON_DESC, 16, "fast-sdram setting", 1 },
    { "fast-usb", CFG_FAST_USB, { "off", "on" }, FU_OFF_DESC, FU_ON_DESC, 20, "fast-usb setting", 1 },
    { "hdr", CFG_HDR, { "off", "on" }, HDR_OFF_DESC, HDR_ON_DESC, 0, NULL, 0 },
    { "line-in", CFG_LINE_IN, { "off", "on" }, LI_OFF_DESC, LI_ON_DESC, 0, NULL, 0 },
};
#define N_SETTINGS (sizeof settings / sizeof *settings)

static int read_status(status_t *s);

static int setting_cmd(const setting_t *c, int argc, char **argv, int argi) {
    status_t s = { 0 };
    int save, val, r;
    uint8_t v = 0, sv = SAVED_UNSET;
    if (c->proto && ((r = read_status(&s)) != 0 || (r = need_proto(&s, c->proto, c->what)) != 0)) return r;
    if ((r = parse_choice(argc, argv, argi, c->words, 2, &val, &save)) != 0) return r;
    if ((r = config_op(c->key, val >= 0, val == 1, &v)) != 0) return r == 1 ? no_setting(c->key) : r;
    if ((r = saved_default(c->key, save, v, &sv)) != 0) return r;
    printf("live : %s\n", v ? c->on_desc : c->off_desc);
    printf("saved: %s\n", saved_name(sv, c->on_desc, c->off_desc));
    /* These switches keep their own values even while extreme forces them on */
    if (c->latency && s.extreme)
        fprintf(stderr, "Latency extreme overrides this setting. To use the individual settings, run\n"
                        "  open-ms2130-ctl latency low --save\n"
                        "or choose latency tearfree --save, then reopen the stream.\n");
    if (c->key == CFG_FAST_SDRAM && v && !(s.sdram_clock & SDRAM_TESTED))
        printf("Not tested for 282 MHz yet, so it stays at 210. The test runs at boot: use --save and replug.\n");
    return 0;
}

/* The same for the three values of the latency setting */
static int latency_cmd(int argc, char **argv, int argi) {
    static const char *const words[3] = { "tearfree", "low", "extreme" };
    status_t s = { 0 };
    int save, val, r;
    uint8_t v = 0, sv = SAVED_UNSET;
    if ((r = parse_choice(argc, argv, argi, words, 3, &val, &save)) != 0) return r;
    if (val == 2 && ((r = read_status(&s)) != 0 || (r = need_proto(&s, 20, "extreme mode")) != 0)) return r;
    r = config_op(CFG_LOW_LATENCY, val >= 0, (uint8_t)(val > 0 ? val : 0), &v);
    if (r != 0) return r == 1 ? no_setting(CFG_LOW_LATENCY) : r;
    if ((r = saved_default(CFG_LOW_LATENCY, save, v, &sv)) != 0) return r;
    printf("live : %s\n", v == 2 ? LAT_EX_DESC : v ? LAT_LOW_DESC : LAT_TF_DESC);
    printf("saved: %s\n", latency_saved(sv));
    if (val == 2 && !(s.sdram_clock & SDRAM_TESTED))
        printf("The SDRAM hasn't been tested for 282 MHz since the last start, so it stays at 210 MHz for now.\n"
               "%s\n", save ? "The test runs at boot: restart the stick once (restart --reload, or replug)."
                           : "The test runs at boot: use --save, then restart the stick (restart --reload, or replug).");
    return 0;
}

/* pillarbox [on|off|native] [--save]: the picture's layout in the UVC frame (native: protocol >= 22) */
static int pillarbox_cmd(int argc, char **argv, int argi) {
    static const char *const words[3] = { "off", "on", "native" };
    status_t s;
    int save, val, r;
    uint8_t v = 0, sv = SAVED_UNSET;
    if ((r = parse_choice(argc, argv, argi, words, 3, &val, &save)) != 0) return r;
    if (val == 2 && is_s_pid(dev_pid)) {
        fprintf(stderr, "The MS2130S and MS2131S do not support native layout\n");
        return 3;
    }
    if (val == 2 && ((r = read_status(&s)) != 0 || (r = need_proto(&s, 22, "native layout")) != 0)) return r;
    r = config_op(CFG_PILLARBOX, val >= 0, (uint8_t)(val > 0 ? val : 0), &v);
    if (r != 0) return r == 1 ? no_setting(CFG_PILLARBOX) : r;
    if (val == 2 && v != 2) {
        fprintf(stderr, "This board has no native layout (MS2130/MS2131 only); now: %s\n", layout_name(v));
        return 3;
    }
    if ((r = saved_default(CFG_PILLARBOX, save, v, &sv)) != 0) return r;
    printf("live : %s\n", v == 2 ? PB_NATIVE_DESC : v ? PB_ON_DESC : PB_OFF_DESC);
    printf("saved: %s\n", pillarbox_saved(sv));
    return 0;
}

/*
 * usb2: force the stick to connect at USB 2.0 High-Speed (for testing the High-Speed path on
 * a USB 3.0 port). Saved in flash, applied at the next replug; "settings reset" clears it.
 */
static const char *usb2_saved(uint8_t v) {
    return saved_name(v, "on (force USB 2.0 High-Speed)", "off (SuperSpeed capable)");
}

static int usb2_cmd(int argc, char **argv, int argi) {
    uint8_t live = 0, sv = SAVED_UNSET;
    int r, set = -1;
    if (argi < argc) {
        if (argi + 1 < argc) return 2;
        if (strcmp(argv[argi], "on") == 0) set = 1;
        else if (strcmp(argv[argi], "off") == 0) set = 0;
        else return 2;
    }
    if ((r = config_op(CFG_FORCE_USB2, 0, 0, &live)) == 1) {
        fprintf(stderr, "Firmware has no force-USB 2.0 setting (update the firmware)\n");
        return 3;
    } else if (r != 0) {
        return r;
    }
    if ((r = config_op((uint8_t)(CFG_FORCE_USB2 | CFG_SAVED), set >= 0, (uint8_t)(set > 0), &sv)) != 0) return r;
    printf("this boot: %s\n", live ? "USB 2.0 High-Speed forced" : "USB 3.0 SuperSpeed capable");
    printf("saved    : %s\n", usb2_saved(sv));
    if (set >= 0 && set != live) printf("To apply: open-ms2130-ctl restart, or replug the stick.\n");
    return 0;
}

/*
 * restart: 0xFFFF = 1 resets the 8051, written through the XDATA op (0xB6), so it works with any
 * firmware version. The firmware that is already in code memory starts again and reads the saved
 * settings; the flash image is not loaded again (only a power-on does that).
 *
 * The card must answer before the reset and be gone from USB after it. Any other failure, such
 * as a timeout or another program holding the device, is reported as it is: it says nothing
 * about a restart.
 */
#define RESTART_BACK_STEPS 50   /* 5 s */
static int restart_cmd(void) {
    uint8_t cmd[8] = { OP_WRITE_XDATA, 0xFF, 0xFF, 0x01 }, resp[8], d[6];
    int r;
    int roms;
    if ((r = read_page(0, d)) != 0) return r; /* also no reset after a reply that isn't ours */
    host_awake();
    (void)hid_xfer(cmd, resp, 500); /* the card leaves USB: the answer never comes */
    sleep_ms(S_LEAVE_MS);           /* and ask only once */
    if ((r = read_page(0, d)) >= 0) {
        fprintf(stderr, "The card still answers: it did not restart\n");
        return 3;
    }
    if (!hid_gone(r)) {
        fprintf(stderr, "Could not tell whether the card restarted: %s\n", hid_strerror(r));
        return 3;
    }
    printf("Restarting: the card is back in a few seconds, with its saved settings.\n"
           "It runs the firmware it already had in memory: after a flash, use restart --reload\n"
           "or replug it.\n");
    fflush(stdout);
#ifdef __linux__
    /* host_awake() only lasts as long as this program: stay until the card is listed again */
    for (r = 0; r < RESTART_BACK_STEPS && scan_cards(dev_serial, &roms) < 1; r++) sleep_ms(STEP_MS);
#else
    (void)roms;
#endif
    return 0;
}

/*
 * restart --reload: through the mask ROM's flash loader (HID op 0xA4), which loads the image in
 * the flash again: what a replug does. The firmware checks the image before it agrees, then
 * leaves USB once it has answered, and comes back about 3.5 s later. Older firmware leaves later:
 * it is still listed but does not answer while the loader reads the flash. It comes back as itself with
 * the new firmware, or as the ROM loader when the loader did not accept the image.
 */
#define RELOAD_READY_TRIES 20   /* 10 s */

static int reload_cmd(void) {
    uint8_t cmd[8] = { OP_RELOAD, 1, 'L', 'D' }, resp[8], d[6];
    status_t s;
    int r, same_before, roms_before, roms, i;
    if ((r = read_status(&s)) != 0) return r;
    if (s.proto < PROTO_RELOAD) {
        fprintf(stderr, "Firmware status protocol %u cannot load the flash image again (needs >= %u).\n"
                        "Unplug and replug the card to start a new image.\n", s.proto, PROTO_RELOAD);
        return 3;
    }
    if (!(s.build_flags & BUILD_RELOAD)) {
        fprintf(stderr, "This firmware cannot load the flash image again: this build has no reload.\n"
                        "Unplug and replug the card to start a new image.\n");
        return 3;
    }
    /* Cards without a flash UID share a fallback serial. Wait for the full count to return. */
    same_before = scan_cards(dev_serial, &roms_before);
    if (same_before < 1) {
        fprintf(stderr, "Cannot locate the selected card before reload. Nothing was restarted.\n");
        return 3;
    }
    host_awake();
    /* An MS2130S refuses with 5 until it has written its flash header back, about 5 s after a start */
    for (i = 0; i < RELOAD_READY_TRIES; i++) {
        if ((r = hid_xfer(cmd, resp, 1000)) < 0) return r;
        if (resp[0] != OP_RELOAD || resp[1] != 1) return 1;
        if (!is_s_pid(dev_pid) || resp[2] != 5) break;
        sleep_ms(500);
    }
    if (resp[2] != 0) {
        fprintf(stderr, "%s\n",
                resp[2] == 3 ? "Refused: the flash holds no firmware image (no header). Nothing was restarted.\n"
                               "Write an image with open-ms2130-flash before you unplug the card."
                : resp[2] == 4 ? "Refused: the image in the flash cannot be started this way (it lacks the code at\n"
                                 "0xF6E3 that a reload needs, like releases before this feature).\n"
                                 "Unplug and replug the card to start it."
                : resp[2] == 5 && is_s_pid(dev_pid) ?
                                 "Refused: the firmware has not finished writing its flash header back after its\n"
                                 "start. Nothing was restarted. Leave the card plugged in and try again."
                : resp[2] == 5 ? "Refused: the chip is not in the state for a reload (0xFF10 is not 2).\n"
                                 "Unplug and replug the card."
                : "Refused by the firmware. Unplug and replug the card to start a new image.");
        return 3;
    }
    if (is_s_pid(dev_pid)) sleep_ms(S_LEAVE_MS);
    for (i = 0, r = 0; i < LEAVE_STEPS && !hid_gone(r); i++) {
        sleep_ms(STEP_MS);
        r = read_page(0, d);
    }
    if (r >= 0) {
        fprintf(stderr, "The card still answers: it did not reload\n");
        return 3;
    }
    if (!hid_gone(r)) {
        fprintf(stderr, "The card stopped answering but did not leave USB (%s).\nUnplug and replug it.\n", hid_strerror(r));
        return 3;
    }
    for (i = 0; i < BACK_STEPS; i++) {
        int same = scan_cards(dev_serial, &roms);
        if (same >= same_before) {
            printf("Reloaded: the card is back and runs the image from the flash, with its saved settings.\n");
            return 0;
        }
        if (roms > roms_before) {
            fprintf(stderr, "The card came back as the ROM loader (%04x:%04x): its loader did not accept the image\n"
                            "in the flash (wrong checksum?). Write an image now with\n"
                            "  open-ms2130-flash -b %s IMAGE\n"
                            "No replug is needed for that.\n",
                    is_s_pid(dev_pid) ? VID : VID_ROM, is_s_pid(dev_pid) ? PID_ROM_S : PID_ROM,
                    board_arg(dev_pid));
            return 3;
        }
        sleep_ms(STEP_MS);
    }
    fprintf(stderr, "The card did not come back within %d s. Unplug and replug it.\n",
            BACK_STEPS * STEP_MS / 1000);
    return 3;
}

/* One line of the saved defaults, if this firmware has the setting */
static int print_saved(const char *name, uint8_t key, const char *(*text)(uint8_t)) {
    uint8_t v;
    int r = config_op((uint8_t)(key | CFG_SAVED), 0, 0, &v);
    if (r == 0) printf("%-11s: %s\n", name, text(v));
    return r < 0 ? r : 0;
}

static int settings_cmd(int argc, char **argv, int argi) {
    static const char *st[] = { "disabled (flash < 128 KB or unreadable)", "empty (built-in defaults)",
                                "loaded" };
    status_t s;
    uint8_t d[6], v;
    int r;
    if (argi < argc) {
        if (strcmp(argv[argi], "reset") != 0 || argi + 1 < argc) return 2;
        if ((r = config_op(CFG_RESET_SAVED, 1, 0, &v)) != 0) return r;
        printf("Saved defaults cleared; the next replug uses the built-in defaults.\n");
    }
    if ((r = read_page(4, d)) != 0) return r;
    s.proto = d[0];
    if ((r = need_proto(&s, 5, "settings store")) != 0) return r;
    if ((r = read_page(12, d)) != 0) return r;
    printf("Store      : %s, %u/256 records used, flash 2^%u bytes\n",
           d[0] < 3 ? st[d[0]] : "?", le16(d + 1), d[5]);
    printf("latency    : %s\n", latency_saved(d[3]));
    printf("pillarbox  : %s\n", pillarbox_saved(d[4]));
    if ((r = print_saved("usb2", CFG_FORCE_USB2, usb2_saved)) != 0) return r;
    for (size_t i = 0; i < N_SETTINGS; i++) {
        const setting_t *c = &settings[i];
        if ((r = config_op((uint8_t)(c->key | CFG_SAVED), 0, 0, &v)) < 0) return r;
        if (r == 0) printf("%-11s: %s\n", c->name, saved_name(v, c->on_desc, c->off_desc));
    }
    return print_saved("jack-level", CFG_OUT_LEVEL, level_name);
}

/* Read-only raw SPI transaction via debug op 0xDA: returns 7 bytes read after `skip` dummies */
static int spi_raw(const uint8_t *out, uint8_t nout, uint8_t skip, uint8_t in[7]) {
    uint8_t cmd[8] = { OP_DBG_SPI, nout, 0, 0, 0, 0, skip };
    uint8_t resp[8];
    memcpy(cmd + 2, out, nout);
    int r = hid_xfer(cmd, resp, CTRL_TIMEOUT_MS);
    if (r < 0) return r;
    if (resp[0] != OP_DBG_SPI) return 1;
    memcpy(in, resp + 1, 7);
    return 0;
}

/* Read SPI flash through the ms213x_flash-compatible 0xF7 op (256-byte page buffer). */
static int flash_read(uint32_t addr, uint8_t *buf, uint32_t len) {
    while (len) {
        uint16_t n = len > 256 ? 256 : (uint16_t)len;
        uint8_t cmd[8] = { OP_FLASH_READ, 0x01, (uint8_t)(addr >> 16), (uint8_t)(addr >> 8), (uint8_t)addr,
                           (uint8_t)(n >> 8), (uint8_t)n };
        uint8_t resp[8];
        int r = hid_xfer(cmd, resp, CTRL_TIMEOUT_MS);
        if (r < 0) return r;
        for (uint16_t off = 0; off < n; off += 8) {
            uint8_t c2[8] = { OP_FLASH_READ, 0x00, 0, 0, 0, (uint8_t)(off >> 8), (uint8_t)off };
            if ((r = hid_xfer(c2, resp, CTRL_TIMEOUT_MS)) < 0) return r;
            memcpy(buf + off, resp, (size_t)(n - off < 8 ? n - off : 8));
        }
        addr += n; buf += n; len -= n;
    }
    return 0;
}

/* Capture the entire NOR, including settings and EDID. Never overwrite an existing backup. */
static int backup_flash(const char *path) {
    uint8_t op = 0x9f, id[7], page[256];
    int r = spi_raw(&op, 1, 0, id);
    if (r) return r;
    if (!id[0] || id[0] == 0xff || id[2] < 16 || id[2] > 24) {
        fprintf(stderr, "Unsupported JEDEC ID %02x%02x%02x\n", id[0], id[1], id[2]);
        return 3;
    }
    uint32_t size = 1u << id[2];
    uint8_t *data = malloc(size);
    if (!data) return LIBUSB_ERROR_NO_MEM;
    fprintf(stderr, "Reading %u bytes twice for verification\n", size);
    r = flash_read(0, data, size);
    for (uint32_t off = 0; !r && off < size; off += sizeof page) {
        r = flash_read(off, page, sizeof page);
        if (!r && memcmp(data + off, page, sizeof page)) {
            fprintf(stderr, "Flash reads disagree at page 0x%06x\n", off);
            r = 3;
        }
    }
    if (!r) {
        FILE *f = fopen(path, "wbx");
        if (!f) { perror(path); r = 3; }
        else {
            size_t n = fwrite(data, 1, size, f);
            if (fclose(f) || n != size) {
                fprintf(stderr, "Incomplete backup: %s\n", path);
                r = 3;
            } else fprintf(stderr, "Saved %u matching bytes to %s\n", size, path);
        }
    }
    free(data);
    return r;
}

static int print_flashread(uint32_t addr, uint32_t len) {
    uint8_t *buf = malloc(len ? len : 1);
    int r;
    if (!buf) return -1;
    if ((r = flash_read(addr, buf, len)) == 0) {
        int skipping = 0;
        for (uint32_t i = 0; i < len; i += 16) {
            uint32_t end = i + 16 < len ? i + 16 : len;
            int same = i > 0 && end == i + 16 && memcmp(buf + i, buf + i - 16, 16) == 0;
            if (same && end < len) { /* like hexdump: '*' for repeated lines, keep the last one */
                if (!skipping) printf("*\n");
                skipping = 1;
                continue;
            }
            skipping = 0;
            printf("%06X:", addr + i);
            for (uint32_t j = i; j < end; j++) printf(" %02X", buf[j]);
            printf("\n");
        }
    }
    free(buf);
    return r;
}

static int print_flash(void) {
    uint8_t in[7], uid[21];
    uint8_t op = 0x9F;
    /* 0x4B, address 00 00 00 (Zbit parts index their UID area with it), 1 dummy byte */
    const uint8_t uid_cmd[4] = { 0x4B, 0x00, 0x00, 0x00 };
    int r = spi_raw(&op, 1, 0, in);
    if (r != 0) return r;
    printf("JEDEC ID   : %02X %02X %02X (manufacturer %02X)\n", in[0], in[1], in[2], in[0]);
    for (int off = 0; off < 16; off += 7) {
        if ((r = spi_raw(uid_cmd, 4, (uint8_t)(1 + off), in)) != 0) return r;
        memcpy(uid + off, in, 7);
    }
    printf("UID (0x4B) : ");
    for (int i = 0; i < 16; i++) printf("%02X", uid[i]);
    printf("\n");
    return 0;
}

static int read_status(status_t *s) {
    uint8_t d[6];
    int r;
    memset(s, 0, sizeof(*s));
    if ((r = read_page(4, d)) != 0) return r;
    s->proto = d[0]; s->uid_valid = d[2];
    if (s->proto >= 4) { s->low_latency = d[3] & 1; s->extreme = s->proto >= 20 && (d[3] & 2); s->build_flags = d[4]; }
    if (s->proto >= 6) s->edid_flags = d[5];
    if ((r = read_page(0, d)) != 0) return r;
    s->flags = d[0]; s->in_w = le16(d + 1); s->in_h = le16(d + 3); s->colorspace = d[5];
    if ((r = read_page(1, d)) != 0) return r;
    s->frame_ticks = le32(d); s->clk_raw = le16(d + 4);
    if ((r = read_page(2, d)) != 0) return r;
    s->audio_rate = le32(d); s->audio_mute = d[4]; s->audio_alt = d[5];
    if ((r = read_page(3, d)) != 0) return r;
    s->fmt_idx = d[0]; s->frame_idx = d[1]; s->interval_100ns = le32(d + 2);
    if ((r = read_page(5, d)) != 0) return r;
    memcpy(s->uid, d, 6);
    if ((r = read_page(6, d)) != 0) return r;
    s->uid_len = s->proto >= 3 ? 16 : 8;
    memcpy(s->uid + 6, d, s->proto >= 3 ? 6 : 2);
    if (s->proto >= 3) {
        if ((r = read_page(10, d)) != 0) return r;
        memcpy(s->uid + 12, d, 4);
    }
    if (s->proto >= 2) {
        if ((r = read_page(7, d)) != 0) return r;
        s->jpeg_last = le24(d); s->jpeg_avg = le24(d + 3);
        if ((r = read_page(8, d)) != 0) return r;
        s->pclk_div = d[0]; s->htot = le16(d + 1); s->vtot = le16(d + 3); s->hw_live = d[5] & 1;
        if ((r = read_page(9, d)) != 0) return r;
        s->jpeg_peak = le24(d);
        s->sdram_clock = d[3];
        s->usb_fast = d[4];
    }
    if (s->proto >= 4) {
        if ((r = read_page(11, d)) != 0) return r;
        s->git_hash = le32(d); s->git_count = le16(d + 4);
    }
    if (s->proto >= 7) {
        if ((r = read_page(13, d)) != 0) return r;
        s->avi_q = d[0]; s->avi_vic = d[1]; s->rgb_full = d[2] & 1;
        s->bpc = (s->proto >= 13 && d[3]) ? d[3] : 8;
    }
    if (s->proto >= 8) {
        if ((r = read_page(14, d)) != 0) return r;
        s->volume = (int16_t)le16(d); s->aud_gain = d[2]; s->aud_health = d[3];
        s->aud_recovers = d[4]; s->aud_fifo_sts = d[5];
    }
    if (s->proto >= 11) {
        if ((r = read_page(15, d)) != 0) return r;
        s->in_state = d[0]; s->fit_flags = d[1]; s->mem_w = le16(d + 2); s->sdram_load = le16(d + 4);
        if ((r = read_page(16, d)) != 0) return r;
        s->raw_w = le16(d); s->raw_h = le16(d + 2); s->in_htot = le16(d + 4);
    }
    if (s->proto >= 17) {
        if ((r = read_page(17, d)) != 0) return r;
        for (int i = 0; i < 3; i++) s->link_err[i] = le16(d + 2 * i);
    }
    s->layout = (s->flags & ST_ASPECT) ? 1 : 0;
    if (s->proto >= 22 && !is_s_pid(dev_pid)) {
        if ((r = read_page(18, d)) != 0) return r;
        s->disp_w = le16(d); s->disp_h = le16(d + 2); s->layout_flags = d[4]; s->layout = d[5];
    }
    return 0;
}


static const char *cs_name(uint8_t cs) {
    static const char *n[] = { "RGB", "YCbCr 4:2:2", "YCbCr 4:4:4", "YCbCr 4:2:0" };
    return cs < 4 ? n[cs] : "?";
}

/* "RGB full range (IT timing)" etc.; just the colour space before protocol 7 */
static const char *cs_desc(const status_t *s) {
    static char b[64];
    if (s->proto < 7 || s->colorspace != 0) return cs_name(s->colorspace);
    snprintf(b, sizeof(b), "RGB %s range (%s)", s->rgb_full ? "full" : "limited",
             s->avi_q == 0xFF ? "DVI" : s->avi_q == 1 ? "AVI Q=limited" : s->avi_q == 2 ? "AVI Q=full"
             : s->avi_vic > 1 ? "CE timing" : "IT timing");
    return b;
}

static void frame_dims(const status_t *s, unsigned *w, unsigned *h) {
    /* protocol >= 9: stock's 11 sizes (>= 12: then 640x360, 384x216, 320x240; >= 14: 2560x1440 and the MS2130S sizes);
     * before: 1080p, 720p, 1024x768, 640x480 */
    static const unsigned short sz9[20][2] = {
        {1920, 1080}, {1600, 1200}, {1360, 768}, {1280, 1024}, {1280, 960}, {1280, 720},
        {1024, 768}, {800, 600}, {720, 576}, {720, 480}, {640, 480},
        {640, 360}, {384, 216}, {320, 240}, {2560, 1440}, {3840, 2160}, {4096, 2160},
        {2560, 1080}, {1920, 1200}, {1280, 800}};
    static const unsigned short sz8[4][2] = {{1920, 1080}, {1280, 720}, {1024, 768}, {640, 480}};
    unsigned i = s->frame_idx ? s->frame_idx - 1u : 0u;
    unsigned n = s->proto >= 14 ? 20u : s->proto >= 12 ? 14u : 11u;
    if (s->proto >= 9) { if (i >= n) i = 0; *w = sz9[i][0]; *h = sz9[i][1]; }
    else               { if (i >= 4) i = 0;  *w = sz8[i][0]; *h = sz8[i][1]; }
}

static const char *fmt_name(const status_t *s) {
    static const char *const n[] = { "YUY2", "MJPEG", "NV12", "RGB24" };    /* the last two: MS2130S */
    return n[(uint8_t)(s->fmt_idx - 1) & 3];
}

static double in_fps(const status_t *s) { return s->frame_ticks ? 24e6 / s->frame_ticks : 0.0; }
static double tmds_mhz(const status_t *s) { return s->clk_raw * 375.0 / 64.0 / 1000.0; }

#define UVC_PAYLOAD 30720.0 /* bulk payload incl. the 12-byte UVC header */
#define UVC_HDR 12.0

typedef struct {
    int valid;        /* live hardware stream with known timing */
    double out_fps;   /* actual output cadence from the timing generator */
    double frame;     /* average image bytes per frame (UVC bytesused) */
    double peak;      /* peak image bytes per frame */
    double mbps;      /* video MB/s on the bus incl. UVC headers */
    double peak_mbps;
    double link_mbps; /* usable link bulk capacity */
} bw_t;

static double with_headers(double bytes) {
    double payloads = bytes > 0 ? (double)(long)((bytes + (UVC_PAYLOAD - UVC_HDR) - 1) / (UVC_PAYLOAD - UVC_HDR)) : 0;
    return bytes + payloads * UVC_HDR;
}

static bw_t bandwidth(const status_t *s) {
    bw_t b = { 0 };
    unsigned ow, oh;
    frame_dims(s, &ow, &oh);
    /* SuperSpeed: 5 Gbps after 8b/10b = 500 MB/s raw; High-Speed bulk max = 13 x 512 B per 125 us */
    b.link_mbps = (s->flags & ST_SUPERSPEED) ? 500.0 : 53.248;
    if (s->proto < 2 || !s->hw_live || !s->htot || !s->vtot) return b;
    if (s->pclk_div) {
        b.out_fps = 480e6 / (s->pclk_div + 1) / ((double)s->htot * s->vtot);
    } else {
        /* MS2130S: the pixel clock has its own PLL and no divider to report. The output follows
         * the input, or every nth frame of it, when that is within 1 % of the committed rate. */
        double fps = s->interval_100ns ? 1e7 / s->interval_100ns : 0.0, in = in_fps(s);
        if (s->fmt_idx == 1 && ow == 3840 && fps > 25) fps = 25;    /* all that USB carries */
        double n = fps > 0 ? (double)(long)(in / fps + 0.5) : 0;
        b.out_fps = (n >= 1 && in / n > fps * 0.99 && in / n < fps * 1.01) ? in / n : fps;
    }
    if (s->fmt_idx == 2 && !s->pclk_div) return b;   /* the MS2130S doesn't measure JPEG sizes */
    if (s->fmt_idx == 2) {
        b.frame = s->jpeg_avg;
        b.peak = s->jpeg_peak;
    } else {
        b.frame = b.peak = (double)ow * oh * (s->fmt_idx == 3 ? 1.5 : s->fmt_idx == 4 ? 3 : 2);
    }
    b.mbps = with_headers(b.frame) * b.out_fps / 1e6;
    b.peak_mbps = with_headers(b.peak) * b.out_fps / 1e6;
    b.valid = 1;
    return b;
}

static void print_build(const status_t *s) {
    if (s->proto < 4) printf("unknown (status protocol %u < 4)\n", s->proto);
    else if (!(s->build_flags & BUILD_GIT)) printf("unknown (built outside git)\n");
    else printf("git %08x, commit #%u%s\n", s->git_hash, s->git_count,
                (s->build_flags & BUILD_DIRTY) ? ", dirty (uncommitted changes)" : "");
}

static const char *latency_name(const status_t *s) {
    if (s->proto < 4) return "low-latency single-buffer (fixed, firmware predates the toggle)";
    if (s->extreme) return "extreme: low, with all latency options on";
    return s->low_latency ? "low (shortest latency, can tear)" : "tearfree (two buffers)";
}

static const char *in_state_name(uint8_t st) {
    static const char *n[] = { "no signal", "live", "fitted", "out-of-range-size", "out-of-range-bandwidth" };
    return st < 5 ? n[st] : "?";
}

static void print_status(const status_t *s) {
    unsigned ow, oh;
    frame_dims(s, &ow, &oh);
    if ((s->flags & ST_LOCKED) && (s->fit_flags & FIT_NO_FRAMES)) {
        printf("HDMI input : a %.2f MHz clock but no picture: a bad cable or connection, or a source above\n"
               "             340 MHz (e.g. 4K60), whose clock is a quarter of the link rate\n", tmds_mhz(s));
    } else if (s->flags & ST_LOCKED) {
        unsigned iw = s->in_w, ih = s->in_h;
        if (s->proto >= 11 && !iw) { iw = s->raw_w; ih = s->raw_h; } /* unsupported size */
        printf("HDMI input : %ux%u @ %.3f Hz, %s, ", iw, ih, in_fps(s), cs_desc(s));
        if (s->bpc > 8) printf("%u-bit deep colour, ", s->bpc);
        printf("TMDS %.2f MHz\n", tmds_mhz(s));
        if (s->proto >= 17) {
            printf("HDMI link  : ");
            if (!(s->link_err[0] | s->link_err[1] | s->link_err[2])) printf("no errors since the last DMI reset\n");
            else if (s->link_err[0] == 0xFFFF && s->link_err[1] == 0xFFFF && s->link_err[2] == 0xFFFF)
                printf("error counts unavailable\n");
            else {
                int has_errors = 0;
                printf("errors since the last DMI reset (");
                for (int i = 0; i < 3; i++) {
                    uint16_t count = s->link_err[i];
                    printf("%sch%d ", i ? ", " : "", i);
                    if (count == 0xFFFF) printf("no count");
                    else {
                        printf("%u%s", count, count == 0x7FFF ? "+" : "");
                        if (count) has_errors = 1;
                    }
                }
                printf(")%s\n", has_errors ? " (cable or source at its limit?)" : "");
            }
        }
        printf("HDMI audio : %u Hz%s%s\n", s->audio_rate,
               s->audio_rate > 48000 && s->proto < 18 ? " (unsupported: this firmware only takes <= 48 kHz)"
               : s->audio_rate > 96000 ? " (unsupported)"
               : s->audio_rate != 48000 ? " (ASRC -> 48000 Hz)" : "",
               (s->aud_health & AUD_WEDGED) ? ", RX audio FIFO stuck" : "");
    } else {
        printf("HDMI input : NO SIGNAL (+5V %s, TMDS clock %s)\n",
               (s->flags & ST_5V) ? "present" : "absent",
               (s->flags & ST_CLOCK) ? "stable" : "not stable");
    }
    printf("UVC output : %s %ux%u @ %.2f fps, %s%s\n",
           fmt_name(s), ow, oh,
           s->interval_100ns ? 1e7 / s->interval_100ns : 0.0,
           (s->flags & ST_STREAMING) ? ((s->flags & ST_SCREEN) ? ((s->fit_flags & FIT_OOR) ? "streaming OUT OF RANGE screen"
                                                                         : "streaming NO SIGNAL screen")
                                                  : "streaming live") : "idle",
           s->layout == 2 ? ", native" : s->layout ? ", pillarbox" : ", stretch");
    if (s->proto >= 22 && (s->flags & ST_LOCKED) && s->disp_w)
        printf("Picture    : %ux%u %s, %s\n", s->disp_w, s->disp_h,
               (s->layout_flags & 1) ? "at (0, 0)" : "centred",
               (s->layout_flags & 2) ? "1:1 (pixel-exact)" : "scaled");
    if (s->proto >= 11 && (s->flags & ST_LOCKED) && !(s->fit_flags & FIT_NO_FRAMES)) {
        char load[48] = "";
        if (s->sdram_load) snprintf(load, sizeof load, ", SDRAM load %u Mpx/s", s->sdram_load);
        switch (s->in_state) {
        case 1: printf("Input fit  : full width (%u px stored%s)\n", s->mem_w, load); break;
        case 2: printf("Input fit  : fitted, stored %u px wide (softer) to fit SDRAM bandwidth%s unfitted\n",
                       s->mem_w, load); break;
        case 3: printf("Input fit  : OUT OF RANGE, unsupported input size %ux%u (htot %u)\n",
                       s->raw_w, s->raw_h, s->in_htot); break;
        case 4: printf("Input fit  : OUT OF RANGE, too fast for this output mode%s%s\n", load,
                       (s->fit_flags & FIT_ON) ? "" : " (fit off)"); break;
        default: break;
        }
        printf("Fit policy : %s\n", (s->fit_flags & FIT_ON) ? "fit (over-budget inputs stored narrower)"
                                                       : "strict (over-budget inputs show OUT OF RANGE)");
    }
    bw_t b = bandwidth(s);
    if (b.valid) {
        printf("Bandwidth  : %.1f MB/s video (%.1f%% of %s), output %.3f fps\n", b.mbps,
               100.0 * b.mbps / b.link_mbps, (s->flags & ST_SUPERSPEED) ? "SuperSpeed" : "High-Speed bulk max",
               b.out_fps);
        if (s->fmt_idx == 2)
            printf("MJPEG      : %.1f KB/frame avg, %.1f KB last, %.1f KB peak (%.1f MB/s peak, %.1f:1 vs YUY2)\n",
                   s->jpeg_avg / 1000.0, s->jpeg_last / 1000.0, s->jpeg_peak / 1000.0, b.peak_mbps,
                   s->jpeg_avg ? (double)ow * oh * 2 / s->jpeg_avg : 0.0);
    } else if (s->proto >= 2 && (s->flags & ST_STREAMING)) {
        printf("Bandwidth  : NO SIGNAL screen (CPU-paced, negligible)\n");
    } else if (s->proto < 2) {
        printf("Bandwidth  : needs firmware with status protocol >= 2\n");
    } else if (s->hw_live && s->fmt_idx == 2 && !s->pclk_div) {
        printf("Bandwidth  : not measured for MJPEG on this board\n");
    }
    printf("FRC mode   : %s\n", latency_name(s));
    if (s->proto >= 16 && !is_s_pid(dev_pid)) {           /* that one has no choice of clocks */
        printf("SDRAM      : %s MHz, %s\n", sdram_mhz[s->sdram_clock & 7u],
               (s->sdram_clock & SDRAM_PASSED) ? "282 MHz test at boot passed"
               : (s->sdram_clock & SDRAM_TESTED) ? "282 MHz test at boot failed (stays at 210)"
                                          : "not tested for 282 MHz (fast-sdram off at boot)");
    }
    if (s->proto >= 20 && !is_s_pid(dev_pid))
        printf("USB bus    : %s MHz\n", usb_mhz[s->usb_fast & 3u]);
    if (s->proto >= 6)
        printf("EDID       : %s%s%s\n", edid_src_name(s->edid_flags & 3),
               (s->edid_flags & EDID_SAVED) ? ", custom saved for boot" : "",
               (s->edid_flags & EDID_PULSE) ? ", HPD low (source re-reading)" : "");
    if (s->proto >= 10)
        printf("HPD        : %s, %s\n", (s->edid_flags & EDID_HPD_HIGH) ? "high" : "low (source sees no display)",
               (s->edid_flags & EDID_ON_STREAM) ? "on-stream policy (high only while a UVC/UAC stream is open)"
                                      : "always-high policy");
    printf("UAC audio  : %s%s", (s->flags & ST_AUDIO) ? "streaming (0.19 MB/s)" : (s->audio_alt ? "armed" : "idle"),
           s->audio_mute ? ", muted" : "");
    if (s->proto >= 8) {
        printf(", volume %.0f dB", s->volume / 256.0);
        if (s->aud_recovers) printf(", %u RX FIFO recoveries", s->aud_recovers);
    }
    printf("\n");
    printf("USB link   : %s\n", (s->flags & ST_SUPERSPEED) ? "SuperSpeed (5 Gbps)" : "High-Speed (480 Mbps)");
    printf("Flash UID  : ");
    if (s->uid_valid) {
        for (int i = 0; i < s->uid_len; i++) printf("%02X", s->uid[i]);
        printf("\n");
    } else {
        printf("unavailable\n");
    }
    printf("Firmware   : ");
    print_build(s);
}

static void print_json(const status_t *s) {
    unsigned ow, oh;
    frame_dims(s, &ow, &oh);
    printf("{\"proto\":%u,\"locked\":%s,\"plus5v\":%s,\"tmds_stable\":%s,"
           "\"input\":{\"width\":%u,\"height\":%u,\"fps\":%.4f,\"frame_ticks_24mhz\":%u,"
           "\"colorspace\":\"%s\",\"rgb_range\":\"%s\",\"avi_q\":%d,\"vic\":%u,\"bpc\":%u,\"tmds_mhz\":%.3f,\"link_errors\":[%d,%d,%d]},"
           "\"audio\":{\"hdmi_rate\":%u,\"uac_streaming\":%s,\"uac_alt\":%u,\"muted\":%s,"
           "\"volume_db\":%.2f,\"gain\":%u,\"rate_unsupported\":%s,\"fifo_stuck\":%s,\"fifo_recoveries\":%u,"
           "\"fifo_sts\":%u},"
           "\"output\":{\"format\":\"%s\",\"width\":%u,\"height\":%u,\"fps\":%.3f,"
           "\"streaming\":%s,\"nosignal_screen\":%s,\"pillarbox\":%s,\"layout\":\"%s\"},"
           "\"usb_superspeed\":%s,",
           s->proto, (s->flags & ST_LOCKED) ? "true" : "false", (s->flags & ST_5V) ? "true" : "false",
           (s->flags & ST_CLOCK) ? "true" : "false", s->in_w, s->in_h, in_fps(s), s->frame_ticks,
           cs_name(s->colorspace), s->proto < 7 ? "unknown" : s->rgb_full ? "full" : "limited",
           s->proto < 7 || s->avi_q == 0xFF ? -1 : (int)s->avi_q, s->avi_vic, s->proto < 7 ? 8u : s->bpc, tmds_mhz(s),
           s->proto < 17 || s->link_err[0] == 0xFFFF ? -1 : (int)s->link_err[0],
           s->proto < 17 || s->link_err[1] == 0xFFFF ? -1 : (int)s->link_err[1],
           s->proto < 17 || s->link_err[2] == 0xFFFF ? -1 : (int)s->link_err[2], s->audio_rate,
           (s->flags & ST_AUDIO) ? "true" : "false", s->audio_alt, s->audio_mute ? "true" : "false",
           s->volume / 256.0, s->aud_gain, (s->aud_health & AUD_BAD_RATE) ? "true" : "false",
           (s->aud_health & AUD_WEDGED) ? "true" : "false", s->aud_recovers, s->aud_fifo_sts,
           fmt_name(s), ow, oh,
           s->interval_100ns ? 1e7 / s->interval_100ns : 0.0,
           (s->flags & ST_STREAMING) ? "true" : "false", (s->flags & ST_SCREEN) ? "true" : "false",
           (s->flags & ST_ASPECT) ? "true" : "false", layout_name(s->layout), (s->flags & ST_SUPERSPEED) ? "true" : "false");
    if (s->proto >= 22 && s->disp_w)
        printf("\"picture\":{\"width\":%u,\"height\":%u,\"top_left\":%s,\"one_to_one\":%s},",
               s->disp_w, s->disp_h, (s->layout_flags & 1) ? "true" : "false", (s->layout_flags & 2) ? "true" : "false");
    bw_t b = bandwidth(s);
    if (b.valid)
        printf("\"bandwidth\":{\"video_mb_s\":%.3f,\"video_peak_mb_s\":%.3f,\"link_mb_s\":%.3f,"
               "\"output_fps\":%.4f,\"frame_bytes_avg\":%.0f,\"frame_bytes_peak\":%.0f,"
               "\"jpeg_frame_bytes_last\":%u},",
               b.mbps, b.peak_mbps, b.link_mbps, b.out_fps, b.frame, b.peak, s->jpeg_last);
    else
        printf("\"bandwidth\":null,");
    if (s->proto >= 4)
        printf("\"latency\":\"%s\",\"low_latency\":%s,\"build\":{\"git\":\"%08x\",\"count\":%u,\"dirty\":%s,\"valid\":%s},",
               s->extreme ? "extreme" : s->low_latency ? "low" : "tearfree",
               s->low_latency ? "true" : "false", s->git_hash, s->git_count,
               (s->build_flags & BUILD_DIRTY) ? "true" : "false", (s->build_flags & BUILD_GIT) ? "true" : "false");
    if (s->proto >= 16)
        printf("\"sdram_mhz\":%s,\"sdram_282_tested\":%s,\"sdram_282_ok\":%s,",
               sdram_mhz[s->sdram_clock & 7u][0] == '?' ? "null" : sdram_mhz[s->sdram_clock & 7u],
               (s->sdram_clock & SDRAM_TESTED) ? "true" : "false",
               (s->sdram_clock & SDRAM_PASSED) ? "true" : "false");
    if (s->proto >= 20 && !is_s_pid(dev_pid))
        printf("\"usb_bus_mhz\":%s,", s->usb_fast < 3u ? usb_mhz[s->usb_fast] : "null");
    if (s->proto >= 6)
        printf("\"edid\":{\"live\":\"%s\",\"saved\":%s,\"hpd_pulse\":%s},",
               (const char *[]){ "builtin", "uploaded", "saved", "monitor" }[s->edid_flags & 3],
               (s->edid_flags & EDID_SAVED) ? "true" : "false", (s->edid_flags & EDID_PULSE) ? "true" : "false");
    if (s->proto >= 10)
        printf("\"hpd\":{\"policy\":\"%s\",\"high\":%s},",
               (s->edid_flags & EDID_ON_STREAM) ? "on-stream" : "always", (s->edid_flags & EDID_HPD_HIGH) ? "true" : "false");
    if (s->proto >= 11)
        printf("\"fit\":{\"state\":\"%s\",\"policy\":\"%s\",\"oor_screen\":%s,\"no_frames\":%s,\"stored_width\":%u,"
               "\"sdram_load_mpx_s\":%u,\"raw_width\":%u,\"raw_height\":%u,\"input_htot\":%u},",
               in_state_name(s->in_state), (s->fit_flags & FIT_ON) ? "fit" : "strict",
               (s->fit_flags & FIT_OOR) ? "true" : "false", (s->fit_flags & FIT_NO_FRAMES) ? "true" : "false",
               s->mem_w, s->sdram_load, s->raw_w, s->raw_h,
               s->in_htot);
    printf("\"uid\":");
    if (s->uid_valid) {
        printf("\"");
        for (int i = 0; i < s->uid_len; i++) printf("%02X", s->uid[i]);
        printf("\"}\n");
    } else {
        printf("null}\n");
    }
}

/* ---- EDID (HID op 0xA3, protocol >= 6) ---- */

#define EDID_APPLY_DEFAULT 0x01
#define EDID_APPLY_SAVE 0x02

static const char *edid_src_name(uint8_t src) {
    static const char *n[] = { "built-in", "uploaded (until replug)", "saved custom (from flash)", "from the monitor on HDMI OUT" };
    return src < 4 ? n[src] : "?";
}

typedef struct {
    uint32_t pclk_khz;
    uint16_t ha, hbl, hfp, hsw, va, vbl, vfp, vsw;
    uint8_t hpos, vpos;
} timing_t;

/* CEA-861 / VESA timings */
static const timing_t T_1440P30 = { 120750, 2560, 160, 48, 32, 1440, 41, 3, 5, 1, 0 }; /* CVT-RB, built-in DTD #5 */
static const timing_t T_1080P60 = { 148500, 1920, 280, 88, 44, 1080, 45, 4, 5, 1, 1 };
static const timing_t T_720P60  = {  74250, 1280, 370, 110, 40, 720, 30, 5, 5, 1, 1 };
static const timing_t T_1080P120 = { 297000, 1920, 280, 88, 44, 1080, 45, 4, 5, 1, 1 };
static const timing_t T_720P120 = { 148500, 1280, 370, 110, 40, 720, 30, 5, 5, 1, 1 };
static const timing_t T_1024X768 = { 65000, 1024, 320, 24, 136, 768, 38, 3, 6, 0, 0 };
static const timing_t T_800X600  = { 40000,  800, 256, 40, 128, 600, 28, 1, 4, 1, 1 };

typedef struct {
    const char *name, *desc, *monitor_name;
    uint8_t serial;
    uint16_t w_mm, h_mm;
    uint8_t est0, est1;            /* established timings bytes 0x23/0x24 */
    uint8_t std[16];               /* standard timings, 01 01 = unused */
    const timing_t *dtd[2];        /* base block detailed timings (dtd[0] preferred) */
    uint8_t vmin, vmax, hmin_khz, hmax_khz, maxclk_10mhz; /* range limits */
    uint8_t vics[8], nvics;        /* CEA Video Data Block, first marked native if native_vic */
    uint8_t native_vic;
    uint8_t max_tmds_5mhz;         /* HDMI VSDB max TMDS clock */
    uint8_t hdr;                   /* add BT.2020 Colorimetry + HDR Static Metadata (PQ, HLG) */
} preset_t;

#define STD_UNUSED 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01

static const preset_t presets[] = {
    { "1080p", "1080p60 preferred, nothing above 1080p (no 1440p / 4K30), 720p and 4:3 modes kept",
      "OMS 1080p", 2, 600, 340, 0x21, 0x08,
      { 0x81, 0xC0, 0x81, 0x80, 0x95, 0x00, 0x81, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01 },
      { &T_1080P60, &T_720P60 }, 24, 75, 15, 90, 15,
      { 16, 31, 34, 32, 4, 19, 2, 1 }, 8, 1, 33, 0 },
    { "1080p60", "1080p60 only (plus the mandatory 640x480): sources can't pick anything else",
      "OMS 1080p60", 3, 600, 340, 0x20, 0x00, { STD_UNUSED },
      { &T_1080P60, NULL }, 48, 62, 30, 70, 15,
      { 16, 1 }, 2, 1, 33, 0 },
    { "1440p30", "2560x1440 at 30 Hz with only the mandatory 640x480 fallback",
      "OMS 1440p30", 7, 600, 340, 0x20, 0x00, { STD_UNUSED },
      { &T_1440P30, NULL }, 24, 60, 30, 45, 13,
      { 1 }, 1, 0, 33, 0 },
    { "1080p120", "1080p120 and 1080p60, 1080p60 preferred (consoles with a 120 Hz option); captured at up to "
                  "60 fps, softer at 120 Hz",
      "OMS 1080p120", 8, 600, 340, 0x21, 0x08, { STD_UNUSED },
      { &T_1080P60, &T_1080P120 }, 24, 121, 30, 136, 30,
      { 16, 63, 4, 1 }, 4, 1, 60, 0 },
    { "720p120", "720p120 preferred (high-frame-rate capture), 720p60 fallback, nothing larger",
      "OMS 720p120", 4, 600, 340, 0x20, 0x00, { STD_UNUSED },
      { &T_720P120, &T_720P60 }, 48, 121, 30, 95, 15,
      { 47, 4, 1 }, 3, 1, 33, 0 },
    { "4x3", "4:3 only: 1024x768 preferred, 800x600, 640x480 (retro / BIOS sources, pillarbox tests)",
      "OMS 4x3", 5, 400, 300, 0x21, 0x08, { STD_UNUSED },
      { &T_1024X768, &T_800X600 }, 50, 61, 30, 50, 7,
      { 1, 2 }, 2, 0, 15, 0 },
    { "hdr", "1080p60 preferred, 4K30, 720p, + HDR (PQ/HLG) and BT.2020 for HDR sources and splitters; "
             "no deep colour (the capture is 8-bit)",
      "OMS HDR", 6, 600, 340, 0x21, 0x08,
      { 0x81, 0xC0, 0x81, 0x80, 0x95, 0x00, 0x81, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01 },
      { &T_1080P60, &T_720P60 }, 24, 75, 15, 90, 30,
      { 16, 31, 34, 32, 4, 19, 95, 1 }, 8, 1, 60, 1 },
};
#define NUM_PRESETS (sizeof(presets) / sizeof(presets[0]))

static void put_dtd(uint8_t *p, const timing_t *t, uint16_t hmm, uint16_t vmm) {
    uint16_t pc = (uint16_t)(t->pclk_khz / 10);
    p[0] = (uint8_t)pc; p[1] = (uint8_t)(pc >> 8);
    p[2] = (uint8_t)t->ha; p[3] = (uint8_t)t->hbl; p[4] = (uint8_t)(((t->ha >> 8) << 4) | (t->hbl >> 8));
    p[5] = (uint8_t)t->va; p[6] = (uint8_t)t->vbl; p[7] = (uint8_t)(((t->va >> 8) << 4) | (t->vbl >> 8));
    p[8] = (uint8_t)t->hfp; p[9] = (uint8_t)t->hsw;
    p[10] = (uint8_t)(((t->vfp & 0x0F) << 4) | (t->vsw & 0x0F));
    p[11] = (uint8_t)((((t->hfp >> 8) & 3) << 6) | (((t->hsw >> 8) & 3) << 4) |
                      (((t->vfp >> 4) & 3) << 2) | ((t->vsw >> 4) & 3));
    p[12] = (uint8_t)hmm; p[13] = (uint8_t)vmm; p[14] = (uint8_t)(((hmm >> 8) << 4) | (vmm >> 8));
    p[15] = 0; p[16] = 0;
    p[17] = (uint8_t)(0x18 | (t->vpos ? 0x04 : 0) | (t->hpos ? 0x02 : 0)); /* digital separate sync */
}

static void put_text_desc(uint8_t *p, uint8_t tag, const char *s) {
    size_t i, n = strlen(s);
    memset(p, 0, 5);
    p[3] = tag;
    for (i = 0; i < 13; i++) p[5 + i] = i < n ? (uint8_t)s[i] : (i == n ? 0x0A : 0x20);
}

static void edid_fix_checksums(uint8_t e[256]) {
    for (int b = 0; b < 2; b++) {
        uint8_t s = 0;
        for (int i = 0; i < 127; i++) s = (uint8_t)(s + e[b * 128 + i]);
        e[b * 128 + 127] = (uint8_t)(0 - s);
    }
}

/* EDID 1.3 base block + CEA-861 rev 3 extension with audio and an HDMI VSDB, in the same
 * style as the firmware's built-in table */
static void build_preset(const preset_t *pr, uint8_t e[256]) {
    static const uint8_t head[] = {
        0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00,
        0x3D, 0xB3, 0x30, 0x21,                 /* PNP ID "OMS" (unregistered), product 0x2130 */
        0x00, 0x00, 0x00, 0x00,                 /* serial (set below) */
        0x01, 0x24, 0x01, 0x03,                 /* week 1 2026, EDID 1.3 */
        0x80, 0x00, 0x00, 0x78, 0x0E,           /* digital, size (set below), gamma 2.2, RGB, sRGB, preferred = DTD 1 */
        0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54 /* sRGB */
    };
    uint8_t *x = e + 128, *p;
    memset(e, 0, 256);
    memcpy(e, head, sizeof(head));
    e[12] = pr->serial;            /* distinct serial: OSes that cache EDIDs see a new monitor */
    e[21] = (uint8_t)((pr->w_mm + 5) / 10);
    e[22] = (uint8_t)((pr->h_mm + 5) / 10);
    e[35] = pr->est0; e[36] = pr->est1; e[37] = 0;
    memcpy(e + 38, pr->std, 16);
    put_dtd(e + 54, pr->dtd[0], pr->w_mm, pr->h_mm);
    if (pr->dtd[1]) put_dtd(e + 72, pr->dtd[1], pr->w_mm, pr->h_mm);
    else { memset(e + 72, 0, 18); e[75] = 0x10; }           /* dummy descriptor */
    put_text_desc(e + 90, 0xFC, pr->monitor_name);
    put_text_desc(e + 108, 0xFD, "");
    e[113] = pr->vmin; e[114] = pr->vmax; e[115] = pr->hmin_khz; e[116] = pr->hmax_khz;
    e[117] = pr->maxclk_10mhz; e[118] = 0x00; e[119] = 0x0A;  /* default GTF, no secondary curve */
    for (int i = 120; i < 126; i++) e[i] = 0x20;
    e[126] = 1;

    x[0] = 0x02; x[1] = 0x03;
    x[3] = 0xF0 | 0x01;            /* underscan, basic audio, YCbCr 4:4:4 + 4:2:2, 1 native DTD */
    p = x + 4;
    *p++ = (uint8_t)(0x40 | pr->nvics);                       /* Video Data Block */
    for (int i = 0; i < pr->nvics; i++)
        *p++ = (uint8_t)(pr->vics[i] | (i == 0 && pr->native_vic ? 0x80 : 0));
    *p++ = 0x23; *p++ = 0x09; *p++ = 0x07; *p++ = 0x01;       /* Audio: 2ch LPCM 32/44.1/48 kHz 16-bit */
    *p++ = 0x83; *p++ = 0x01; *p++ = 0x00; *p++ = 0x00;       /* Speakers: FL/FR */
    *p++ = 0xE2; *p++ = 0x00; *p++ = 0x4A;                    /* VCDB: QS = 1 (RGB range via AVI Q), IT + CE underscanned */
    if (pr->hdr) {
        /* No deep colour bits in the VSDB: the firmware decodes 10/12-bit input, but the capture
         * is 8-bit, so DC would only raise the TMDS clock (and 4K30 can't fit it in 300 MHz).
         * HDR then comes as 8-bit RGB/4:4:4 or 12-bit 4:2:2, which needs no DC. */
        *p++ = 0xE3; *p++ = 0x05; *p++ = 0xC0; *p++ = 0x00;   /* Colorimetry: BT2020 RGB + YCC */
        *p++ = 0xE3; *p++ = 0x06; *p++ = 0x0D; *p++ = 0x01;   /* HDR static metadata: SDR, PQ, HLG; type 1 */
    }
    *p++ = 0x67; *p++ = 0x03; *p++ = 0x0C; *p++ = 0x00;       /* HDMI VSDB, OUI 00-0C-03 */
    *p++ = 0x10; *p++ = 0x00;                                 /* physical address 1.0.0.0 */
    *p++ = 0x00; *p++ = pr->max_tmds_5mhz;
    x[2] = (uint8_t)(p - x);       /* DTD offset: no extension DTDs */
    edid_fix_checksums(e);
}

static const preset_t *find_preset(const char *name) {
    for (size_t i = 0; i < NUM_PRESETS; i++)
        if (strcmp(presets[i].name, name) == 0) return &presets[i];
    return NULL;
}

static int edid_info(uint8_t out[8]) {
    uint8_t cmd[8] = { OP_EDID, 0x00 };
    int r = hid_xfer(cmd, out, CTRL_TIMEOUT_MS);
    if (r < 0) return r;
    return (out[0] == OP_EDID && out[1] == 0x00) ? 0 : 1;
}

/* sub 0x02 = live DDC RAM, 0x04 = staging buffer */
static int edid_read(uint8_t sub, uint8_t e[256]) {
    for (int off = 0; off < 256; off += 5) {
        uint8_t cmd[8] = { OP_EDID, sub, (uint8_t)off }, resp[8];
        int r = hid_xfer(cmd, resp, CTRL_TIMEOUT_MS);
        if (r < 0) return r;
        if (resp[0] != OP_EDID || resp[1] != sub || resp[2] != off) return 1;
        memcpy(e + off, resp + 3, (size_t)(256 - off < 5 ? 256 - off : 5));
    }
    return 0;
}

static int edid_upload(const uint8_t e[256]) {
    uint8_t chk[256];
    int r;
    for (int off = 0; off < 256; off += 5) {
        uint8_t cmd[8] = { OP_EDID, 0x01, (uint8_t)off }, resp[8];
        memcpy(cmd + 3, e + off, (size_t)(256 - off < 5 ? 256 - off : 5));
        if ((r = hid_xfer(cmd, resp, CTRL_TIMEOUT_MS)) < 0) return r;
        if (resp[0] != OP_EDID || resp[1] != 0x01) return 1;
    }
    if ((r = edid_read(0x04, chk)) != 0) return r;
    if (memcmp(chk, e, 256) != 0) {
        fprintf(stderr, "EDID upload verify failed (staging buffer differs)\n");
        return 3;
    }
    return 0;
}

static int edid_apply_op(uint8_t flags) {
    static const char *err[] = { "ok", "no flash store (flash smaller than 128 KB?)",
                                 "flash write/verify failed", "?", "not a valid EDID (bad header or > 1 extension)" };
    uint8_t cmd[8] = { OP_EDID, 0x03, flags }, resp[8];
    int r = hid_xfer(cmd, resp, (flags & EDID_APPLY_SAVE) ? SAVE_TIMEOUT_MS : CTRL_TIMEOUT_MS);
    if (r < 0) return r;
    if (resp[0] != OP_EDID || resp[1] != 0x03) return 1;
    if (resp[2] != 0) {
        fprintf(stderr, "EDID apply failed: %s\n", resp[2] < 5 ? err[resp[2]] : "unknown error");
        return 3;
    }
    return 0;
}

/* Preferred mode from the first detailed timing descriptor */
static void print_edid_summary(const uint8_t e[256]) {
    const uint8_t *d = e + 54;
    char name[14] = "";
    for (int k = 0; k < 4; k++) {
        const uint8_t *q = e + 54 + 18 * k;
        if (q[0] == 0 && q[1] == 0 && q[3] == 0xFC) {
            int i;
            for (i = 0; i < 13 && q[5 + i] != 0x0A; i++) name[i] = (char)q[5 + i];
            name[i] = 0;
        }
    }
    unsigned pc = (unsigned)(d[0] | (d[1] << 8)) * 10;
    unsigned ha = d[2] | ((d[4] & 0xF0) << 4), hb = d[3] | ((d[4] & 0x0F) << 8);
    unsigned va = d[5] | ((d[7] & 0xF0) << 4), vb = d[6] | ((d[7] & 0x0F) << 8);
    printf("Name       : %s\n", name[0] ? name : "(none)");
    if (pc && ha && va)
        printf("Preferred  : %ux%u @ %.2f Hz (%.2f MHz)\n", ha, va,
               pc * 1000.0 / ((ha + hb) * (double)(va + vb)), pc / 1000.0);
    printf("Extensions : %u\n", e[126]);
}

static int write_file(const char *path, const uint8_t *buf, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f || fwrite(buf, 1, n, f) != n) {
        fprintf(stderr, "Cannot write %s\n", path);
        if (f) fclose(f);
        return 3;
    }
    if (fclose(f) != 0) {       /* the last bytes are only written here: a full disk */
        fprintf(stderr, "Cannot write %s\n", path);
        return 3;
    }
    return 0;
}

/* A preset name, or a 128/256-byte binary EDID file */
static int load_edid_arg(const char *arg, uint8_t e[256], const char **what) {
    const preset_t *pr = find_preset(arg);
    if (pr) {
        build_preset(pr, e);
        *what = pr->name;
        return 0;
    }
    FILE *f = fopen(arg, "rb");
    if (!f) {
        fprintf(stderr, "'%s' is neither a preset (see 'edid presets') nor a readable file\n", arg);
        return 3;
    }
    memset(e, 0, 256);
    size_t n = fread(e, 1, 256, f);
    int extra = fgetc(f) != EOF;
    fclose(f);
    static const uint8_t hdr[8] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    if ((n != 128 && n != 256) || extra || memcmp(e, hdr, 8) != 0) {
        fprintf(stderr, "%s: expected a 128- or 256-byte binary EDID\n", arg);
        return 3;
    }
    if (e[126] > 1 || (n == 128 && e[126] != 0)) {
        fprintf(stderr, "%s: has %u extension blocks; the MS2130 EDID RAM holds 256 bytes (1 extension)\n",
                arg, e[126]);
        return 3;
    }
    edid_fix_checksums(e);
    *what = arg;
    return 0;
}

static int edid_cmd(int argc, char **argv, int argi) {
    const char *sub = argi < argc ? argv[argi] : "info";
    uint8_t e[256], info[8];
    int r, save = 0;
    int n = argc - argi - 1; /* arguments after the subcommand */

    /* Every subcommand takes exactly what the usage text says; checked before anything is sent */
    if (strcmp(sub, "info") == 0) {
        if (n > 0) return 2;
    } else if (strcmp(sub, "get") == 0) {
        if (n > 1 || (n == 1 && argv[argi + 1][0] == '-')) return 2;
    } else if (strcmp(sub, "set") == 0 || strcmp(sub, "default") == 0) {
        if (strcmp(sub, "set") == 0) {
            if (n < 1 || argv[argi + 1][0] == '-') return 2;
            n--;
        }
        if (n > 1 || (n == 1 && strcmp(argv[argc - 1], "--save") != 0)) return 2;
        save = n;
    } else {
        return 2;
    }

    if ((r = edid_info(info)) != 0) {
        if (r == 1) fprintf(stderr, "Firmware has no live EDID op (needs status protocol >= 6)\n");
        return r == 1 ? 3 : r;
    }
    if (strcmp(sub, "info") == 0) {
        printf("Live EDID  : %s\n", edid_src_name(info[2]));
        printf("Saved EDID : %s\n", info[3] == 0xFF ? "no flash store" : info[3] ? "custom (used at boot)" : "none (built-in at boot)");
        if (info[4]) printf("HPD        : low (source re-reading EDID)\n");
        if ((r = edid_read(0x02, e)) != 0) return r;
        print_edid_summary(e);
        return 0;
    }
    if (strcmp(sub, "get") == 0) {
        if ((r = edid_read(0x02, e)) != 0) return r;
        size_t n = e[126] ? 256 : 128;
        if (argi + 1 < argc) {
            if ((r = write_file(argv[argi + 1], e, n)) != 0) return r;
            printf("Wrote %lu bytes to %s (check with: edid-decode %s)\n", (unsigned long)n, argv[argi + 1], argv[argi + 1]);
        } else {
            for (size_t i = 0; i < n; i++) printf("%02x%s", e[i], (i % 16 == 15) ? "\n" : " ");
        }
        return 0;
    }
    if (strcmp(sub, "set") == 0 || strcmp(sub, "default") == 0) {
        const char *what = "built-in";
        uint8_t flags = save ? EDID_APPLY_SAVE : 0;
        if (strcmp(sub, "set") == 0) {
            if ((r = load_edid_arg(argv[argi + 1], e, &what)) != 0) return r;
            if ((r = edid_upload(e)) != 0) return r;
        } else {
            flags |= EDID_APPLY_DEFAULT;
        }
        if ((r = edid_apply_op(flags)) != 0) return r;
        if (strcmp(sub, "set") == 0) {
            uint8_t live[256];
            if ((r = edid_read(0x02, live)) != 0) return r;
            if (memcmp(live, e, e[126] ? 256 : 128) != 0) {
                fprintf(stderr, "Live EDID RAM read-back differs from the uploaded EDID\n");
                return 3;
            }
        }
        printf("Applied %s EDID; HPD pulsed, the source should re-read it now.\n", what);
        if (save)
            printf(flags & EDID_APPLY_DEFAULT ? "Saved custom EDID cleared; boots with the built-in one.\n"
                                              : "Saved to SPI flash; used at every boot (clear: edid default --save).\n");
        return 0;
    }
    return 2;
}

/* Commands that need no device */
static int edid_offline_cmd(int argc, char **argv, int argi) {
    if (argi < argc && strcmp(argv[argi], "presets") == 0) {
        printf("default    firmware built-in: 640x480 .. 1080p60, 720p120, 1440p60, 4K30\n");
        for (size_t i = 0; i < NUM_PRESETS; i++) printf("%-10s %s\n", presets[i].name, presets[i].desc);
        return 0;
    }
    if (argi < argc && strcmp(argv[argi], "export") == 0) {
        if (argi + 3 != argc || argv[argi + 2][0] == '-') return 2;
        const preset_t *pr = find_preset(argv[argi + 1]);
        uint8_t e[256];
        if (!pr) {
            fprintf(stderr, "Unknown preset '%s' (see 'edid presets'; 'default' is in the firmware: use 'edid get')\n",
                    argv[argi + 1]);
            return 3;
        }
        build_preset(pr, e);
        return write_file(argv[argi + 2], e, 256);
    }
    return -100; /* not an offline command */
}

/* A hexadecimal number and nothing else */
static int hex_arg(const char *arg, unsigned long *v) {
    char *end;
    if (arg[0] == '-' || arg[0] == '+') return 0;
    *v = strtoul(arg, &end, 16);
    return end != arg && *end == '\0';
}

static void usage(const char *p) {
    fprintf(stderr,
        "Usage: %s [-s SERIAL | -i INDEX] [command]\n"
        "  status        Print live HDMI input / UVC output / audio telemetry (default)\n"
        "  json          Same as status, as one JSON object\n"
        "  watch [ms]    Re-print status every ms milliseconds (default 1000, min 100)\n"
        "                -s and -i go before the command\n"
        "  list          List connected sticks with their serial numbers\n"
        "                With several sticks, only status, json, watch, flash and version work\n"
        "                without -s or -i (on the first stick)\n"
        "  flash         Read the SPI flash JEDEC ID and Unique ID live (debug op 0xDA)\n"
        "  version       Print the firmware git build ID\n"
        "  backup FILE   Save two matching reads of the complete SPI flash to a new file\n"
        "  flashread ADDR LEN\n"
        "                Hex-dump SPI flash (both hex, LEN up to 100000) via the 0xF7 op; repeated\n"
        "                lines print '*'\n"
        "  latency [low|tearfree|extreme] [--save]\n"
        "                Show or set the FRC buffer mode: tearfree (built-in default) = two\n"
        "                buffers, whole frames; low = right behind the input, ~1 frame less\n"
        "                latency, can tear (rarely at the input's rate).\n"
        "                At 2560x1440: low = newest input frame and the first copy of 30 fps\n"
        "                games (YUY2), tearfree = one input frame older. extreme = low with every\n"
        "                other latency option on (first-copy, fast-sdram, fast-usb), whatever their own\n"
        "                settings say. It overclocks the stick, see there. Use --save and restart the\n"
        "                stick once: fast-sdram needs its test at boot\n"
        "  pillarbox [on|off|native] [--save]\n"
        "                Show or set aspect-preserving pillarbox/letterbox (built-in default: on);\n"
        "                native puts the input 1:1 in the top-left corner (MS2130/MS2131)\n"
        "                --save also stores the (new or current) value in SPI flash as the boot default\n"
        "  usb2 [on|off]  Show or save forcing USB 2.0 High-Speed at boot (testing; needs a replug)\n"
        "  fit [on|off] [--save]\n"
        "                Inputs too fast for the SDRAM at the chosen output mode (e.g. 1080p75 into\n"
        "                1080p60): on = store them narrower and show them, a bit softer (built-in\n"
        "                default); off = show the OUT OF RANGE screen instead\n"
        "  first-copy [on|off] [--save]\n"
        "                With latency low, 30 fps YUY2 from a 60 Hz source: search for the first copy of\n"
        "                a 30 fps game (built-in default: on). off avoids the search frames, whose bottom lines can\n"
        "                be one input frame newer with 60 fps content. extreme forces the search on\n"
        "  fast-sdram [on|off] [--save]\n"
        "                At 2560x1440 with latency low: run the SDRAM at 282 MHz instead of 210, for\n"
        "                ~6 ms less latency. An overclock (stock: 180), so off by default. To turn it\n"
        "                on, save it and replug: the stick then tests its chip at every boot, and only\n"
        "                uses 282 MHz if that passes (see 'status'). extreme overrides off\n"
        "  fast-usb [on|off] [--save]\n"
        "                At 2560x1440 YUY2 with latency low on USB 3.0: run the bus of the USB core at\n"
        "                320 MHz instead of 250 while the stream runs, for ~3 ms less latency together\n"
        "                with fast-sdram on. An overclock, so off by default; works from the next stream\n"
        "                start. extreme overrides off. If USB fails, close the capture app, replug and\n"
        "                run latency low --save, fast-usb off --save and fast-sdram off --save\n"
        "                before reopening the stream\n"
        "  hdr [on|off] [--save]\n"
        "                MS2131, MS2131S: on = the source sees the HDR support of the monitor on HDMI OUT and\n"
        "                can send HDR, which the monitor then gets with its metadata; the capture\n"
        "                shows HDR video washed out. off = HDR removed, as stock (built-in default)\n"
        "  jack-level [DB|mute] [--save]\n"
        "                MS2131 and MS2131S cards with jacks: show or set the level of the 3.5 mm output,\n"
        "                -73 to +6 dB (built-in default: +6, as stock). Only the jack: the USB audio\n"
        "                and HDMI OUT stay as they are\n"
        "  line-in [on|off] [--save]\n"
        "                MS2131S cards with jacks: on = mix the line-in jack into the USB audio\n"
        "                (built-in default: off). A microphone is mixed in by itself while it is plugged in\n"
        "  pattern [off|bars|grid|hgrey|...]\n"
        "                Test pattern in the USB capture only (HDMI OUT keeps the live picture). Not\n"
        "                saved; a capture blank goes over it\n"
        "  blank [off|on|black|white|red|green|blue] [--out|--capture] [--mute]\n"
        "                A solid colour in place of the picture, on HDMI OUT and in the USB capture\n"
        "                (--out / --capture: only that one, the other stays live). --mute: their audio\n"
        "                too. Not saved: off again after a replug\n"
        "  hpd [always|on-stream] [--save]\n"
        "                Show or set the HPD policy: always = source always sees a display (built-in\n"
        "                default); on-stream = like stock, HPD only while a UVC/UAC stream is open\n"
        "                (lowest idle power; the source re-modesets at each stream start)\n"
        "  restart [--reload]\n"
        "                Restart the firmware without a replug. It starts the firmware that is in\n"
        "                memory, not a newly flashed one. --reload: load the image from the\n"
        "                flash again first, as a replug does, and wait until the card is back\n"
        "  settings [reset]\n"
        "                Show the saved boot defaults (and saved EDID), or clear them all\n"
        "  edid [info]   Show the live EDID source and preferred mode\n"
        "  edid get [FILE]\n"
        "                Hex-dump the live EDID, or save it as a binary file (for edid-decode)\n"
        "                A FILE of edid get, set or export must not start with '-' (write ./-name)\n"
        "  edid set PRESET|FILE [--save]\n"
        "                Load a preset or a 128/256-byte EDID file live and pulse HPD so the\n"
        "                source re-reads it; --save also makes it the boot EDID\n"
        "  edid default [--save]\n"
        "                Back to the built-in EDID (--save also clears the saved one)\n"
        "  edid presets  List presets          edid export PRESET FILE   Write a preset to a file\n", p);
}

/* Checked before a stick is opened */
static long watch_ms = 1000;
static unsigned long fr_addr, fr_len;

static int status_cmd(int argc, char **argv, int argi) {
    status_t s;
    int r = read_status(&s);
    (void)argc; (void)argv; (void)argi;
    if (r == 0) print_status(&s);
    return r;
}

static int json_cmd(int argc, char **argv, int argi) {
    status_t s;
    int r = read_status(&s);
    (void)argc; (void)argv; (void)argi;
    if (r == 0) print_json(&s);
    return r;
}

static int version_cmd(int argc, char **argv, int argi) {
    status_t s;
    int r = read_status(&s);
    (void)argc; (void)argv; (void)argi;
    if (r == 0) print_build(&s);
    return r;
}

static int flash_cmd(int argc, char **argv, int argi) {
    (void)argc; (void)argv; (void)argi;
    return print_flash();
}

static int flashread_cmd(int argc, char **argv, int argi) {
    (void)argc; (void)argv; (void)argi;
    return print_flashread((uint32_t)fr_addr, (uint32_t)fr_len);
}

static int backup_cmd(int argc, char **argv, int argi) {
    return argi + 1 == argc ? backup_flash(argv[argi]) : 2;
}

static int restart_or_reload_cmd(int argc, char **argv, int argi) {
    if (argi == argc) return restart_cmd();
    return argi + 1 == argc && strcmp(argv[argi], "--reload") == 0 ? reload_cmd() : 2;
}

static int watch_cmd(int argc, char **argv, int argi) {
    status_t s;
    int r;
    (void)argc; (void)argv; (void)argi;
    long ms = watch_ms;
    if (ms < 100) ms = 100; /* never hammer EP0/HID */
#ifdef _WIN32
    /* conhost/cmd need this for the clear-screen escape below (Windows 10 and later) */
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode;
    if (GetConsoleMode(out, &mode)) SetConsoleMode(out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
#endif
    /* Hold IF 4 only while reading, so llmon / ms2130_reg / a second ctl can use it in between */
    hid_release();
    for (;;) {
        if ((r = hid_claim()) < 0) {
            if (!retry_claim(r)) break;
            sleep_ms(ms); /* someone else is mid-transaction; try next tick */
            continue;
        }
        r = read_status(&s);
        hid_release();
#ifdef _WIN32
        if (r == HID_ERR_BUSY) {
            sleep_ms(ms);
            continue;
        }
#endif
        if (r != 0) break;
        printf("\033[H\033[2J");
        print_status(&s);
        fflush(stdout);
        sleep_ms(ms);
    }
    return r;
}

/* The commands besides settings[]. Each gets the arguments after its name. They return 0, 1 = the firmware doesn't
 * know the request, 2 = wrong arguments, 3 = failed and the message is printed, or a transport error < 0 */
#define CMD_NO_ARGS   1     /* else "status -s SERIAL" would ignore the choice and show the first stick */
/* Several sticks and none chosen: the first one, as listed, only for the commands that can
 * change nothing on it. The others must not reach a stick the user did not mean, so they
 * keep index < 0: the only stick of the listing it is opened from, or none. */
#define CMD_ANY_STICK 2
/* The replies are raw bytes, which can't be told apart from another program's reply, so on Windows nobody else may
 * use the interface meanwhile */
#define CMD_EXCLUSIVE 4
typedef struct {
    const char *name;
    int flags;
    int (*run)(int argc, char **argv, int argi);
} command_t;
static const command_t commands[] = {
    { "status", CMD_NO_ARGS | CMD_ANY_STICK, status_cmd },
    { "json", CMD_NO_ARGS | CMD_ANY_STICK, json_cmd },
    { "version", CMD_NO_ARGS | CMD_ANY_STICK, version_cmd },
    { "flash", CMD_NO_ARGS | CMD_ANY_STICK, flash_cmd },
    { "watch", CMD_ANY_STICK, watch_cmd },
    { "list", CMD_NO_ARGS, NULL },          /* opens no stick */
    { "flashread", CMD_EXCLUSIVE, flashread_cmd },
    { "backup", CMD_EXCLUSIVE, backup_cmd },
    { "latency", 0, latency_cmd },
    { "pillarbox", 0, pillarbox_cmd },
    { "settings", 0, settings_cmd },
    { "jack-level", 0, jack_level_cmd },
    { "restart", 0, restart_or_reload_cmd },
    { "pattern", 0, pattern_cmd },
    { "blank", 0, blank_cmd },
    { "usb2", 0, usb2_cmd },
    { "edid", 0, edid_cmd },
};
#define N_COMMANDS (sizeof commands / sizeof *commands)

int main(int argc, char **argv) {
    const char *serial = NULL;
    int index = -1, argi = 1, ret = 0;
    while (argi + 1 < argc && argv[argi][0] == '-') {
        if (strcmp(argv[argi], "-s") == 0) serial = argv[argi + 1];
        else if (strcmp(argv[argi], "-i") == 0) {
            char *end;
            long v = strtol(argv[argi + 1], &end, 10);
            if (end == argv[argi + 1] || *end != '\0' || v < 0 || v != (int)v) { usage(argv[0]); return 1; }
            index = (int)v;
        } else { usage(argv[0]); return 1; }
        argi += 2;
    }
    if (serial && (!*serial || index >= 0)) { usage(argv[0]); return 1; }
    const char *cmd = argi < argc ? argv[argi] : "status";
    const command_t *c = NULL;
    const setting_t *set = NULL;
    for (size_t i = 0; i < N_COMMANDS; i++) if (strcmp(cmd, commands[i].name) == 0) c = &commands[i];
    for (size_t i = 0; i < N_SETTINGS; i++) if (strcmp(cmd, settings[i].name) == 0) set = &settings[i];
    int flags = c ? c->flags : 0;
    if ((!c && !set) || ((flags & CMD_NO_ARGS) && argi + 1 < argc)) {
        usage(argv[0]);
        return 1;
    }
    if (strcmp(cmd, "watch") == 0 && argi + 1 < argc) {
        char *end;
        watch_ms = strtol(argv[argi + 1], &end, 10);
        if (argi + 2 != argc || end == argv[argi + 1] || *end != '\0' || watch_ms < 0 || watch_ms > 3600000L) {
            usage(argv[0]);
            return 1;
        }
    }
    if (strcmp(cmd, "edid") == 0) {
        int o = edid_offline_cmd(argc, argv, argi + 1);
        if (o == 2) usage(argv[0]);
        if (o != -100) return o ? 1 : 0;
    }
    if (strcmp(cmd, "flashread") == 0) {
        if (argi + 3 != argc || !hex_arg(argv[argi + 1], &fr_addr) || !hex_arg(argv[argi + 2], &fr_len)) {
            usage(argv[0]);
            return 1;
        }
        if (fr_len == 0 || fr_len > FLASHREAD_MAX || fr_addr >= FLASH_ADDR_END || fr_len > FLASH_ADDR_END - fr_addr) {
            fprintf(stderr, "flashread: ADDR + LEN must end at or below 0x%lX, with LEN from 1 to 0x%lX\n",
                    FLASH_ADDR_END, FLASHREAD_MAX);
            return 1;
        }
    }
    if (hid_init() < 0) return 1;
    if (strcmp(cmd, "list") == 0) {
        ret = open_device(NULL, 0, 1, 0) == 0 ? 0 : 1;
        hid_exit();
        return ret;
    }
    if (!serial && index < 0 && (flags & CMD_ANY_STICK)) index = 0;
    if ((ret = open_device(serial, index, 0, (flags & CMD_EXCLUSIVE) != 0)) < 0) {
        if (ret == -2)
            fprintf(stderr, "Several sticks are connected. Choose one with -s SERIAL or -i INDEX (see 'list').\n");
        if (ret == -3)
            fprintf(stderr, "Several sticks have the serial number %s. Choose one with -i INDEX (see 'list').\n", serial);
        if (ret == -4)
            fprintf(stderr, "Another stick could not be read, and it may have the serial number %s too.\n"
                            "Choose one with -i INDEX (see 'list').\n", serial);
        hid_exit();
        return 1;
    }

    int r = set ? setting_cmd(set, argc, argv, argi + 1) : c->run(argc, argv, argi + 1);
    if (r == 1) {
        fprintf(stderr, "Device does not answer this open-ms213x HID op (stock or older firmware?)\n");
        ret = 1;
    } else if (r == 2) {
        usage(argv[0]);
        ret = 1;
    } else if (r == 3) {
        ret = 1; /* message already printed */
    } else if (r < 0) {
        fprintf(stderr, "HID transfer failed: %s\n", hid_strerror(r));
        ret = 1;
    }
    hid_close();
    hid_exit();
    return ret;
}
