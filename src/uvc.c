/* SPDX-License-Identifier: MIT */
#include "uvc.h"
#include "settings.h"
#include "dwc3.h"
#include "video.h"
#include "hdmirx.h"
#include "nosig.h"
#include "audio.h"
#include "usb_hid.h"

/*
 * UVC 1.10 / UAC 1.0 USB Descriptors & VS_PROBE/VS_COMMIT stream state for open-ms2130.
 *
 * Exposes:
 *   IF 0:    UVC Video Control (Input Terminal 1 -> Processing Unit 3 -> Output Terminal 2)
 *   IF 1:    UVC Video Streaming (Bulk EP 0x83), format 1 = YUY2, format 2 = MJPEG, 14 sizes
 *              (stock's 11, 640x480 .. 1920x1080, then 640x360 / 384x216 / 320x240 for
 *              low-resolution grabbers such as HyperHDR) + 2560x1440 (MJPEG, and YUY2 at
 *              SuperSpeed). SuperSpeed: 60/50/30/20/10 fps (720p YUY2 also 120, 1440p
 *              30/25/20/15). High-Speed: MJPEG the same, YUY2 at the rates 480 Mbps carries.
 *   IF 2..3: UAC 1.0 Audio Control + Streaming (48 kHz 16-bit stereo, Isoch EP 0x82)
 *   IF 4:    HID Vendor interface (ms213x_flash / register access)
 */

#define UVC_COMMON_VC_AND_VS_IF \
    /* IAD: Video Interface Collection (IF 0..1) (8 B) */ \
    8, 0x0B, 0, 2, 0x0E, 0x03, 0x00, 0, \
    /* IF 0: Video Control Interface (9 B) */ \
    9, 0x04, 0, 0, 0, 0x0E, 0x01, 0x00, 0, \
    /* CS_INTERFACE: VC_HEADER (13 B; wTotalLength = 13+8+12+9 = 42) */ \
    13, 0x24, 0x01, 0x10, 0x01, 42, 0, \
    0x00, 0x6C, 0xDC, 0x02, /* dwClockFrequency = 48,000,000 Hz */ \
    1, 1,                   /* bInCollection = 1, baInterfaceNr(1) = 1 */ \
    /* CS_INTERFACE: VC_INPUT_TERMINAL (8 B; ID=1, External 0x0200) */ \
    8, 0x24, 0x02, 1, 0x00, 0x02, 0, 0, \
    /* CS_INTERFACE: VC_PROCESSING_UNIT (12 B; ID=3, src=1, Brightness/Contrast/Hue/Saturation + BacklightComp=Pillarbox) */ \
    12, 0x24, 0x05, UVC_PU_UNIT_ID, 1, 0x00, 0x00, 2, 0x0F, 0x01, 0, 0x00, \
    /* CS_INTERFACE: VC_OUTPUT_TERMINAL (9 B; ID=2, USB Streaming 0x0101, src=3) */ \
    9, 0x24, 0x03, 2, 0x01, 0x01, 0, UVC_PU_UNIT_ID, 0, \
    /* IF 1: Video Streaming Interface (9 B; Bulk EP 0x83) */ \
    9, 0x04, 1, 0, 1, 0x0E, 0x02, 0x00, 0

/*
 * Frame descriptors are generated from (size, rate list). Internal frame index = wire
 * bFrameIndex, same at both speeds and in both formats, in stock's order:
 *   1 1920x1080  2 1600x1200  3 1360x768  4 1280x1024  5 1280x960  6 1280x720
 *   7 1024x768   8 800x600    9 720x576  10 720x480   11 640x480
 * then the small sizes stock lacks (ambilight grabbers want a small picture at full rate,
 * and Pi 3 / Zero 2 W hosts are USB 2.0 only; all fit High-Speed YUY2 at 60 fps):
 *  12 640x360   13 384x216   14 320x240
 * and 15 2560x1440 (MJPEG at both speeds, YUY2 at SuperSpeed only: 221 MB/s at 30 fps).
 * Every size is a whole number of 16x8 MJPEG MCUs (480x270 isn't: 270 / 8 = 33.75).
 * The rate lists are the only per-speed difference. Any listed interval is honoured (see
 * video_compute_matched_timing), so the first (fastest) rate is the default.
 */
#define B2(v) ((v) & 0xFFu), (((v) >> 8) & 0xFFu)
#define B4(v) ((v) & 0xFFu), (((v) >> 8) & 0xFFu), (((v) >> 16) & 0xFFu), (((v) >> 24) & 0xFFu)
#define IVB(fps) B4(10000000uL / (fps))   /* dwFrameInterval, 100 ns units */

/* VS_FRAME_UNCOMPRESSED (sub 0x05) / VS_FRAME_MJPEG (sub 0x07), n discrete rates fhi..flo (26 + 4n B) */
#define UVC_FRAME(sub, idx, w, h, fhi, flo, n, ...) \
    (26u + 4u * (n)), 0x24, (sub), (idx), 0x00, B2(w), B2(h), \
    B4((uint32_t)(w) * (h) * 16uL * (flo)),  /* dwMinBitRate */ \
    B4((uint32_t)(w) * (h) * 16uL * (fhi)),  /* dwMaxBitRate */ \
    B4((uint32_t)(w) * (h) * 2uL),           /* dwMaxVideoFrameBufferSize */ \
    IVB(fhi), (n), __VA_ARGS__

/* 60/50/30/20/10 fps: every size in MJPEG, and YUY2 at SuperSpeed (46 B) */
#define UVC_FRAME_5R(sub, idx, w, h) \
    UVC_FRAME(sub, idx, w, h, 60uL, 10uL, 5, IVB(60uL), IVB(50uL), IVB(30uL), IVB(20uL), IVB(10uL))

#define UVC_ALL_SIZES_5R(sub) \
    UVC_FRAME_5R(sub,  1, 1920u, 1080u), \
    UVC_FRAME_5R(sub,  2, 1600u, 1200u), \
    UVC_FRAME_5R(sub,  3, 1360u,  768u), \
    UVC_FRAME_5R(sub,  4, 1280u, 1024u), \
    UVC_FRAME_5R(sub,  5, 1280u,  960u), \
    UVC_FRAME_5R(sub,  6, 1280u,  720u), \
    UVC_FRAME_5R(sub,  7, 1024u,  768u), \
    UVC_FRAME_5R(sub,  8,  800u,  600u), \
    UVC_FRAME_5R(sub,  9,  720u,  576u), \
    UVC_FRAME_5R(sub, 10,  720u,  480u), \
    UVC_FRAME_5R(sub, 11,  640u,  480u), \
    UVC_SMALL_SIZES_5R(sub)

/* 640x360 / 384x216 / 320x240 @ 60/50/30/20/10, every format and speed (3 x 46 B) */
#define UVC_SMALL_SIZES_5R(sub) \
    UVC_FRAME_5R(sub, 12,  640u,  360u), \
    UVC_FRAME_5R(sub, 13,  384u,  216u), \
    UVC_FRAME_5R(sub, 14,  320u,  240u)

/* 15 2560x1440 @ 30/25/20/15: a 1:1 store needs one 4M-px FRC buffer read at 120 MHz while it
 * is written, so at most half of a 1440p60 input's rate (video_compute_matched_timing) (42 B) */
#define UVC_FRAME_1440(sub) \
    UVC_FRAME(sub, 15, 2560u, 1440u, 30uL, 15uL, 4, IVB(30uL), IVB(25uL), IVB(20uL), IVB(15uL))

#define UVC_FRAMES_NUM 14u

/* VS_COLORFORMAT (6 B; BT.709 primaries/transfer, BT.601 matrix = the CSC's output) */
#define UVC_VS_COLORFORMAT 6, 0x24, 0x0D, 1, 1, 4

/* VS_INPUT_HEADER (15 B; 2 formats: YUY2 + MJPEG) */
#define UVC_VS_INPUT_HEADER(total) \
    15, 0x24, 0x01, 2, B2(total), 0x83, 0, 2, 0, 0, 0, 1, 0, 0

/* VS_FORMAT_UNCOMPRESSED #1 (YUY2, 16bpp) (27 B) */
#define UVC_VS_FORMAT_YUY2(nframes) \
    27, 0x24, 0x04, 1, (nframes), \
    'Y','U','Y','2', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71, \
    16, 1, 0, 0, 0, 0

/* SuperSpeed YUY2: 60/50/30/20/10 everywhere, 720p also 120, + 1440p (27 + 690 + 6 B) */
#define UVC_VS_YUY2_SS \
    UVC_VS_FORMAT_YUY2(UVC_FRAMES_NUM + 1u), \
    UVC_FRAME_5R(0x05,  1, 1920u, 1080u), \
    UVC_FRAME_5R(0x05,  2, 1600u, 1200u), \
    UVC_FRAME_5R(0x05,  3, 1360u,  768u), \
    UVC_FRAME_5R(0x05,  4, 1280u, 1024u), \
    UVC_FRAME_5R(0x05,  5, 1280u,  960u), \
    UVC_FRAME(0x05,  6, 1280u, 720u, 120uL, 10uL, 6, \
              IVB(120uL), IVB(60uL), IVB(50uL), IVB(30uL), IVB(20uL), IVB(10uL)), \
    UVC_FRAME_5R(0x05,  7, 1024u,  768u), \
    UVC_FRAME_5R(0x05,  8,  800u,  600u), \
    UVC_FRAME_5R(0x05,  9,  720u,  576u), \
    UVC_FRAME_5R(0x05, 10,  720u,  480u), \
    UVC_FRAME_5R(0x05, 11,  640u,  480u), \
    UVC_SMALL_SIZES_5R(0x05), \
    UVC_FRAME_1440(0x05), \
    UVC_VS_COLORFORMAT

/* High-Speed YUY2: stock's list, every rate within ~42 MB/s of 480 Mbps bulk, + the small
 * sizes at up to 60 fps (640x360@60 = 27.6 MB/s) (27 + 540 + 6 B) */
#define UVC_VS_YUY2_HS \
    UVC_VS_FORMAT_YUY2(UVC_FRAMES_NUM), \
    UVC_FRAME(0x05,  1, 1920u, 1080u, 10uL,  5uL, 2, IVB(10uL), IVB(5uL)), \
    UVC_FRAME(0x05,  2, 1600u, 1200u, 10uL,  5uL, 2, IVB(10uL), IVB(5uL)), \
    UVC_FRAME(0x05,  3, 1360u,  768u, 15uL,  8uL, 2, IVB(15uL), IVB(8uL)), \
    UVC_FRAME(0x05,  4, 1280u, 1024u, 15uL,  8uL, 2, IVB(15uL), IVB(8uL)), \
    UVC_FRAME(0x05,  5, 1280u,  960u, 15uL,  8uL, 2, IVB(15uL), IVB(8uL)), \
    UVC_FRAME(0x05,  6, 1280u,  720u, 20uL, 10uL, 2, IVB(20uL), IVB(10uL)), \
    UVC_FRAME(0x05,  7, 1024u,  768u, 20uL, 10uL, 2, IVB(20uL), IVB(10uL)), \
    UVC_FRAME(0x05,  8,  800u,  600u, 30uL, 10uL, 3, IVB(30uL), IVB(20uL), IVB(10uL)), \
    UVC_FRAME(0x05,  9,  720u,  576u, 50uL, 10uL, 4, IVB(50uL), IVB(25uL), IVB(20uL), IVB(10uL)), \
    UVC_FRAME(0x05, 10,  720u,  480u, 60uL, 10uL, 4, IVB(60uL), IVB(30uL), IVB(20uL), IVB(10uL)), \
    UVC_FRAME(0x05, 11,  640u,  480u, 60uL, 10uL, 4, IVB(60uL), IVB(30uL), IVB(20uL), IVB(10uL)), \
    UVC_SMALL_SIZES_5R(0x05), \
    UVC_VS_COLORFORMAT

/* MJPEG format #2 + 14 frames @ 60/50/30/20/10 + 1440p + COLORFORMAT (11 + 686 + 6 B), same
 * at both speeds */
#define UVC_VS_MJPEG \
    11, 0x24, 0x06, 2, UVC_FRAMES_NUM + 1u, 0x01, 1, 0, 0, 0, 0, \
    UVC_ALL_SIZES_5R(0x07), \
    UVC_FRAME_1440(0x07), \
    UVC_VS_COLORFORMAT

/* VS class-specific totals (wTotalLength of VS_INPUT_HEADER) */
#define UVC_VS_SS_TOTAL (15u + 27u + 690u + 6u + 11u + 686u + 6u)  /* 1441 */
#define UVC_VS_HS_TOTAL (15u + 27u + 540u + 6u + 11u + 686u + 6u)  /* 1291 */

#define UAC_COMMON_AC_AND_AS_HEAD \
    /* IAD: Audio Interface Collection (IF 2..3) (8 B) */ \
    8, 0x0B, 2, 2, 0x01, 0x02, 0x00, 0, \
    /* IF 2: Audio Control Interface (9 B) */ \
    9, 0x04, 2, 0, 0, 0x01, 0x01, 0x00, 0, \
    /* CS_INTERFACE: AC_HEADER (9 B; wTotalLength = 9+12+8+9 = 38 = 0x26) */ \
    9, 0x24, 0x01, 0x00, 0x01, 0x26, 0x00, 1, 3, \
    /* CS_INTERFACE: AC_INPUT_TERMINAL (12 B; ID=1, Digital Audio 0x0602, 2ch L+R) */ \
    12, 0x24, 0x02, 1, 0x02, 0x06, 0, 2, 0x03, 0x00, 0, 0, \
    /* CS_INTERFACE: AC_FEATURE_UNIT (8 B; ID=2, src=1, Master Mute + Volume) */ \
    8, 0x24, 0x06, 2, 1, 1, 0x03, 0x00, \
    /* CS_INTERFACE: AC_OUTPUT_TERMINAL (9 B; ID=3, USB Streaming 0x0101, src=2) */ \
    9, 0x24, 0x03, 3, 0x01, 0x01, 0, 2, 0, \
    /* IF 3 Alt 0: Audio Streaming zero-bandwidth (9 B) */ \
    9, 0x04, 3, 0, 0, 0x01, 0x02, 0x00, 0, \
    /* IF 3 Alt 1: Audio Streaming active, 1 Isoch IN EP 0x82 (9 B) */ \
    9, 0x04, 3, 1, 1, 0x01, 0x02, 0x00, 0, \
    /* CS_INTERFACE: AS_GENERAL (7 B; bTerminalLink=3, PCM 0x0001) */ \
    7, 0x24, 0x01, 3, 0, 0x01, 0x00, \
    /* CS_INTERFACE: AS_FORMAT_TYPE I (11 B; 2ch, 2B/sample, 16-bit, 48000 Hz) */ \
    11, 0x24, 0x02, 0x01, 2, 2, 16, 1, 0x80, 0xBB, 0x00, \
    /* Standard AS Isochronous IN EP 0x82 (9 B; Sync, MPS=192, bInterval=4 -> 1 ms) */ \
    9, 0x05, 0x82, 0x0D, 0xC0, 0x00, 4, 0, 0

#define UAC_CS_EP_AND_HID_IF4 \
    /* CS_ENDPOINT: AS_EP_GENERAL (7 B) */ \
    7, 0x25, 0x01, 0x00, 0x00, 0x00, 0x00, \
    /* IF 4: HID Vendor Interface + HID desc (9 + 9 B). Linux usbhid refuses to bind \
     * a HID interface without an interrupt IN endpoint ("couldn't find an input \
     * interrupt endpoint", logged on every libusb re-attach), so like stock there is \
     * an idle Interrupt IN EP 0x84 (7 B; MPS 64, bInterval 16) that only ever NAKs. */ \
    9, 0x04, 4, 0, 1, 0x03, 0x00, 0x00, 0, \
    9, 0x21, 0x11, 0x01, 0x00, 1, 0x22, HID_REPORT_DESC_LEN, 0, \
    7, 0x05, 0x84, 0x03, 64, 0x00, 16

const __code uint8_t uvc_desc_config_ss[] = {
    /* Configuration Descriptor (9 B; wTotalLength=UVC_CFG_SS_LEN, 5 IFs, 496mA @ 8mA/unit) */
    9, 0x02, B2(UVC_CFG_SS_LEN), 5, 1, 0, 0x80, 62,
    UVC_COMMON_VC_AND_VS_IF,
    UVC_VS_INPUT_HEADER(UVC_VS_SS_TOTAL),
    UVC_VS_YUY2_SS,
    UVC_VS_MJPEG,
    /* Bulk IN EP 0x83 (1024 B) + SuperSpeed Companion (bMaxBurst=15) (13 B) */
    7, 0x05, 0x83, 0x02, 0x00, 0x04, 0x00,
    6, 0x30, 15, 0x00, 0x00, 0x00,
    UAC_COMMON_AC_AND_AS_HEAD,
    /* SuperSpeed Endpoint Companion for Isoch IN EP 0x82 (wBytesPerInterval=192) (6 B) */
    6, 0x30, 0x00, 0x00, 0xC0, 0x00,
    UAC_CS_EP_AND_HID_IF4,
    /* SuperSpeed Endpoint Companion for Interrupt IN EP 0x84 (wBytesPerInterval=64) (6 B) */
    6, 0x30, 0x00, 0x00, 64, 0x00
};

const __code uint8_t uvc_desc_config_hs[] = {
    /* Configuration Descriptor (9 B; wTotalLength=UVC_CFG_HS_LEN, 5 IFs, 500mA @ 2mA/unit) */
    9, 0x02, B2(UVC_CFG_HS_LEN), 5, 1, 0, 0x80, 250,
    UVC_COMMON_VC_AND_VS_IF,
    UVC_VS_INPUT_HEADER(UVC_VS_HS_TOTAL),
    UVC_VS_YUY2_HS,
    UVC_VS_MJPEG,
    /* Bulk IN EP 0x83 (512 B) (7 B) */
    7, 0x05, 0x83, 0x02, 0x00, 0x02, 0x00,
    UAC_COMMON_AC_AND_AS_HEAD,
    UAC_CS_EP_AND_HID_IF4
};

/* Compile-time checks: the declared lengths (wTotalLength, EP0 send) match the tables */
typedef char uvc_cfg_ss_len_check[(sizeof(uvc_desc_config_ss) == UVC_CFG_SS_LEN) ? 1 : -1];
typedef char uvc_cfg_hs_len_check[(sizeof(uvc_desc_config_hs) == UVC_CFG_HS_LEN) ? 1 : -1];

__xdata uvc_state_t uvc_state;

uint16_t uvc_max_payload(void) {
    return usb_hid_is_superspeed() ? (uint16_t)UVC_MAX_PAYLOAD_SIZE : (uint16_t)UVC_MAX_PAYLOAD_SIZE_HS;
}

/*
 * Frame lookup in the active (SS or HS) configuration descriptor, so sizes, buffer sizes
 * and frame intervals have one source of truth. Returns the VS_FRAME_* descriptor
 * (w @5, h @7, dwMaxVideoFrameBufferSize @17, dwDefaultFrameInterval @21, n @25,
 * intervals @26), or 0.
 */
static const __code uint8_t *uvc_find_frame(uint8_t fmt, uint8_t fidx) {
    const __code uint8_t *p;
    const __code uint8_t *end;
    uint8_t in_vs = 0u, cur_fmt = 0u;
    if (usb_hid_is_superspeed()) {
        p = uvc_desc_config_ss; end = p + UVC_CFG_SS_LEN;
    } else {
        p = uvc_desc_config_hs; end = p + UVC_CFG_HS_LEN;
    }
    while (p < end && p[0] != 0u) {
        if (p[1] == 0x04u) {                       /* INTERFACE: track the VS interface */
            in_vs = (p[5] == 0x0Eu && p[6] == 0x02u) ? 1u : 0u;
        } else if (in_vs && p[1] == 0x24u) {
            if (p[2] == 0x04u || p[2] == 0x06u) {  /* VS_FORMAT_UNCOMPRESSED / _MJPEG */
                cur_fmt = p[3];
            } else if ((p[2] == 0x05u || p[2] == 0x07u) && cur_fmt == fmt && p[3] == fidx) {
                return p;
            }
        }
        p += p[0];
    }
    return 0;
}

static uint16_t code_u16(const __code uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t code_u32(const __code uint8_t *p) {
    return (uint32_t)code_u16(p) | ((uint32_t)code_u16(p + 2) << 16);
}

static void uvc_get_frame_dims(uint8_t fmt, uint8_t idx, uint16_t *w, uint16_t *h) {
    const __code uint8_t *f = uvc_find_frame(fmt, idx);
    if (!f) f = uvc_find_frame(fmt, 1u);
    *w = code_u16(f + 5);
    *h = code_u16(f + 7);
}

/* Listed interval closest to ival (the default for 0); *lo / *hi = fastest / slowest listed */
static __xdata uint32_t iv_lo, iv_hi;
static uint32_t uvc_snap_interval(const __code uint8_t *f, uint32_t ival) {
    uint8_t n = f[25];
    const __code uint8_t *iv = f + 26;
    uint32_t best = code_u32(f + 21), best_err = 0xFFFFFFFFuL, v, err;
    iv_lo = 0xFFFFFFFFuL;
    iv_hi = 0uL;
    while (n--) {
        v = code_u32(iv);
        iv += 4;
        if (v < iv_lo) iv_lo = v;
        if (v > iv_hi) iv_hi = v;
        if (ival == 0uL) continue;
        err = (v > ival) ? v - ival : ival - v;
        if (err < best_err) { best_err = err; best = v; }
    }
    return best;
}

static void put_u32le(__xdata uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t get_u32le(const __xdata uint8_t *p) {
    return ((uint32_t)p[0])
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static void uvc_cur_dims(uint16_t *w, uint16_t *h) {
    uvc_get_frame_dims(uvc_state.format_index, uvc_state.frame_index, w, h);
}

static __xdata uint8_t  stream_active = 0;
static __xdata uint8_t  switch_to_nosig = 0;
static __xdata int8_t   pu_brightness = 0;
static __xdata uint8_t  pu_contrast = 128u;
static __xdata uint8_t  pu_saturation = 128u;
static __xdata int8_t   pu_hue = 0;
static __xdata uint8_t  pu_pillarbox = 1u;

void uvc_init(void) {
    uvc_state.format_index   = 1u;
    uvc_state.frame_index    = 1u;
    uvc_state.frame_interval = 0uL; /* set from the descriptor by the first probe/commit */
    uvc_state.max_frame_size = UVC_FRAME_1080P_SIZE;
    uvc_state.committed      = 0u;
    stream_active            = 0u;
    switch_to_nosig          = 0u;
    pu_brightness            = 0;
    pu_contrast              = 128u;
    pu_saturation            = 128u;
    pu_hue                   = 0;
    pu_pillarbox             = 1u;
    nosig_init();
}

/* Clamp a (format, frame, interval) request to something the active descriptors list */
static const __code uint8_t *uvc_resolve(uint8_t *fmt, uint8_t *fidx, uint32_t *ival) {
    const __code uint8_t *f;
    if (*fmt < 1u || *fmt > 2u) *fmt = 1u;
    f = uvc_find_frame(*fmt, *fidx);
    if (!f) {
        *fidx = 1u;
        f = uvc_find_frame(*fmt, 1u);
    }
    *ival = uvc_snap_interval(f, *ival);
    return f;
}

void uvc_fill_probe(__xdata uint8_t *buf, uint8_t req_code) {
    uint8_t fmt  = uvc_state.format_index;
    uint8_t fidx = uvc_state.frame_index;
    uint32_t ival = uvc_state.frame_interval;
    const __code uint8_t *f;

    for (uint8_t i = 0; i < UVC_PROBE_LEN; i++) buf[i] = 0u;

    if (req_code == UVC_GET_DEF) {
        fmt  = 1u;
        fidx = 1u;
        ival = 0uL;
    }
    f = uvc_resolve(&fmt, &fidx, &ival);
    if (req_code == UVC_GET_MIN) ival = iv_lo;
    else if (req_code == UVC_GET_MAX) ival = iv_hi;

    buf[0] = 0x01; /* bmHint = dwFrameInterval */
    buf[2] = fmt;  /* bFormatIndex: 1 = YUY2, 2 = MJPEG */
    buf[3] = fidx;
    put_u32le(buf + 4, ival);
    put_u32le(buf + 18, code_u32(f + 17));
    put_u32le(buf + 22, (uint32_t)uvc_max_payload());
}

void uvc_apply_probe(const __xdata uint8_t *buf, uint8_t is_commit) {
    uint8_t fmt  = buf[2];
    uint8_t fidx = buf[3];
    uint32_t ival = get_u32le(buf + 4);
    const __code uint8_t *f = uvc_resolve(&fmt, &fidx, &ival);

    uvc_state.format_index   = fmt;
    uvc_state.frame_index    = fidx;
    uvc_state.frame_interval = ival;
    uvc_state.max_frame_size = code_u32(f + 17);
    if (is_commit) {
        uvc_state.committed = 1u;
    }
}

/* --- UVC 1.10 Processing Unit (Unit ID 3: Brightness, Contrast, Hue, Saturation) --- */

uint8_t uvc_pu_get(uint8_t cs, uint8_t req_code, __xdata uint8_t *buf) {
    uint16_t val;
    uint8_t is_signed;

    if (cs == UVC_PU_BACKLIGHT_COMP) {
        if (req_code == UVC_GET_INFO) {
            buf[0] = 0x03u;
            return 1u;
        }
        switch (req_code) {
            case UVC_GET_CUR: val = (uint16_t)pu_pillarbox; break;
            case UVC_GET_MIN: val = 0u; break;
            case UVC_GET_MAX: val = 1u; break;
            case UVC_GET_RES: val = 1u; break;
            case UVC_GET_DEF: /* the saved boot default, if any */
                val = (settings_get(SETTING_PILLARBOX) == 0u) ? 0u : 1u;
                break;
            default: return 0u;
        }
        buf[0] = (uint8_t)(val & 0xFFu);
        buf[1] = 0u;
        return 2u;
    }

    if (cs == UVC_PU_BRIGHTNESS || cs == UVC_PU_HUE) {
        is_signed = 1u;
    } else if (cs == UVC_PU_CONTRAST || cs == UVC_PU_SATURATION) {
        is_signed = 0u;
    } else {
        return 0u;
    }

    if (req_code == UVC_GET_INFO) {
        buf[0] = 0x03u; /* GET + SET supported */
        return 1u;
    }

    switch (req_code) {
        case UVC_GET_CUR:
            if (cs == UVC_PU_BRIGHTNESS)      val = (uint16_t)(int16_t)pu_brightness;
            else if (cs == UVC_PU_HUE)        val = (uint16_t)(int16_t)pu_hue;
            else if (cs == UVC_PU_CONTRAST)   val = (uint16_t)pu_contrast;
            else                              val = (uint16_t)pu_saturation;
            break;
        case UVC_GET_MIN:
            val = is_signed ? (uint16_t)(int16_t)-128 : 0u;
            break;
        case UVC_GET_MAX:
            val = is_signed ? 127u : 255u;
            break;
        case UVC_GET_RES:
            val = 1u;
            break;
        case UVC_GET_DEF:
            val = is_signed ? 0u : 128u;
            break;
        default:
            return 0u;
    }

    buf[0] = (uint8_t)(val & 0xFFu);
    buf[1] = (uint8_t)(val >> 8);
    return 2u;
}

uint8_t uvc_pu_set(uint8_t cs, const __xdata uint8_t *buf) {
    uint16_t uval = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
    int16_t  sval = (int16_t)uval;

    if (cs == UVC_PU_BACKLIGHT_COMP) {
        uvc_set_pillarbox(uval != 0u ? 1u : 0u);
        return 1u;
    }

    if (cs == UVC_PU_BRIGHTNESS) {
        if (sval < -128) sval = -128;
        if (sval > 127)  sval = 127;
        pu_brightness = (int8_t)sval;
    } else if (cs == UVC_PU_HUE) {
        if (sval < -128) sval = -128;
        if (sval > 127)  sval = 127;
        pu_hue = (int8_t)sval;
    } else if (cs == UVC_PU_CONTRAST) {
        if (uval > 255u) uval = 255u;
        pu_contrast = (uint8_t)uval;
    } else if (cs == UVC_PU_SATURATION) {
        if (uval > 255u) uval = 255u;
        pu_saturation = (uint8_t)uval;
    } else {
        return 0u;
    }

    video_set_bcsh(pu_brightness, pu_contrast, pu_saturation, pu_hue);
    return 1u;
}

/* --- Live HDMI Hardware DMA <-> Pre-rendered "NO SIGNAL" / "OUT OF RANGE" Streamer --- */

/* Live video when HDMI is locked and the input can be shown at the committed mode; otherwise
 * the CPU-drawn screen, whose message this selects (applied at its next start). */
static uint8_t uvc_input_live(void) {
    uint16_t w, h;
    uint8_t st;
    uvc_cur_dims(&w, &h);
    st = video_check_input(w, h, uvc_state.frame_interval, (uvc_state.format_index == 2u) ? 1u : 0u);
    nosig_set_message((st == VID_IN_OOR_SIZE || st == VID_IN_OOR_BW)
                      ? NOSIG_MSG_OUT_OF_RANGE : NOSIG_MSG_NO_SIGNAL);
    return (st == VID_IN_LIVE || st == VID_IN_FITTED) ? 1u : 0u;
}

/* Start live hardware video or the CPU-drawn screen, whichever uvc_input_live() picks */
static void uvc_start_path(void) {
    uint16_t w, h;
    uint8_t is_mjpeg = (uvc_state.format_index == 2u) ? 1u : 0u;
    uvc_cur_dims(&w, &h);
    if (uvc_input_live()) {
        nosig_invalidate_sram();
        video_stream_start(w, h, uvc_state.frame_interval, is_mjpeg);
    } else {
        nosig_stream_start(w, h, is_mjpeg, uvc_state.frame_interval);
    }
}

/* Live -> CPU-drawn screen: stop the 0xF120 DMA, then start the screen at DEPENDXFER
 * EPCMDCMPLT (uvc_on_ep7_cmd_complete) or right away if EP 7 is already idle. */
static void uvc_switch_to_screen(void) {
    switch_to_nosig = 1u;
    video_stream_stop();
    if (!dwc3_ep_bulk_in_is_ending()) {
        switch_to_nosig = 0u;
        uvc_start_path();
    }
}

void uvc_stream_start(void) {
    if (stream_active) return;
    /* Committed without a probe, or the link speed changed the lists: resolve against them */
    uvc_resolve(&uvc_state.format_index, &uvc_state.frame_index, &uvc_state.frame_interval);
    stream_active = 1u;
    switch_to_nosig = 0u;
    /* Live HDMI uses the hardware pipeline; when unlocked or out of range, both YUY2 and MJPEG
     * stream the CPU-composed animated screen from DWC3 SRAM (see nosig.c). */
    uvc_start_path();
}

void uvc_stream_stop(void) {
    stream_active = 0u;
    switch_to_nosig = 0u;
    uvc_state.committed = 0u;
    nosig_stream_stop();
    video_stream_stop();
}

void uvc_stream_on_xfer_complete(void) {
    uint16_t w, h;
    uint8_t is_mjpeg;
    dwc3_ep_bulk_in_on_xfer_complete();
    if (!stream_active) return;
    is_mjpeg = (uvc_state.format_index == 2u) ? 1u : 0u;
    if (nosig_is_active()) {
        if (nosig_on_xfer_complete()) {
            /* Clean EOF handover from the screen -> live HDMI hardware DMA (or the screen
             * again, with a new message) */
            uvc_start_path();
        }
    } else if (hdmirx_is_locked() && !switch_to_nosig) {
        /* Unexpected XFERCOMPLETE on infinite HW ring (e.g. ZLP race on live restart):
         * re-arm 0xF120 + EP 7 circular TRB ring immediately. */
        uvc_cur_dims(&w, &h);
        video_stream_start(w, h, uvc_state.frame_interval, is_mjpeg);
    }
}

/* Re-check the input (size, rate, fit setting) against the committed mode and switch between
 * live video, OUT OF RANGE and NO SIGNAL at a clean boundary when the answer changed. */
static __xdata uint8_t input_recheck = 0u;

static void uvc_input_recheck(void) {
    uint8_t live;
    if (!stream_active || switch_to_nosig) return;
    live = uvc_input_live();
    if (nosig_is_active()) {
        if (live || nosig_get_message() != nosig_shown_message()) {
            nosig_request_hdmi_handover();
        }
    } else if (!live && video_is_live()) {
        uvc_switch_to_screen();
    }
}

/* Deferred to the main loop (uvc_poll): callers include HID/UVC control requests, and
 * switching paths there would render the CPU screen, which polls USB, from inside the HID
 * handler (non-reentrant; the request's GET_REPORT then timed out). */
void uvc_on_input_changed(void) {
    input_recheck = 1u;
}

void uvc_poll(void) {
    if (!input_recheck) return;
    input_recheck = 0u;
    uvc_input_recheck();
}

void uvc_on_hdmi_locked(void) {
    uvc_input_recheck();
}

void uvc_on_hdmi_unlocked(void) {
    if (!stream_active) return;
    if (!nosig_is_active()) {
        uvc_switch_to_screen();
    } else {
        uvc_input_recheck();   /* OUT OF RANGE -> NO SIGNAL */
    }
}

void uvc_on_ep7_cmd_complete(void) {
    if (switch_to_nosig && stream_active) {
        switch_to_nosig = 0u;
        uvc_start_path();
    }
}

void uvc_on_video_stall(void) {
    if (!stream_active || nosig_is_active()) return;
    /* Cleanly tear down stalled 0xF120 + EP7 transfer and re-arm on EPCMDCMPLT;
     * also re-arm Isoch EP 5 since a 0xF120 packetizer stall can stall 0xF100 too. */
    switch_to_nosig = 1u;
    video_stream_stop();
    audio_stream_stop();
    if (!dwc3_ep_bulk_in_is_ending()) {
        switch_to_nosig = 0u;
        uvc_start_path();
    }
}

uint8_t uvc_is_streaming(void) {
    return stream_active;
}

uint8_t uvc_get_pillarbox(void) {
    return pu_pillarbox;
}

void uvc_set_pillarbox(uint8_t enabled) {
    pu_pillarbox = enabled ? 1u : 0u;
    video_set_pillarbox(pu_pillarbox);
}
