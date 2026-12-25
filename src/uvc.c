/* SPDX-License-Identifier: MIT */
#include "uvc.h"
#include "settings.h"
#include "dwc3.h"
#include "video.h"
#include "hdmirx.h"
#include "nosig.h"
#include "audio.h"
#include "usb_hid.h"
#include "ms2130_regs.h"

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
#define UVC_FORMATS 4u       /* + NV12 and RGB24, as stock */
#else
#define UVC_FORMATS 2u
#define UVC_FRAMES_NUM 14u   /* + 2560x1440 (15) where listed */
#define UVC_FRAMES_MJPEG (UVC_FRAMES_NUM + 1u)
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
    RL_HS30, RL_HS50, RL_HS60, RL_HS60, RL_5R, RL_5R, RL_5R
};
#else
/*
 * MS2130S: everything the stock firmware lists (4 formats, 7 to 8 sizes, 25 to 240 fps), and in
 * YUY2 and MJPEG also this firmware's other sizes and its 20 and 10 fps.
 */
static const __code uint16_t frame_size[14][2] = {
    {1920u, 1080u}, {1600u, 1200u}, {1360u, 768u}, {1280u, 1024u}, {1280u, 960u}, {1280u, 720u}, {1024u, 768u},
    { 800u,  600u}, { 720u,  576u}, { 720u, 480u}, { 640u,  480u}, {2560u, 1440u}, {3840u, 2160u}, {4096u, 2160u}
};
/* Rate lists as above. The default is 60 fps where listed, else the first */
#define RL_6     0u
#define RL_240   7u
#define RL_120  17u
#define RL_144  25u
#define RL_N120 32u
#define RL_4    38u
#define RL_3    43u
#define RL_2    47u
#define RL_HS50 50u
#define RL_HS25 56u
#define RL_HS30 60u
#define RL_HS20 64u
#define RL_HS15 67u
#define RL_HS10 70u
static const __code uint8_t rate_lists[] = {
    6, 60, 50, 30, 25, 20, 10,                  /* RL_6 */
    9, 240, 144, 120, 60, 50, 30, 25, 20, 10,   /* RL_240 */
    7, 120, 60, 50, 30, 25, 20, 10,             /* RL_120 */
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
    2, 10, 5                                    /* RL_HS10 */
};
/* Per speed and format: the number of frames, then frame_size index and rate list of each */
static const __code uint8_t frames_ss_yuy2[] = { 13,
    0, RL_6, 1, RL_6, 2, RL_6, 3, RL_6, 4, RL_6, 5, RL_120, 6, RL_6, 7, RL_6, 8, RL_6, 9, RL_6, 10, RL_6,
    11, RL_3, 12, RL_2 };
static const __code uint8_t frames_ss_mjpeg[] = { 14,
    0, RL_240, 1, RL_6, 2, RL_6, 3, RL_6, 4, RL_6, 5, RL_240, 6, RL_6, 7, RL_6, 8, RL_6, 9, RL_6, 10, RL_6,
    11, RL_144, 12, RL_4, 13, RL_4 };
static const __code uint8_t frames_ss_nv12[] = { 7,
    0, RL_N120, 5, RL_4, 8, RL_4, 9, RL_4, 10, RL_4, 11, RL_4, 12, RL_2 };
static const __code uint8_t frames_ss_rgb[] = { 6,
    0, RL_4, 5, RL_N120, 8, RL_4, 9, RL_4, 10, RL_4, 11, RL_2 };
static const __code uint8_t frames_hs_yuy2[] = { 11,
    0, RL_HS10, 1, RL_HS10, 2, RL_HS15, 3, RL_HS15, 4, RL_HS15, 5, RL_HS25, 6, RL_HS20, 7, RL_HS30, 8, RL_HS50,
    9, RL_6, 10, RL_6 };
static const __code uint8_t frames_hs_mjpeg[] = { 11,
    0, RL_6, 1, RL_6, 2, RL_6, 3, RL_6, 4, RL_6, 5, RL_6, 6, RL_6, 7, RL_6, 8, RL_6, 9, RL_6, 10, RL_6 };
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
#define UVC_VS_SS_TOTAL (17u + 3u * 27u + 11u + 4u * 6u + 626u + 708u + 290u + 248u)  /* 2005 */
#define UVC_VS_HS_TOTAL (17u + 3u * 27u + 11u + 4u * 6u + 426u + 550u + 160u + 102u)  /* 1371 */
#else
#define UVC_VS_SS_TOTAL (15u + 27u + 690u + 6u + 11u + 686u + 6u)  /* 1441 */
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
    if ((uint8_t)(fmt - 1u) >= 2u || i >= UVC_FRAMES_NUM + 1u) return 0u;
    if (fmt == 1u && !usb_hid_is_superspeed()) {
        if (i == UVC_FRAMES_NUM) return 0u;
        fr_rl = hs_yuy2_rates[i];
    } else if (i == UVC_FRAMES_NUM) {
        fr_rl = RL_1440;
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
    for (uint8_t idx = 1u; idx <= 15u; idx++) {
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
    uint32_t best = fr_default(), best_err = 0xFFFFFFFFuL, v, err;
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

static void uvc_cur_dims(uint16_t *w, uint16_t *h) {
    uvc_get_frame_dims(uvc_state.format_index, uvc_state.frame_index, w, h);
}

static __xdata uint8_t  stream_active;
static __xdata uint8_t  switch_to_nosig;

/*
 * Processing Unit controls. Brightness and hue are signed (-128..127), contrast and saturation
 * unsigned (0..255); Backlight Compensation is the pillarbox switch (0..1).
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
    { UVC_PU_BACKLIGHT_COMP, 0x00u, 0x00u, 1u,   1u }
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
    /* The first 11 of frame_size[] have the MS2130's numbers */
    uint8_t i;
    if (!uvc_frame(uvc_state.format_index, uvc_state.frame_index)) return 1u;
    for (i = 0u; i < 11u; i++) {
        if (frame_size[i][0] == fr_w && frame_size[i][1] == fr_h) return i + 1u;
    }
    return (fr_w == 2560u) ? 15u : (fr_w == 3840u) ? 16u : 17u;
#else
    return uvc_state.frame_index;
#endif
}

void uvc_init(void) {
    uvc_state.format_index   = 1u;
    uvc_state.frame_index    = 1u;
    uvc_state.frame_interval = 0uL; /* set from the descriptor by the first probe/commit */
    uvc_state.max_frame_size = UVC_FRAME_1080P_SIZE;
    uvc_state.committed      = 0u;
    stream_active            = 0u;
    switch_to_nosig          = 0u;
    for (uint8_t i = 0u; i < PU_NUM; i++) pu_val[i] = pu_info[i].def;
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
    buf[2] = fmt;  /* bFormatIndex: 1 = YUY2, 2 = MJPEG, MS2130S also 3 = NV12, 4 = RGB24 */
    buf[3] = fidx;
    LE32(buf + 4) = ival;
    LE32(buf + 18) = fr_bytes(fmt);
    LE32(buf + 22) = uvc_max_payload();
}

void uvc_apply_probe(const __xdata uint8_t *buf, uint8_t is_commit) {
    uint8_t fmt  = buf[2];
    uint8_t fidx = buf[3];
    uint32_t ival = LE32(buf + 4);
    uvc_resolve(&fmt, &fidx, &ival);

    uvc_state.format_index   = fmt;
    uvc_state.frame_index    = fidx;
    uvc_state.frame_interval = ival;
    uvc_state.max_frame_size = fr_bytes(fmt);
    if (is_commit) {
        uvc_state.committed = 1u;
    }
}

/* --- UVC 1.10 Processing Unit (Unit ID 3: Brightness, Contrast, Hue, Saturation) --- */

uint8_t uvc_pu_known(uint8_t cs) {
    return pu_find(cs) < PU_NUM;
}

uint8_t uvc_pu_get(uint8_t cs, uint8_t req_code, __xdata uint8_t *buf) {
    uint8_t i = pu_find(cs);
    uint8_t v, hi = 0u;

    if (i >= PU_NUM) return 0u;
    switch (req_code) {
        case UVC_GET_INFO:
            buf[0] = 0x03u; /* GET + SET supported */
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
            if (i == PU_PILLARBOX && settings_get(SETTING_PILLARBOX) == 0u) v = 0u;
            break;
        default:
            return 0u;
    }
    buf[0] = v;
    buf[1] = hi;
    return 2u;
}

void uvc_pu_set(uint8_t cs, const __xdata uint8_t *buf) {
    uint8_t i = pu_find(cs);
    uint8_t v = buf[0], hi = buf[1];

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
    uint16_t w, h;
    uint8_t st;
    uvc_cur_dims(&w, &h);
    st = video_check_input(w, h, uvc_state.frame_interval, (uint8_t)(uvc_state.format_index - 1u));
    nosig_set_message((st == VID_IN_OOR_SIZE || st == VID_IN_OOR_BW)
                      ? NOSIG_MSG_OUT_OF_RANGE : NOSIG_MSG_NO_SIGNAL);
    return (st == VID_IN_LIVE || st == VID_IN_FITTED) ? 1u : 0u;
}

/* Start live hardware video, or with live = 0 the CPU-drawn screen. The screen doesn't need the SDRAM, so it
 * is also shown when the SDRAM clock didn't lock; the next input change or stream start tries that again. */
static void uvc_start_as(uint8_t live) {
    uint16_t w, h;
    uint8_t fmt = (uint8_t)(uvc_state.format_index - 1u);   /* VID_FMT_* */
    uvc_cur_dims(&w, &h);
    if (live) {
        nosig_invalidate_sram();
        if (video_stream_start(w, h, uvc_state.frame_interval, fmt)) return;
    }
    nosig_stream_start(w, h, fmt, uvc_state.frame_interval);
}

/* Whichever uvc_input_live() picks */
static void uvc_start_path(void) {
    uvc_start_as(uvc_input_live());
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
    dwc3_ep_bulk_in_on_xfer_complete();
    if (!stream_active) return;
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
#ifdef BOARD_MS2130S
static __xdata uint8_t aspect_recheck;
#endif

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
__xdata uint8_t  usb_dbg_stalls = 0u;        /* stalls seen */
__xdata uint8_t  usb_dbg_stall_len = 0u;     /* length of the last one, in 0.1 s (255 = longer) */
__xdata uint8_t  usb_dbg_stall_restarts = 0u;    /* video and audio; fewer than stalls: audio was enough */
__xdata uint32_t usb_dbg_stall_regs[STALL_REGS];         /* controller during the last one, see stall_regs */
__xdata uint32_t usb_dbg_stall_trbs[2u * STALL_TRBS];    /* video ring 0xF830.., audio ring 0xF860.. */
__xdata uint8_t  usb_dbg_stall_pkt[24];                  /* video packetizer 0xF720..0xF737 */
static __xdata uint8_t stall_moving = 0u, stall_still = 0u, stall_next;
static __xdata uint8_t stall_last[3];

/* The packetizer's state and fill levels change with every payload. One of them per main loop pass */
static void stall_watch(void) {
    static const __code uint8_t reg[3] = { 0x30u, 0x34u, 0x36u };
    static __xdata uint8_t i = 0u;
    uint8_t v;
    if (++i >= 3u) i = 0u;
    v = XREG(0xF700u + reg[i]);
    if (v != stall_last[i]) {
        stall_last[i] = v;
        stall_moving = 1u;
    }
}

static void stall_note(void) {
    uint8_t i;
    for (i = 1u; i < STALL_REGS; i++) usb_dbg_stall_regs[i] = dwc3_reg_read(stall_regs[i]);
    for (i = 0u; i < 2u * STALL_TRBS; i++) usb_dbg_stall_trbs[i] = dwc3_mem_read32(DWC3_DMA_BULK_TRB + ((uint16_t)i << 2));
    for (i = 0u; i < sizeof(usb_dbg_stall_pkt); i++) usb_dbg_stall_pkt[i] = XREG(0xF720u + i);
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
    if (aspect_recheck && !switch_to_nosig) {
        aspect_recheck = 0u;
        if (video_aspect_changed()) uvc_switch_to_screen();     /* starts the picture again; the sound goes on */
    }
#endif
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
    return pu_val[PU_PILLARBOX];
}

void uvc_set_pillarbox(uint8_t enabled) {
    enabled = enabled ? 1u : 0u;
    pu_val[PU_PILLARBOX] = enabled;
    video_set_pillarbox(enabled);
#ifdef BOARD_MS2130S
    aspect_recheck = 1u;        /* not here: this runs in a control request */
#endif
}
