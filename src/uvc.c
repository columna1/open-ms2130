/* SPDX-License-Identifier: MIT */
#include "uvc.h"
#include "settings.h"
#include "dwc3.h"
#include "hw.h"
#include "video.h"
#include "hdmirx.h"
#include "nosig.h"
#include "audio.h"
#include "audio_clock.h"
#include "usb_hid.h"
#include "ms2130_regs.h"

/*
 * UVC 1.10 / UAC 1.0 USB Descriptors & VS_PROBE/VS_COMMIT stream state for open-ms213x.
 *
 * Exposes:
 *   IF 0:    UVC Video Control (Input Terminal 1 -> Processing Unit 3 -> Output Terminal 2)
 *   IF 1:    UVC Video Streaming (Bulk EP 0x83), format 1 = YUY2, format 2 = MJPEG, 14 sizes
 *              (stock's 11, 640x480 .. 1920x1080, then 640x360 / 384x216 / 320x240 for
 *              low-resolution grabbers such as HyperHDR) + 2560x1440 (MJPEG, and YUY2 at
 *              SuperSpeed). SuperSpeed: 60/50/30/20/10 fps (720p YUY2 also 120, 1440p
 *              30/25/20/15, in YUY2 also 60/50). High-Speed: MJPEG the same, YUY2 at the rates 480 Mbps carries.
 *   IF 2..3: UAC 1.0 Audio Control + Streaming (48 kHz 16-bit stereo, Isoch EP 0x82)
 *   IF 4:    HID Vendor interface (ms213x_flash / register access)
 */

/* dwClockFrequency: the clock of the time stamps in the payload headers. It is half the USB bus clock, so the probe
 * has the value for the mode (video_header_clock()) and this is the normal one: 125.33 MHz, measured 125.35 on an
 * MS2130. MS2130S: not measured, still the 48 MHz that were always here */
#ifdef BOARD_MS2130S
#define UVC_HEADER_CLOCK 0x00, 0x6C, 0xDC, 0x02
#else
#define UVC_HEADER_CLOCK 0x55, 0x6F, 0x78, 0x07
#endif

#define UVC_COMMON_VC_AND_VS_IF \
    /* IAD: Video Interface Collection (IF 0..1) (8 B) */ \
    8, 0x0B, 0, 2, 0x0E, 0x03, 0x00, 0, \
    /* IF 0: Video Control Interface (9 B) */ \
    9, 0x04, 0, 0, 0, 0x0E, 0x01, 0x00, 0, \
    /* CS_INTERFACE: VC_HEADER (13 B; wTotalLength = 13+8+12+9 = 42) */ \
    13, 0x24, 0x01, 0x10, 0x01, 42, 0, \
    UVC_HEADER_CLOCK, \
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
 * and 15 2560x1440 (MJPEG at both speeds, YUY2 at SuperSpeed only: 221 MB/s at 30 fps, 442 at 60).
 * Every size is a whole number of 16x8 MJPEG MCUs (480x270 isn't: 270 / 8 = 33.75).
 * The rate lists are the only per-speed difference. Any listed interval is honoured (see
 * video_compute_matched_timing), so the first (fastest) rate is the default.
 */
#ifdef BOARD_MS2130S
#define UVC_FORMATS 4u       /* + NV12 and RGB24, as stock */
#define UVC_FRAMES_MAX 20u
#else
#define UVC_FORMATS 2u
#define UVC_FRAMES_NUM 14u   /* + 2560x1440 (15) where listed */
#define UVC_FRAMES_MJPEG (UVC_FRAMES_NUM + 1u)
#define UVC_FRAMES_MAX UVC_FRAMES_MJPEG
#endif

#ifndef BOARD_MS2130S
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
 *   1440Y: the same in YUY2, and 60/50 with faster SDRAM and USB bus clocks (video_is_60)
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
#define RL_1440Y 41u
static const __code uint8_t rate_lists[] = {
    5, 60, 50, 30, 20, 10,          /* RL_5R */
    4, 30, 25, 20, 15,              /* RL_1440 */
    6, 120, 60, 50, 30, 20, 10,     /* RL_120 */
    2, 10, 5,                       /* RL_HS10 */
    2, 15, 8,                       /* RL_HS15 */
    2, 20, 10,                      /* RL_HS20 */
    3, 30, 20, 10,                  /* RL_HS30 */
    4, 50, 25, 20, 10,              /* RL_HS50 */
    4, 60, 30, 20, 10,              /* RL_HS60 */
    6, 60, 50, 30, 25, 20, 15       /* RL_1440Y */
};
/* High-Speed YUY2, bFrameIndex 1..14 (no 2560x1440: 221 MB/s at 30 fps) */
static const __code uint8_t hs_yuy2_rates[UVC_FRAMES_NUM] = {
    RL_HS10, RL_HS10, RL_HS15, RL_HS15, RL_HS15, RL_HS20, RL_HS20,
    RL_HS30, RL_HS50, RL_HS60, RL_HS60, RL_5R, RL_5R, RL_5R
};
#else
/*
 * MS2130S: everything the stock firmware lists (4 formats, 7 to 8 sizes, 25 to 240 fps), and in
 * YUY2 and MJPEG also this firmware's other sizes and its 20 and 10 fps.
 */
#define FRAME_SIZES 20u
static const __code uint16_t frame_size[FRAME_SIZES][2] = {
    {1920u, 1080u}, {1600u, 1200u}, {1360u, 768u}, {1280u, 1024u}, {1280u, 960u}, {1280u, 720u}, {1024u, 768u},
    { 800u,  600u}, { 720u,  576u}, { 720u, 480u}, { 640u,  480u}, {2560u, 1440u}, {3840u, 2160u}, {4096u, 2160u},
    {2560u, 1080u}, {1920u, 1200u}, {1280u, 800u}, {640u, 360u}, {384u, 216u}, {320u, 240u}
};
/* Rate lists as above. The default is 60 fps where listed, else the first */
#define RL_6     0u
#define RL_240   7u
#define RL_Y144 17u
#define RL_144  26u
#define RL_N120 33u
#define RL_4    39u
#define RL_3    44u
#define RL_2    48u
#define RL_HS50 51u
#define RL_HS25 57u
#define RL_HS30 61u
#define RL_HS20 65u
#define RL_HS15 68u
#define RL_HS10 71u
#define RL_N240 74u
static const __code uint8_t rate_lists[] = {
    6, 60, 50, 30, 25, 20, 10,                  /* RL_6 */
    9, 240, 144, 120, 60, 50, 30, 25, 20, 10,   /* RL_240 */
    8, 144, 120, 60, 50, 30, 25, 20, 10,        /* RL_Y144 */
    6, 144, 120, 60, 50, 30, 25,                /* RL_144 */
    5, 120, 60, 50, 30, 25,                     /* RL_N120 */
    4, 60, 50, 30, 25,                          /* RL_4 */
    3, 50, 30, 25,                              /* RL_3 */
    2, 30, 25,                                  /* RL_2 */
    5, 50, 30, 25, 20, 10,                      /* RL_HS50 */
    3, 25, 20, 10,                              /* RL_HS25 */
    3, 30, 20, 10,                              /* RL_HS30 */
    2, 20, 10,                                  /* RL_HS20 */
    2, 15, 8,                                   /* RL_HS15 */
    2, 10, 5,                                   /* RL_HS10 */
    7, 240, 144, 120, 60, 50, 30, 25            /* RL_N240 */
};
/* Per speed and format: the number of frames, then frame_size index and rate list of each */
static const __code uint8_t frames_ss_yuy2[] = { 19,
    0, RL_6, 1, RL_6, 2, RL_6, 3, RL_6, 4, RL_6, 5, RL_Y144, 6, RL_6, 7, RL_6, 8, RL_6, 9, RL_6, 10, RL_6,
    11, RL_3, 12, RL_2, 14, RL_6, 15, RL_6, 16, RL_6, 17, RL_6, 18, RL_6, 19, RL_6 };
static const __code uint8_t frames_ss_mjpeg[] = { 20,
    0, RL_240, 1, RL_6, 2, RL_6, 3, RL_6, 4, RL_6, 5, RL_240, 6, RL_6, 7, RL_6, 8, RL_6, 9, RL_6, 10, RL_6,
    11, RL_144, 12, RL_4, 13, RL_4, 14, RL_6, 15, RL_6, 16, RL_6, 17, RL_6, 18, RL_6, 19, RL_6 };
static const __code uint8_t frames_ss_nv12[] = { 7,
    0, RL_N120, 5, RL_N240, 8, RL_4, 9, RL_4, 10, RL_4, 11, RL_4, 12, RL_2 };
static const __code uint8_t frames_ss_rgb[] = { 6,
    0, RL_4, 5, RL_N120, 8, RL_4, 9, RL_4, 10, RL_4, 11, RL_2 };
static const __code uint8_t frames_hs_yuy2[] = { 15,
    0, RL_HS10, 1, RL_HS10, 2, RL_HS15, 3, RL_HS15, 4, RL_HS15, 5, RL_HS25, 6, RL_HS20, 7, RL_HS30, 8, RL_HS50,
    9, RL_6, 10, RL_6, 16, RL_HS15, 17, RL_6, 18, RL_6, 19, RL_6 };
static const __code uint8_t frames_hs_mjpeg[] = { 16,
    0, RL_6, 1, RL_6, 2, RL_6, 3, RL_6, 4, RL_6, 5, RL_6, 6, RL_6, 7, RL_6, 8, RL_6, 9, RL_6, 10, RL_6,
    15, RL_6, 16, RL_6, 17, RL_6, 18, RL_6, 19, RL_6 };
static const __code uint8_t frames_hs_nv12[] = { 4, 5, RL_2, 8, RL_4, 9, RL_4, 10, RL_4 };
static const __code uint8_t frames_hs_rgb[] = { 3, 8, RL_2, 9, RL_2, 10, RL_2 };
static const __code uint8_t * const __code frame_lists[2][4] = {
    { frames_hs_yuy2, frames_hs_mjpeg, frames_hs_nv12, frames_hs_rgb },
    { frames_ss_yuy2, frames_ss_mjpeg, frames_ss_nv12, frames_ss_rgb }
};
#endif

/* VS_COLORFORMAT (6 B; BT.709 primaries/transfer, BT.601 matrix = the CSC's output) */
#define UVC_VS_COLORFORMAT 6, 0x24, 0x0D, 1, 1, 4

/* VS_FORMAT_UNCOMPRESSED #1 (YUY2, 16bpp) (27 B), after bNumFrameDescriptors */
#define UVC_VS_FORMAT_YUY2_TAIL \
    'Y','U','Y','2', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71, \
    16, 1, 0, 0, 0, 0

#ifndef BOARD_MS2130S
/* MJPEG format #2 (11 B; 15 frames, same at both speeds) */
#define UVC_VS_FORMAT_MJPEG \
    11, 0x24, 0x06, 2, UVC_FRAMES_MJPEG, 0x01, 1, 0, 0, 0, 0
#endif

/* VS class-specific totals (wTotalLength of VS_INPUT_HEADER): header, YUY2 format + frames
 * + colour, MJPEG format + frames + colour */
#ifdef BOARD_MS2130S
#define UVC_VS_SS_TOTAL (17u + 3u * 27u + 11u + 4u * 6u + 930u + 1008u + 302u + 248u)  /* 2621 */
#define UVC_VS_HS_TOTAL (17u + 3u * 27u + 11u + 4u * 6u + 610u + 800u + 160u + 102u)  /* 1805 */
#else
#define UVC_VS_SS_TOTAL (15u + 27u + 698u + 6u + 11u + 686u + 6u)  /* 1449 */
#define UVC_VS_HS_TOTAL (15u + 27u + 540u + 6u + 11u + 686u + 6u)  /* 1291 */
#endif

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
    /* Standard AS Isochronous IN EP 0x82 (9 B; bInterval=4 -> 1 ms) */ \
    9, 0x05, 0x82, UAC_EP_SYNC, UAC_EP_LEN, 0x00, 4, 0, 0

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
    /* VS_INPUT_HEADER (13 B + 1 per format), up to wTotalLength */
    13 + UVC_FORMATS, 0x24, 0x01, UVC_FORMATS
};
#ifdef BOARD_MS2130S
static const __code uint8_t cfg_vs_head[] = {
    0x83, 0, 2, 0, 0, 0, 1, 0, 0, 0, 0   /* rest of VS_INPUT_HEADER */
};
static const __code uint8_t cfg_color[] = { UVC_VS_COLORFORMAT };
/* After bNumFrameDescriptors: GUID, bits per pixel, default frame 1 */
static const __code uint8_t cfg_raw_tail[3][22] = {
    { UVC_VS_FORMAT_YUY2_TAIL },
    { 'N','V','1','2', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71,
      12, 1, 0, 0, 0, 0 },
    { 0x7D, 0xEB, 0x36, 0xE4, 0x4F, 0x52, 0xCE, 0x11, 0x9F, 0x53, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70,
      24, 1, 0, 0, 0, 0 }
};
static const __code uint8_t cfg_mjpeg_tail[] = { 0x01, 1, 0, 0, 0, 0 };
#else
static const __code uint8_t cfg_vs_head[] = {
    0x83, 0, 2, 0, 0, 0, 1, 0, 0,   /* rest of VS_INPUT_HEADER */
    27, 0x24, 0x04, 1               /* VS_FORMAT_UNCOMPRESSED, up to bNumFrameDescriptors */
};
static const __code uint8_t cfg_yuy2_tail[] = { UVC_VS_FORMAT_YUY2_TAIL };
static const __code uint8_t cfg_mjpeg[] = { UVC_VS_COLORFORMAT, UVC_VS_FORMAT_MJPEG };
#endif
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
/* SuperSpeed Endpoint Companion for Isoch IN EP 0x82 (wBytesPerInterval) (6 B) */
static const __code uint8_t cfg_comp_82[] = { 6, 0x30, 0x00, 0x00, UAC_EP_LEN, 0x00 };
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
    const __code uint8_t *l;
    if ((uint8_t)(fmt - 1u) >= UVC_FORMATS) return 0u;
    l = frame_lists[usb_hid_is_superspeed() ? 1u : 0u][(uint8_t)(fmt - 1u)];
    if (i >= l[0]) return 0u;
    l += (uint8_t)(i << 1) + 1u;
    fr_rl = l[1];
    i = l[0];
    fr_w = frame_size[i][0];
    fr_h = frame_size[i][1];
#else
    if ((uint8_t)(fmt - 1u) >= UVC_FORMATS || i >= UVC_FRAMES_MJPEG) return 0u;
    if (fmt == 1u && !usb_hid_is_superspeed()) {
        if (i == UVC_FRAMES_NUM) return 0u;
        fr_rl = hs_yuy2_rates[i];
    } else if (i == UVC_FRAMES_NUM) {
        fr_rl = (fmt == 1u) ? RL_1440Y : RL_1440;
    } else {
        fr_rl = (fmt == 1u && fidx == 6u) ? RL_120 : RL_5R;
    }
    fr_w = (uint16_t)frame_size[i][0] << 4;
    fr_h = (uint16_t)frame_size[i][1] << 3;
#endif
    fr_px = (uint32_t)fr_w * fr_h;
    return 1u;
}

/* The k-th rate (1..n) of the current frame as a frame interval */
static uint32_t fr_ival(uint8_t k) {
    return 10000000uL / rate_lists[(uint8_t)(fr_rl + k)];
}

#ifdef BOARD_MS2130S
/* Bytes of a raw frame, or the most an MJPEG frame may take */
static uint32_t fr_bytes(uint8_t fmt) {
    if (fmt == 3u) return fr_px + (fr_px >> 1);
    if (fmt == 4u) return fr_px * 3uL;
    return fr_px << 1;
}

/* Bits per second at the k-th rate, at most what the field holds (1920x1080 at 240 fps doesn't fit) */
static uint32_t fr_bitrate(uint8_t fmt, uint8_t k) {
    uint32_t b = (fr_bytes(fmt) >> 5) * rate_lists[(uint8_t)(fr_rl + k)];   /* 256 bit/s units */
    return (b >= 0x01000000uL) ? 0xFFFFFFFFuL : b << 8;
}

/* 60 fps where listed, else the fastest: hosts that don't ask for a rate should not get 240 fps */
static uint32_t fr_default(void) {
    uint8_t n = rate_lists[fr_rl];
    for (uint8_t k = 1u; k <= n; k++) {
        if (rate_lists[(uint8_t)(fr_rl + k)] == 60u) return fr_ival(k);
    }
    return fr_ival(1u);
}
#else
#define fr_bytes(fmt)      (fr_px << 1)
#define fr_bitrate(fmt, k) (fr_px * 16uL * rate_lists[(uint8_t)(fr_rl + (k))])
#define fr_default()       fr_ival(1u)
#endif

/* VS_FRAME_UNCOMPRESSED (sub 0x05) / VS_FRAME_MJPEG (sub 0x07) for each listed size */
static void put_frames(uint8_t fmt, uint8_t sub) {
    for (uint8_t idx = 1u; idx <= UVC_FRAMES_MAX; idx++) {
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
        ep0_put32(fr_bitrate(fmt, n));               /* dwMinBitRate */
        ep0_put32(fr_bitrate(fmt, 1u));              /* dwMaxBitRate */
        ep0_put32(fr_bytes(fmt));                    /* dwMaxVideoFrameBufferSize */
        ep0_put32(fr_default());                     /* dwDefaultFrameInterval */
        ep0_put(n);
        for (uint8_t k = 1u; k <= n; k++) ep0_put32(fr_ival(k));
    }
}

/* The configuration descriptor for the link speed, into the EP0 data buffer */
void uvc_put_config(void) {
    uint8_t ss = usb_hid_is_superspeed();
    ep0_put(9u);
    ep0_put(0x02u);
    ep0_put16(ss ? UVC_CFG_SS_LEN : UVC_CFG_HS_LEN);
    ep0_put_bytes(cfg_head, sizeof(cfg_head));
    ep0_put(ss ? 62u : 250u);                        /* 496 mA @ 8 mA, 500 mA @ 2 mA */
    ep0_put_bytes(cfg_vc, sizeof(cfg_vc));
    ep0_put16(ss ? UVC_VS_SS_TOTAL : UVC_VS_HS_TOTAL);
    ep0_put_bytes(cfg_vs_head, sizeof(cfg_vs_head));
#ifdef BOARD_MS2130S
    for (uint8_t f = 1u; f <= UVC_FORMATS; f++) {
        uint8_t mjpeg = (f == 2u) ? 1u : 0u;
        if (f > 1u) ep0_put_bytes(cfg_color, sizeof(cfg_color));
        ep0_put(mjpeg ? 11u : 27u);
        ep0_put(0x24u);
        ep0_put(mjpeg ? 0x06u : 0x04u);              /* VS_FORMAT_MJPEG / _UNCOMPRESSED */
        ep0_put(f);
        ep0_put(frame_lists[ss ? 1u : 0u][(uint8_t)(f - 1u)][0]);
        if (mjpeg) ep0_put_bytes(cfg_mjpeg_tail, sizeof(cfg_mjpeg_tail));
        else ep0_put_bytes(cfg_raw_tail[(f == 1u) ? 0u : (uint8_t)(f - 2u)], 22u);
        put_frames(f, mjpeg ? 0x07u : 0x05u);
    }
#else
    ep0_put(ss ? UVC_FRAMES_MJPEG : UVC_FRAMES_NUM);
    ep0_put_bytes(cfg_yuy2_tail, sizeof(cfg_yuy2_tail));
    put_frames(1u, 0x05u);
    ep0_put_bytes(cfg_mjpeg, sizeof(cfg_mjpeg));
    put_frames(2u, 0x07u);
#endif
    ep0_put_bytes(cfg_bulk, sizeof(cfg_bulk));
    if (ss) {
        ep0_put_bytes(cfg_bulk_ss, sizeof(cfg_bulk_ss));
    } else {
        ep0_put16(0x0002u);
    }
    ep0_put_bytes(cfg_uac, sizeof(cfg_uac));
    if (ss) ep0_put_bytes(cfg_comp_82, sizeof(cfg_comp_82));
    ep0_put_bytes(cfg_hid, sizeof(cfg_hid));
    if (ss) ep0_put_bytes(cfg_comp_84, sizeof(cfg_comp_84));
}

/* uvc_state: the committed mode, for the stream and all its restarts (signal lost, watchdog). uvc_probe: what the host
 * negotiates. Only a commit changes the first one: after it, also before the stream starts, another program may still ask
 * for a format (VIDIOC_TRY_FMT) */
__xdata uvc_state_t uvc_state;
static __xdata uvc_state_t uvc_probe;

uint16_t uvc_max_payload(void) {
    return usb_hid_is_superspeed() ? (uint16_t)UVC_MAX_PAYLOAD_SIZE : (uint16_t)UVC_MAX_PAYLOAD_SIZE_HS;
}

/* Listed interval of the current frame closest to ival (the default for 0); iv_lo / iv_hi =
 * fastest / slowest listed */
static __xdata uint32_t iv_lo, iv_hi;
static uint32_t uvc_snap_interval(uint32_t ival) {
    uint8_t n = rate_lists[fr_rl];
    uint32_t best = fr_default(), best_err = 0xFFFFFFFFuL, v, err;
    iv_lo = fr_ival(1u);                     /* the lists are sorted, fastest first */
    iv_hi = fr_ival(n);
    if (ival == 0uL) return best;
    for (uint8_t k = 1u; k <= n; k++) {
        v = fr_ival(k);
        err = u32_abs_diff(v, ival);
        if (err < best_err) { best_err = err; best = v; }
    }
    return best;
}

/* The size of the stream's mode, in fr_w and fr_h */
static void uvc_cur_dims(void) {
    if (!uvc_frame(uvc_state.format_index, uvc_state.frame_index)) uvc_frame(uvc_state.format_index, 1u);
}

static __bit stream_active;
static __bit switch_to_nosig;
static __bit cut_frame_sent;    /* the payload of uvc_end_cut_frame() is on its way */
static __bit cut_frame_fid;     /* its frame ID, read before the flush in video_stream_stop() sets it to 0 */
static __bit cut_frame_zlp;     /* the empty packet before it is on its way */
static __bit cut_frame_skip;    /* after a stall: start again at once, the payload might not get through either */

/*
 * Processing Unit controls. Brightness and hue are signed (-128..127), contrast and saturation
 * unsigned (0..255); Backlight Compensation is the layout switch (VID_ASPECT_*: 0 stretch, 1 pillarbox /
 * letterbox, MS2130/MS2131 also 2 native).
 */
#define PU_BRIGHTNESS   0u
#define PU_CONTRAST     1u
#define PU_SATURATION   2u
#define PU_HUE          3u
#define PU_PILLARBOX    4u
#define PU_NUM          5u
static const __code struct { uint8_t cs, min_hi, min, max, def; } pu_info[PU_NUM] = {
    { UVC_PU_BRIGHTNESS,     0xFFu, 0x80u, 127u, 0u },
    { UVC_PU_CONTRAST,       0x00u, 0x00u, 255u, 128u },
    { UVC_PU_SATURATION,     0x00u, 0x00u, 255u, 128u },
    { UVC_PU_HUE,            0xFFu, 0x80u, 127u, 0u },
    { UVC_PU_BACKLIGHT_COMP, 0x00u, 0x00u, VID_ASPECT_MAX, VID_ASPECT_FIT }
};
static __xdata uint8_t  pu_val[PU_NUM];     /* current values, two's complement if signed */

/* Index of a control selector, PU_NUM = unknown */
static uint8_t pu_find(uint8_t cs) {
    uint8_t i;
    for (i = 0u; i < PU_NUM; i++) {
        if (pu_info[i].cs == cs) break;
    }
    return i;
}

uint8_t uvc_get_size_id(void) {
#ifdef BOARD_MS2130S
    /* The first 11 of frame_size[] have the MS2130's numbers, then 15 to 20. Its small sizes are 12 to 14 */
    uint8_t i;
    if (!uvc_frame(uvc_state.format_index, uvc_state.frame_index)) return 1u;
    for (i = 0u; i < FRAME_SIZES - 1u; i++) {
        if (frame_size[i][0] == fr_w && frame_size[i][1] == fr_h) break;
    }
    return (i < 11u) ? i + 1u : (i < 17u) ? i + 4u : i - 5u;
#else
    return uvc_state.frame_index;
#endif
}

/* Not a struct assignment: SDCC calls ___memcpy for one, which is larger and unknown to tools/stack_depth.py */
static void uvc_copy(__xdata uvc_state_t *to, const __xdata uvc_state_t *from) {
    to->format_index   = from->format_index;
    to->frame_index    = from->frame_index;
    to->frame_interval = from->frame_interval;
}

void uvc_init(void) {
    uvc_probe.format_index   = 1u;
    uvc_probe.frame_index    = 1u;
    uvc_probe.frame_interval = 0uL; /* uvc_resolve() makes it the default */
    uvc_copy(&uvc_state, &uvc_probe);
    stream_active            = 0u;
    switch_to_nosig          = 0u;
    for (uint8_t i = 0u; i < PU_NUM; i++) pu_val[i] = pu_info[i].def;
    nosig_init();
}

/* Clamp a mode to something the active descriptors list; leaves the frame in fr_* */
static void uvc_resolve(__xdata uvc_state_t *m) {
    if ((uint8_t)(m->format_index - 1u) >= UVC_FORMATS) m->format_index = 1u;
    if (!uvc_frame(m->format_index, m->frame_index)) {
        m->frame_index = 1u;
        uvc_frame(m->format_index, 1u);
    }
    m->frame_interval = uvc_snap_interval(m->frame_interval);
}

/* The data of a UVC or UAC control request. One buffer, which everything here works on directly: through a pointer it took
 * 150 B more */
__xdata uint8_t uvc_ctrl_buf[UVC_PROBE_LEN];
/* bFormatIndex (1 = YUY2, 2 = MJPEG, MS2130S also 3 = NV12, 4 = RGB24), bFrameIndex and dwFrameInterval of a probe / commit block */
#define PROBE_MODE ((__xdata uvc_state_t *)(uvc_ctrl_buf + 2))

void uvc_fill_probe(uint8_t req_code, uint8_t is_commit) {
    for (uint8_t i = 0; i < UVC_PROBE_LEN; i++) uvc_ctrl_buf[i] = 0u;

    if (req_code != UVC_GET_DEF) uvc_copy(PROBE_MODE, is_commit ? &uvc_state : &uvc_probe);     /* else 0: the default */
    uvc_resolve(PROBE_MODE);
    if (req_code == UVC_GET_MIN) PROBE_MODE->frame_interval = iv_lo;
    else if (req_code == UVC_GET_MAX) PROBE_MODE->frame_interval = iv_hi;

    uvc_ctrl_buf[0] = 0x01; /* bmHint = dwFrameInterval */
    LE32(uvc_ctrl_buf + 18) = fr_bytes(PROBE_MODE->format_index);
    LE32(uvc_ctrl_buf + 22) = uvc_max_payload();
#ifndef BOARD_MS2130S
    /* UVC 1.1: dwClockFrequency */
    LE32(uvc_ctrl_buf + 26) = video_header_clock(fr_w, PROBE_MODE->frame_interval, PROBE_MODE->format_index != 1u);
#endif
}

void uvc_apply_probe(uint8_t is_commit) {
    uvc_resolve(PROBE_MODE);
    uvc_copy(is_commit ? &uvc_state : &uvc_probe, PROBE_MODE);
}

/* --- UVC 1.10 Processing Unit (Unit ID 3: Brightness, Contrast, Hue, Saturation) --- */

uint8_t uvc_pu_known(uint8_t cs) {
    return pu_find(cs) < PU_NUM;
}

uint8_t uvc_pu_get(uint8_t cs, uint8_t req_code) {
    uint8_t i = pu_find(cs);
    uint8_t v, hi = 0u;

    if (i >= PU_NUM) return 0u;
    switch (req_code) {
        case UVC_GET_INFO:
            uvc_ctrl_buf[0] = 0x03u; /* GET + SET supported */
            return 1u;
        case UVC_GET_CUR:
            v = pu_val[i];
            if (v & 0x80u) hi = pu_info[i].min_hi;  /* sign extension */
            break;
        case UVC_GET_MIN:
            v = pu_info[i].min;
            hi = pu_info[i].min_hi;
            break;
        case UVC_GET_MAX:
            v = pu_info[i].max;
            break;
        case UVC_GET_RES:
            v = 1u;
            break;
        case UVC_GET_DEF:
            v = pu_info[i].def;
            /* the saved boot default, if any */
            if (i == PU_PILLARBOX && settings_get(SETTING_PILLARBOX) <= VID_ASPECT_MAX) v = settings_get(SETTING_PILLARBOX);
            break;
        default:
            return 0u;
    }
    uvc_ctrl_buf[0] = v;
    uvc_ctrl_buf[1] = hi;
    return 2u;
}

void uvc_pu_set(uint8_t cs) {
    uint8_t i = pu_find(cs);
    uint8_t v = uvc_ctrl_buf[0], hi = uvc_ctrl_buf[1];

    if (i == PU_PILLARBOX) {
        uvc_set_pillarbox(v | hi);
        return;
    }
    /* Clamp to the control's range */
    if (pu_info[i].min_hi) {
        if (hi & 0x80u) {
            if (hi != 0xFFu || v < 0x80u) v = 0x80u;
        } else if (hi || v > 127u) {
            v = 127u;
        }
    } else if (hi) {
        v = 255u;
    }
    pu_val[i] = v;
    video_set_bcsh((int8_t)pu_val[PU_BRIGHTNESS], pu_val[PU_CONTRAST], pu_val[PU_SATURATION], (int8_t)pu_val[PU_HUE]);
}

/* --- Live HDMI Hardware DMA <-> Pre-rendered "NO SIGNAL" / "OUT OF RANGE" Streamer --- */

/* Live video when HDMI is locked and the input can be shown at the committed mode; otherwise
 * the CPU-drawn screen, whose message this selects (applied at its next start). */
static uint8_t uvc_input_live(void) {
    uint8_t st;
    uvc_cur_dims();
    st = video_check_input(fr_w, fr_h, uvc_state.frame_interval, (uint8_t)(uvc_state.format_index - 1u));
    nosig_set_message((st == VID_IN_OOR_SIZE || st == VID_IN_OOR_BW)
                      ? NOSIG_MSG_OUT_OF_RANGE : NOSIG_MSG_NO_SIGNAL);
    return (st == VID_IN_LIVE || st == VID_IN_FITTED) ? 1u : 0u;
}

/* Start live hardware video, or with live = 0 the CPU-drawn screen. The screen doesn't need the SDRAM, so it
 * is also shown when the SDRAM clock didn't lock; the next input change or stream start tries that again. */
static void uvc_start_as(uint8_t live) {
    uint8_t fmt = (uint8_t)(uvc_state.format_index - 1u);   /* VID_FMT_* */
    uvc_cur_dims();
    if (live) {
        nosig_invalidate_sram();
        if (video_stream_start(fr_w, fr_h, uvc_state.frame_interval, fmt)) return;
    }
    nosig_stream_start(fr_w, fr_h, fmt, uvc_state.frame_interval);
}

/* Whichever uvc_input_live() picks */
static void uvc_start_path(void) {
    uvc_start_as(uvc_input_live());
}

/* Live video stopped in the middle of a frame. Without an end the host took the piece for a whole frame, or
 * joined it with the next one (cut MJPEG pictures). An empty payload with the error bit ends the frame and has
 * the host drop it; uvc_stream_on_xfer_complete() goes on from there. */
static void uvc_end_cut_frame(void) {
    if (cut_frame_skip) {
        switch_to_nosig = 0u;
        uvc_start_path();
        return;
    }
    video_pkt_flush_end();                  /* the CPU is about to write to the packetizer's memory */
    cut_frame_zlp = 1u;
    dwc3_ep_bulk_in_start(DWC3_DMA_VID_BUF0, 0u);   /* ends a payload that was cut, or the header is taken for its last bytes */
}

void uvc_put_header(uint16_t buf, uint8_t flags) {
    dwc3_mem_write32(buf, ((uint16_t)flags << 8) | UVC_HDR_LEN);
    dwc3_mem_write32(buf + 4u, 0uL);
    dwc3_mem_write32(buf + 8u, 0uL);
}

static void uvc_send_cut_header(void) {
    uvc_put_header(DWC3_DMA_VID_BUF0, UVC_HDR_EOH | UVC_HDR_ERR | UVC_HDR_EOF | (cut_frame_fid ? UVC_HDR_FID : 0u));
    cut_frame_sent = 1u;
    dwc3_ep_bulk_in_start(DWC3_DMA_VID_BUF0, UVC_HDR_LEN);
}

/* Live video ends: stop the 0xF120 DMA, end the cut frame, then start what uvc_input_live() picks (the CPU-drawn screen, or
 * live video again) at DEPENDXFER EPCMDCMPLT (uvc_on_ep7_cmd_complete) or right away if EP 7 is already
 * idle. audio = 1: the sound starts again too */
static void uvc_switch_path(uint8_t audio) {
    switch_to_nosig = 1u;
    cut_frame_sent = 0u;
    cut_frame_zlp = 0u;
    cut_frame_skip = audio ? 1u : 0u;
    cut_frame_fid = ((uint8_t)((uint16_t)dwc3_mem_read32(DWC3_DMA_VID_BUF0) >> 8) & UVC_HDR_FID) ? 1u : 0u;
    video_stream_stop();
    if (audio) audio_stream_stop();
    if (!dwc3_ep_bulk_in_is_ending()) uvc_end_cut_frame();
}

void uvc_stream_start(void) {
    if (stream_active) return;
    /* Committed without a probe, or the link speed changed the lists: resolve against them */
    uvc_resolve(&uvc_state);
#if CPU_X > 1u
    if (cpu_clock_fast()) audio_cpu_clock_changed();
#endif
    stream_active = 1u;
    switch_to_nosig = 0u;
#ifndef BOARD_MS2130S
    video_allow_60();
#endif
    /* Live HDMI uses the hardware pipeline; when unlocked or out of range, both YUY2 and MJPEG
     * stream the CPU-composed animated screen from DWC3 SRAM (see nosig.c). */
    uvc_start_path();
}

void uvc_stream_stop(void) {
    stream_active = 0u;
    switch_to_nosig = 0u;
    cut_frame_sent = 0u;
    cut_frame_zlp = 0u;
    nosig_stream_stop();
    video_stream_stop();
}

void uvc_stream_on_xfer_complete(void) {
    dwc3_ep_bulk_in_on_xfer_complete();
    if (!stream_active) return;
    if (cut_frame_zlp) {
        cut_frame_zlp = 0u;
        uvc_send_cut_header();
        return;
    }
    if (cut_frame_sent) {
        cut_frame_sent = 0u;
        switch_to_nosig = 0u;
        uvc_start_path();
        return;
    }
    if (nosig_is_active()) {
        if (nosig_on_xfer_complete()) {
            /* Clean EOF handover from the screen -> live HDMI hardware DMA (or the screen
             * again, with a new message) */
            uvc_start_path();
        }
    } else if (hdmirx_is_locked() && !switch_to_nosig) {
        /* Unexpected XFERCOMPLETE on infinite HW ring (e.g. ZLP race on live restart):
         * re-arm 0xF120 + EP 7 circular TRB ring immediately. */
        uvc_start_as(1u);
    }
}

/* Re-check the input (size, rate, fit setting) against the committed mode and switch between
 * live video, OUT OF RANGE and NO SIGNAL at a clean boundary when the answer changed. */
static __xdata uint8_t input_recheck;

static void uvc_input_recheck(void) {
    uint8_t live;
    if (!stream_active || switch_to_nosig) return;
    live = uvc_input_live();
    if (nosig_is_active()) {
        if (live || nosig_get_message() != nosig_shown_message()) {
            nosig_request_hdmi_handover();
        }
    } else if (!live && video_is_live()) {
        uvc_switch_path(0u);
    }
}

/* Deferred to the main loop (uvc_poll): callers include HID/UVC control requests, and
 * switching paths there would render the CPU screen, which polls USB, from inside the HID
 * handler (non-reentrant; the request's GET_REPORT then timed out). */
void uvc_on_input_changed(void) {
    input_recheck = 1u;
}

#ifdef BOARD_MS2130S
/*
 * With 2160p60 input the video and audio of a stream sometimes stand still together, up to an hour
 * apart, and stay so for up to 49 s if nothing is done. Both video TRBs are then full and owned by
 * the controller, the link is in U0 and USB time runs, but nothing is sent. Cause unknown. A link
 * recovery (DCTL.ULSTCHNGREQ) does not help; restarting video and audio does. So: note the state of
 * the controller after 0.4 s and restart the audio only, which the picture does not show; restart
 * both after 0.7 s, then every 5 s. The slowest mode sends a frame every 0.2 s.
 */
#define STALL_TICKS    4u
#define STALL_RESTART  7u
#define STALL_REPEAT  57u
static const __code uint16_t stall_regs[] = {
    DWC3_DSTS, DWC3_DSTS, DWC3_DCTL, 0xC118u /* GSTS */, 0xC164u /* GDBGLTSSM */, 0xC168u /* GDBGLNMCC */,
    0xC16Cu /* GDBGBMU */, 0xC178u, 0xC17Cu /* GDBGEPINFO */, DWC3_GEVNTCOUNT0 };
#define STALL_REGS  (sizeof(stall_regs) / sizeof(stall_regs[0]))
#define STALL_TRBS  12u            /* words from the video ring on (0xF830: two TRBs and the link) */
__xdata uint8_t  usb_dbg_stalls;        /* stalls seen */
__xdata uint8_t  usb_dbg_stall_len;     /* length of the last one, in 0.1 s (255 = longer) */
__xdata uint8_t  usb_dbg_stall_restarts;    /* video and audio; fewer than stalls: audio was enough */
__xdata uint32_t usb_dbg_stall_regs[STALL_REGS];         /* controller during the last one, see stall_regs */
__xdata uint32_t usb_dbg_stall_trbs[2u * STALL_TRBS];    /* video ring 0xF830.., audio ring 0xF860.. */
__xdata uint8_t  usb_dbg_stall_pkt[24];                  /* video packetizer 0xF720..0xF737 */
static __xdata uint8_t stall_moving, stall_still, stall_next;
static __xdata uint8_t stall_last[3];

/* The packetizer's state and fill levels change with every payload. One of them per main loop pass */
static void stall_watch(void) {
    static const __code uint8_t reg[3] = { 0x30u, 0x34u, 0x36u };
    static __xdata uint8_t i;
    uint8_t v;
    if (++i >= 3u) i = 0u;
    v = XREG(PKT_REG_BASE + reg[i]);
    if (v != stall_last[i]) {
        stall_last[i] = v;
        stall_moving = 1u;
    }
}

static void stall_note(void) {
    uint8_t i;
    for (i = 1u; i < STALL_REGS; i++) usb_dbg_stall_regs[i] = dwc3_reg_read(stall_regs[i]);
    for (i = 0u; i < 2u * STALL_TRBS; i++) usb_dbg_stall_trbs[i] = dwc3_mem_read32(DWC3_DMA_BULK_TRB + ((uint16_t)i << 2));
    for (i = 0u; i < sizeof(usb_dbg_stall_pkt); i++) usb_dbg_stall_pkt[i] = XREG(REG_VID_PKT_CTRL + i);
}

void uvc_stall_poll(void) {
    uint8_t moving = stall_moving;
    stall_moving = 0u;
    if (!stream_active || switch_to_nosig || nosig_is_active() || !video_is_live()) {
        stall_still = 0u;
        return;
    }
    if (moving) {
        if (stall_still >= STALL_TICKS) usb_dbg_stall_len = stall_still;
        stall_still = 0u;
        return;
    }
    if (stall_still != 0xFFu) stall_still++;
    if (stall_still == STALL_TICKS - 1u) {
        usb_dbg_stall_regs[0] = dwc3_reg_read(DWC3_DSTS);   /* 0.1 s before the rest: does USB time run? */
    } else if (stall_still == STALL_TICKS) {
        usb_dbg_stalls++;
        stall_next = STALL_RESTART;
        stall_note();
        audio_stream_stop();        /* the next XferNotReady starts it again */
    } else if (stall_still == stall_next) {
        usb_dbg_stall_restarts++;
        usb_dbg_stall_len = stall_still;
        if (stall_next == STALL_REPEAT) stall_still = STALL_RESTART;
        else stall_next = STALL_REPEAT;
        uvc_on_video_stall();
    }
}
#endif

void uvc_poll(void) {
#ifdef BOARD_MS2130S
    stall_watch();
    if (input_recheck && !switch_to_nosig) {
        input_recheck = 0u;
        if (video_aspect_changed()) uvc_switch_path(0u);     /* starts the picture again; the sound goes on */
    }
#else
    if (!input_recheck) return;
    input_recheck = 0u;
    uvc_input_recheck();
#endif
}

void uvc_on_hdmi_locked(void) {
    uvc_input_recheck();
}

void uvc_on_hdmi_unlocked(void) {
    if (!stream_active) return;
    if (!nosig_is_active()) {
        uvc_switch_path(0u);
    } else {
        uvc_input_recheck();   /* OUT OF RANGE -> NO SIGNAL */
    }
}

void uvc_on_ep7_cmd_complete(void) {
    if (switch_to_nosig && stream_active) uvc_end_cut_frame();
}

void uvc_on_video_stall(void) {
    if (!stream_active || nosig_is_active()) return;
    /* Cleanly tear down stalled 0xF120 + EP7 transfer and re-arm on EPCMDCMPLT;
     * also re-arm Isoch EP 5 since a 0xF120 packetizer stall can stall 0xF100 too. */
    uvc_switch_path(1u);
}

uint8_t uvc_is_streaming(void) {
    return stream_active;
}

uint8_t uvc_get_pillarbox(void) {
    return pu_val[PU_PILLARBOX];
}

void uvc_set_pillarbox(uint8_t mode) {
    if (mode > VID_ASPECT_MAX) mode = VID_ASPECT_FIT;     /* any other nonzero value, as before */
    pu_val[PU_PILLARBOX] = mode;
    video_set_pillarbox(mode);
#ifdef BOARD_MS2130S
    uvc_on_input_changed();     /* the other video driver does it itself */
#endif
}
