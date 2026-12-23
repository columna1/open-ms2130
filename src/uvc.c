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
 * Frame descriptors are generated at run time from (size, rate list), so the two
 * configuration descriptors (~3.2 KB as tables) take ~100 B of tables in CODE. Internal frame index = wire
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

#ifdef BOARD_MS2130S
#define UVC_FRAMES_NUM 11u   /* stock's sizes, YUY2 only so far */
#define UVC_FORMATS    1u
#else
#define UVC_FRAMES_NUM 14u   /* + 2560x1440 (15) where listed */
#define UVC_FORMATS    2u
#endif

/* Frame sizes for bFrameIndex 1..15: width / 16, height / 8 */
static const __code uint8_t frame_size[15][2] = {
    {1920u / 16u, 1080u / 8u}, {1600u / 16u, 1200u / 8u}, {1360u / 16u, 768u / 8u},
    {1280u / 16u, 1024u / 8u}, {1280u / 16u,  960u / 8u}, {1280u / 16u, 720u / 8u},
    {1024u / 16u,  768u / 8u}, { 800u / 16u,  600u / 8u}, { 720u / 16u, 576u / 8u},
    { 720u / 16u,  480u / 8u}, { 640u / 16u,  480u / 8u}, { 640u / 16u, 360u / 8u},
    { 384u / 16u,  216u / 8u}, { 320u / 16u,  240u / 8u}, {2560u / 16u, 1440u / 8u}
};

/*
 * Rate lists: n, then n frame rates (fps), fastest first. dwFrameInterval = 10^7 / fps
 * (100 ns units, truncated), dwDefaultFrameInterval = the first, dwMin/MaxBitRate =
 * w x h x 16 x slowest / fastest rate, dwMaxVideoFrameBufferSize = w x h x 2.
 *   5R: 60/50/30/20/10, every size in MJPEG and YUY2 at SuperSpeed
 *   1440: 2560x1440 @ 30/25/20/15. A 1:1 store needs one 4M-px FRC buffer read at 120 MHz
 *     while it is written, so at most half of a 1440p60 input's rate
 *     (video_compute_matched_timing)
 *   120: SuperSpeed YUY2 1280x720 also at 120
 *   HS*: High-Speed YUY2, stock's list: every rate within ~42 MB/s of 480 Mbps bulk; the
 *     small sizes at up to 60 fps (640x360@60 = 27.6 MB/s)
 */
#define RL_5R    0u
#define RL_1440  6u
#define RL_120  11u
#define RL_HS10 18u
#define RL_HS15 21u
#define RL_HS20 24u
#define RL_HS30 27u
#define RL_HS50 31u
#define RL_HS60 36u
static const __code uint8_t rate_lists[] = {
    5, 60, 50, 30, 20, 10,          /* RL_5R */
    4, 30, 25, 20, 15,              /* RL_1440 */
    6, 120, 60, 50, 30, 20, 10,     /* RL_120 */
    2, 10, 5,                       /* RL_HS10 */
    2, 15, 8,                       /* RL_HS15 */
    2, 20, 10,                      /* RL_HS20 */
    3, 30, 20, 10,                  /* RL_HS30 */
    4, 50, 25, 20, 10,              /* RL_HS50 */
    4, 60, 30, 20, 10               /* RL_HS60 */
};
/* High-Speed YUY2, bFrameIndex 1..14 (no 2560x1440: 221 MB/s at 30 fps) */
static const __code uint8_t hs_yuy2_rates[UVC_FRAMES_NUM] = {
    RL_HS10, RL_HS10, RL_HS15, RL_HS15, RL_HS15, RL_HS20, RL_HS20,
    RL_HS30, RL_HS50, RL_HS60, RL_HS60
#ifndef BOARD_MS2130S
    , RL_5R, RL_5R, RL_5R
#endif
};

/* VS_COLORFORMAT (6 B; BT.709 primaries/transfer, BT.601 matrix = the CSC's output) */
#define UVC_VS_COLORFORMAT 6, 0x24, 0x0D, 1, 1, 4

/* VS_FORMAT_UNCOMPRESSED #1 (YUY2, 16bpp) (27 B), after bNumFrameDescriptors */
#define UVC_VS_FORMAT_YUY2_TAIL \
    'Y','U','Y','2', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71, \
    16, 1, 0, 0, 0, 0

/* MJPEG format #2 (11 B; 15 frames, same at both speeds) */
#define UVC_VS_FORMAT_MJPEG \
    11, 0x24, 0x06, 2, UVC_FRAMES_NUM + 1u, 0x01, 1, 0, 0, 0, 0

/* VS class-specific totals (wTotalLength of VS_INPUT_HEADER): header, YUY2 format + frames
 * + colour, MJPEG format + frames + colour */
#define UVC_VS_SS_TOTAL (15u + 27u + 690u + 6u + 11u + 686u + 6u)  /* 1441 */
#define UVC_VS_HS_TOTAL (15u + 27u + 540u + 6u + 11u + 686u + 6u)  /* 1291 */

/* MS2130S: one format, 11 frames of 5 rates (SuperSpeed) or 29 rates in all (High-Speed) */
#define UVC_VS_S_SS_TOTAL (14u + 27u + 11u * 46u + 6u)
#define UVC_VS_S_HS_TOTAL (14u + 27u + 11u * 26u + 4u * 29u + 6u)
#define UVC_CFG_S_SS_LEN  (9u + 68u + UVC_VS_S_SS_TOTAL + 13u + 18u + 31u)
#define UVC_CFG_S_HS_LEN  (9u + 68u + UVC_VS_S_HS_TOTAL + 7u + 18u + 25u)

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

/* Fixed pieces of the configuration descriptors, in order; uvc_put_config() puts the
 * speed-dependent bytes and the frame descriptors between them */
static const __code uint8_t cfg_head[] = {
    /* Configuration Descriptor (9 B), after wTotalLength: 5 IFs, then bMaxPower */
    5, 1, 0, 0x80
};
static const __code uint8_t cfg_vc[] = {
    UVC_COMMON_VC_AND_VS_IF,
    /* VS_INPUT_HEADER (15 B; 2 formats: YUY2 + MJPEG), up to wTotalLength */
    15, 0x24, 0x01, 2
};
static const __code uint8_t cfg_vs_head[] = {
    0x83, 0, 2, 0, 0, 0, 1, 0, 0,   /* rest of VS_INPUT_HEADER */
    27, 0x24, 0x04, 1               /* VS_FORMAT_UNCOMPRESSED, up to bNumFrameDescriptors */
};
static const __code uint8_t cfg_yuy2_tail[] = { UVC_VS_FORMAT_YUY2_TAIL };
static const __code uint8_t cfg_mjpeg[] = { UVC_VS_COLORFORMAT, UVC_VS_FORMAT_MJPEG };
static const __code uint8_t cfg_bulk[] = {
    UVC_VS_COLORFORMAT,
    /* Bulk IN EP 0x83 (7 B) up to wMaxPacketSize high byte (SS 1024 + companion, HS 512),
     * bInterval 0 */
    7, 0x05, 0x83, 0x02, 0x00
};
static const __code uint8_t cfg_bulk_ss[] = {
    0x04, 0x00,
    /* SuperSpeed Companion (bMaxBurst=15) (6 B) */
    6, 0x30, 15, 0x00, 0x00, 0x00
};
static const __code uint8_t cfg_uac[] = { UAC_COMMON_AC_AND_AS_HEAD };
/* SuperSpeed Endpoint Companion for Isoch IN EP 0x82 (wBytesPerInterval=192) (6 B) */
static const __code uint8_t cfg_comp_82[] = { 6, 0x30, 0x00, 0x00, 0xC0, 0x00 };
static const __code uint8_t cfg_hid[] = { UAC_CS_EP_AND_HID_IF4 };
/* SuperSpeed Endpoint Companion for Interrupt IN EP 0x84 (wBytesPerInterval=64) (6 B) */
static const __code uint8_t cfg_comp_84[] = { 6, 0x30, 0x00, 0x00, 64, 0x00 };

/*
 * Frame lookup for the active link speed: whether (fmt, fidx) is listed, and its size and
 * rate list (fr_w, fr_h, fr_rl). Sizes, buffer sizes and frame intervals have one source of
 * truth: the descriptors are generated from the same tables.
 */
static __xdata uint16_t fr_w, fr_h;
static __xdata uint8_t  fr_rl;
static __xdata uint32_t fr_px;

static uint8_t uvc_frame(uint8_t fmt, uint8_t fidx) {
    uint8_t i = (uint8_t)(fidx - 1u);
#ifdef BOARD_MS2130S
    if (fmt != 1u || i >= UVC_FRAMES_NUM) return 0u;
    fr_rl = usb_hid_is_superspeed() ? RL_5R : hs_yuy2_rates[i];
#else
    if ((uint8_t)(fmt - 1u) >= 2u || i >= UVC_FRAMES_NUM + 1u) return 0u;
    if (fmt == 1u && !usb_hid_is_superspeed()) {
        if (i == UVC_FRAMES_NUM) return 0u;
        fr_rl = hs_yuy2_rates[i];
    } else if (i == UVC_FRAMES_NUM) {
        fr_rl = RL_1440;
    } else {
        fr_rl = (fmt == 1u && fidx == 6u) ? RL_120 : RL_5R;
    }
#endif
    fr_w = (uint16_t)frame_size[i][0] << 4;
    fr_h = (uint16_t)frame_size[i][1] << 3;
    fr_px = (uint32_t)fr_w * fr_h;
    return 1u;
}

/* The k-th rate (1..n) of the current frame as a frame interval */
static uint32_t fr_ival(uint8_t k) {
    return 10000000uL / rate_lists[(uint8_t)(fr_rl + k)];
}

/* VS_FRAME_UNCOMPRESSED (sub 0x05) / VS_FRAME_MJPEG (sub 0x07) for each listed size */
static void put_frames(uint8_t fmt, uint8_t sub) {
    for (uint8_t idx = 1u; idx <= UVC_FRAMES_NUM + 1u; idx++) {
        uint8_t n;
        if (!uvc_frame(fmt, idx)) continue;
        n = rate_lists[fr_rl];
        ep0_put((uint8_t)(26u + 4u * n));
        ep0_put(0x24u);
        ep0_put(sub);
        ep0_put(idx);
        ep0_put(0x00u);
        ep0_put16(fr_w);
        ep0_put16(fr_h);
        ep0_put32(fr_px * 16uL * rate_lists[(uint8_t)(fr_rl + n)]);  /* dwMinBitRate */
        ep0_put32(fr_px * 16uL * rate_lists[(uint8_t)(fr_rl + 1u)]); /* dwMaxBitRate */
        ep0_put32(fr_px << 1);                       /* dwMaxVideoFrameBufferSize */
        ep0_put32(fr_ival(1u));                      /* dwDefaultFrameInterval */
        ep0_put(n);
        for (uint8_t k = 1u; k <= n; k++) ep0_put32(fr_ival(k));
    }
}

/* The configuration descriptor for the link speed, into the EP0 data buffer */
void uvc_put_config(void) {
    uint8_t ss = usb_hid_is_superspeed();
    ep0_put(9u);
    ep0_put(0x02u);
#ifdef BOARD_MS2130S
    /* Video (IF 0..1) and HID (IF 4, which ms213x_flash addresses). Until audio is ported,
       2 and 3 are endpoint-free vendor interfaces. */
    ep0_put16(ss ? UVC_CFG_S_SS_LEN : UVC_CFG_S_HS_LEN);
    ep0_put_bytes(cfg_head, sizeof(cfg_head));
    ep0_put(ss ? 62u : 250u);
    ep0_put_bytes(cfg_vc, sizeof(cfg_vc) - 4u);
    ep0_put(14u);                                    /* VS_INPUT_HEADER, one format */
    ep0_put(0x24u);
    ep0_put(0x01u);
    ep0_put(1u);
    ep0_put16(ss ? UVC_VS_S_SS_TOTAL : UVC_VS_S_HS_TOTAL);
    ep0_put_bytes(cfg_vs_head, 8u);
    ep0_put_bytes(cfg_vs_head + 9, sizeof(cfg_vs_head) - 9u);
    ep0_put(UVC_FRAMES_NUM);
    ep0_put_bytes(cfg_yuy2_tail, sizeof(cfg_yuy2_tail));
    put_frames(1u, 0x05u);
    ep0_put_bytes(cfg_bulk, sizeof(cfg_bulk));
    if (ss) ep0_put_bytes(cfg_bulk_ss, sizeof(cfg_bulk_ss));
    else    ep0_put16(0x0002u);
    for (uint8_t i = 2u; i < 4u; i++) {
        ep0_put(9u);
        ep0_put(4u);
        ep0_put(i);
        ep0_put16(0u);
        ep0_put(0xFFu);
        ep0_put16(0u);
        ep0_put(0u);
    }
    /* Skip the 7-byte audio class endpoint preceding HID in cfg_hid. */
    ep0_put_bytes(cfg_hid + 7, sizeof(cfg_hid) - 7);
#else
    ep0_put16(ss ? UVC_CFG_SS_LEN : UVC_CFG_HS_LEN);
    ep0_put_bytes(cfg_head, sizeof(cfg_head));
    ep0_put(ss ? 62u : 250u);                        /* 496 mA @ 8 mA, 500 mA @ 2 mA */
    ep0_put_bytes(cfg_vc, sizeof(cfg_vc));
    ep0_put16(ss ? UVC_VS_SS_TOTAL : UVC_VS_HS_TOTAL);
    ep0_put_bytes(cfg_vs_head, sizeof(cfg_vs_head));
    ep0_put(ss ? UVC_FRAMES_NUM + 1u : UVC_FRAMES_NUM);
    ep0_put_bytes(cfg_yuy2_tail, sizeof(cfg_yuy2_tail));
    put_frames(1u, 0x05u);
    ep0_put_bytes(cfg_mjpeg, sizeof(cfg_mjpeg));
    put_frames(2u, 0x07u);
    ep0_put_bytes(cfg_bulk, sizeof(cfg_bulk));
    if (ss) {
        ep0_put_bytes(cfg_bulk_ss, sizeof(cfg_bulk_ss));
    } else {
        ep0_put16(0x0002u);
    }
    ep0_put_bytes(cfg_uac, sizeof(cfg_uac));
    if (ss) ep0_put_bytes(cfg_comp_82, sizeof(cfg_comp_82));
    ep0_put_bytes(cfg_hid, sizeof(cfg_hid));
#endif
    if (ss) ep0_put_bytes(cfg_comp_84, sizeof(cfg_comp_84));
}

__xdata uvc_state_t uvc_state;

uint16_t uvc_max_payload(void) {
    return usb_hid_is_superspeed() ? (uint16_t)UVC_MAX_PAYLOAD_SIZE : (uint16_t)UVC_MAX_PAYLOAD_SIZE_HS;
}

static void uvc_get_frame_dims(uint8_t fmt, uint8_t idx, uint16_t *w, uint16_t *h) {
    if (!uvc_frame(fmt, idx)) uvc_frame(fmt, 1u);
    *w = fr_w;
    *h = fr_h;
}

/* Listed interval of the current frame closest to ival (the default for 0); iv_lo / iv_hi =
 * fastest / slowest listed */
static __xdata uint32_t iv_lo, iv_hi;
static uint32_t uvc_snap_interval(uint32_t ival) {
    uint8_t n = rate_lists[fr_rl];
    uint32_t best = fr_ival(1u), best_err = 0xFFFFFFFFuL, v, err;
    iv_lo = 0xFFFFFFFFuL;
    iv_hi = 0uL;
    for (uint8_t k = 1u; k <= n; k++) {
        v = fr_ival(k);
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

/* Clamp a (format, frame, interval) request to something the active descriptors list; leaves
 * the frame in fr_* */
static void uvc_resolve(uint8_t *fmt, uint8_t *fidx, uint32_t *ival) {
    if (*fmt < 1u || *fmt > UVC_FORMATS) *fmt = 1u;
    if (!uvc_frame(*fmt, *fidx)) {
        *fidx = 1u;
        uvc_frame(*fmt, 1u);
    }
    *ival = uvc_snap_interval(*ival);
}

void uvc_fill_probe(__xdata uint8_t *buf, uint8_t req_code) {
    uint8_t fmt  = uvc_state.format_index;
    uint8_t fidx = uvc_state.frame_index;
    uint32_t ival = uvc_state.frame_interval;

    for (uint8_t i = 0; i < UVC_PROBE_LEN; i++) buf[i] = 0u;

    if (req_code == UVC_GET_DEF) {
        fmt  = 1u;
        fidx = 1u;
        ival = 0uL;
    }
    uvc_resolve(&fmt, &fidx, &ival);
    if (req_code == UVC_GET_MIN) ival = iv_lo;
    else if (req_code == UVC_GET_MAX) ival = iv_hi;

    buf[0] = 0x01; /* bmHint = dwFrameInterval */
    buf[2] = fmt;  /* bFormatIndex: 1 = YUY2, 2 = MJPEG */
    buf[3] = fidx;
    put_u32le(buf + 4, ival);
    put_u32le(buf + 18, fr_px << 1);
    put_u32le(buf + 22, (uint32_t)uvc_max_payload());
}

void uvc_apply_probe(const __xdata uint8_t *buf, uint8_t is_commit) {
    uint8_t fmt  = buf[2];
    uint8_t fidx = buf[3];
    uint32_t ival = get_u32le(buf + 4);
    uvc_resolve(&fmt, &fidx, &ival);

    uvc_state.format_index   = fmt;
    uvc_state.frame_index    = fidx;
    uvc_state.frame_interval = ival;
    uvc_state.max_frame_size = fr_px << 1;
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
