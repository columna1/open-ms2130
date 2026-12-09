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
 *   IF 1:    UVC Video Streaming (Bulk EP 0x83), format 1 = YUY2, format 2 = MJPEG
 *              SuperSpeed: YUY2 1920x1080 @ 60/50/30, 1280x720 @ 120/60/50/30,
 *                          1024x768 and 640x480 @ 60/30; MJPEG at the same sizes (no 120)
 *              High-Speed: YUY2 640x480 @ 60/30 only (its frame index 1 is the internal
 *                          frame 4), MJPEG as SuperSpeed. 480 Mbps can't carry more YUY2.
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

/* VS_INPUT_HEADER (15 B; 2 formats: YUY2 + MJPEG). wTotalLength: SS 15+181+161 = 357, HS 15+67+161 = 243 */
#define UVC_VS_INPUT_HEADER(total) \
    15, 0x24, 0x01, 2, (total) & 0xFF, (total) >> 8, 0x83, 0, 2, 0, 0, 0, 1, 0, 0

/* VS_FORMAT_UNCOMPRESSED #1 (YUY2, 16bpp, nframes frames) (27 B) */
#define UVC_VS_FORMAT_YUY2(nframes) \
    27, 0x24, 0x04, 1, nframes, \
    'Y','U','Y','2', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71, \
    16, 1, 0, 0, 0, 0

/* 640x480 @ 60/30 fps frame descriptor body after bFrameIndex (shared by YUY2 SS #4, YUY2 HS #1) */
#define UVC_FRAME_640_BODY \
    0x00, \
    0x80, 0x02, 0xE0, 0x01, /* 640 x 480 */ \
    0x00, 0x00, 0xCA, 0x08, /* dwMinBitRate = 147,456,000 */ \
    0x00, 0x00, 0x94, 0x11, /* dwMaxBitRate = 294,912,000 */ \
    0x00, 0x60, 0x09, 0x00, /* dwMaxVideoFrameBufferSize = 614,400 */ \
    0x0A, 0x8B, 0x02, 0x00, /* dwDefaultFrameInterval = 166,666 (60 fps) */ \
    2,                      /* 2 discrete intervals */ \
    0x0A, 0x8B, 0x02, 0x00, /* 60 fps */ \
    0x15, 0x16, 0x05, 0x00  /* 30 fps */

/* SuperSpeed YUY2 frames 1..4 + COLORFORMAT (175 + 6 B) */
#define UVC_VS_YUY2_FRAMES_SS \
    /* CS_INTERFACE: VS_FRAME_UNCOMPRESSED #1: 1920x1080 @ 60/50/30 fps (38 B) */ \
    38, 0x24, 0x05, 1, 0x00, \
    0x80, 0x07, 0x38, 0x04, /* 1920 x 1080 */ \
    0x00, 0x80, 0x53, 0x3B, /* dwMinBitRate = 995,328,000 */ \
    0x00, 0x00, 0xA7, 0x76, /* dwMaxBitRate = 1,990,656,000 */ \
    0x00, 0x48, 0x3F, 0x00, /* dwMaxVideoFrameBufferSize = 4,147,200 */ \
    0x0A, 0x8B, 0x02, 0x00, /* dwDefaultFrameInterval = 166,666 (60 fps) */ \
    3,                      /* 3 discrete intervals */ \
    0x0A, 0x8B, 0x02, 0x00, /* 60 fps */ \
    0x40, 0x0D, 0x03, 0x00, /* 50 fps */ \
    0x15, 0x16, 0x05, 0x00, /* 30 fps */ \
    /* CS_INTERFACE: VS_FRAME_UNCOMPRESSED #2: 1280x720 @ 120/60/50/30 fps (42 B) */ \
    42, 0x24, 0x05, 2, 0x00, \
    0x00, 0x05, 0xD0, 0x02, /* 1280 x 720 */ \
    0x00, 0x00, 0x5E, 0x1A, /* dwMinBitRate = 442,368,000 */ \
    0x00, 0x00, 0x78, 0x69, /* dwMaxBitRate = 1,769,472,000 */ \
    0x00, 0x20, 0x1C, 0x00, /* dwMaxVideoFrameBufferSize = 1,843,200 */ \
    0x85, 0x45, 0x01, 0x00, /* dwDefaultFrameInterval = 83,333 (120 fps) */ \
    4,                      /* 4 discrete intervals */ \
    0x85, 0x45, 0x01, 0x00, /* 120 fps */ \
    0x0A, 0x8B, 0x02, 0x00, /* 60 fps */ \
    0x40, 0x0D, 0x03, 0x00, /* 50 fps */ \
    0x15, 0x16, 0x05, 0x00, /* 30 fps */ \
    /* CS_INTERFACE: VS_FRAME_UNCOMPRESSED #3: 1024x768 @ 60/30 fps (native 4:3) (34 B) */ \
    34, 0x24, 0x05, 3, 0x00, \
    0x00, 0x04, 0x00, 0x03, /* 1024 x 768 */ \
    0x00, 0x00, 0x80, 0x16, /* dwMinBitRate = 377,487,360 */ \
    0x00, 0x00, 0x00, 0x2D, /* dwMaxBitRate = 754,974,720 */ \
    0x00, 0x00, 0x18, 0x00, /* dwMaxVideoFrameBufferSize = 1,572,864 */ \
    0x0A, 0x8B, 0x02, 0x00, /* dwDefaultFrameInterval = 166,666 (60 fps) */ \
    2,                      /* 2 discrete intervals */ \
    0x0A, 0x8B, 0x02, 0x00, /* 60 fps */ \
    0x15, 0x16, 0x05, 0x00, /* 30 fps */ \
    /* CS_INTERFACE: VS_FRAME_UNCOMPRESSED #4: 640x480 @ 60/30 fps (native 4:3) (34 B) */ \
    34, 0x24, 0x05, 4, UVC_FRAME_640_BODY, \
    /* CS_INTERFACE: VS_COLORFORMAT (6 B; BT.709 primaries/transfer, BT.601 matrix = the CSC's output) */ \
    6, 0x24, 0x0D, 1, 1, 4

/* High-Speed YUY2: 640x480 @ 60/30 only (34 + 6 B). 37 MB/s fits 480 Mbps bulk; stock offers the same */
#define UVC_VS_YUY2_FRAMES_HS \
    34, 0x24, 0x05, 1, UVC_FRAME_640_BODY, \
    6, 0x24, 0x0D, 1, 1, 4

/* MJPEG format + frames 1..4 + COLORFORMAT (161 B), same at both speeds */
#define UVC_VS_MJPEG \
    /* CS_INTERFACE: VS_FORMAT_MJPEG #2 (4 frames) (11 B) */ \
    11, 0x24, 0x06, 2, 4, 0x01, 1, 0, 0, 0, 0, \
    /* CS_INTERFACE: VS_FRAME_MJPEG #1: 1920x1080 @ 60/50/30 fps (38 B) */ \
    38, 0x24, 0x07, 1, 0x00, \
    0x80, 0x07, 0x38, 0x04, /* 1920 x 1080 */ \
    0x00, 0x80, 0x53, 0x3B, /* dwMinBitRate */ \
    0x00, 0x00, 0xA7, 0x76, /* dwMaxBitRate */ \
    0x00, 0x48, 0x3F, 0x00, /* dwMaxVideoFrameBufferSize = 4,147,200 */ \
    0x0A, 0x8B, 0x02, 0x00, /* dwDefaultFrameInterval = 166,666 (60 fps) */ \
    3,                      /* 3 discrete intervals */ \
    0x0A, 0x8B, 0x02, 0x00, /* 60 fps */ \
    0x40, 0x0D, 0x03, 0x00, /* 50 fps */ \
    0x15, 0x16, 0x05, 0x00, /* 30 fps */ \
    /* CS_INTERFACE: VS_FRAME_MJPEG #2: 1280x720 @ 60/50/30 fps (38 B) */ \
    38, 0x24, 0x07, 2, 0x00, \
    0x00, 0x05, 0xD0, 0x02, /* 1280 x 720 */ \
    0x00, 0x00, 0x5E, 0x1A, /* dwMinBitRate */ \
    0x00, 0x00, 0xBC, 0x34, /* dwMaxBitRate */ \
    0x00, 0x20, 0x1C, 0x00, /* dwMaxVideoFrameBufferSize = 1,843,200 */ \
    0x0A, 0x8B, 0x02, 0x00, /* dwDefaultFrameInterval = 166,666 (60 fps) */ \
    3,                      /* 3 discrete intervals */ \
    0x0A, 0x8B, 0x02, 0x00, /* 60 fps */ \
    0x40, 0x0D, 0x03, 0x00, /* 50 fps */ \
    0x15, 0x16, 0x05, 0x00, /* 30 fps */ \
    /* CS_INTERFACE: VS_FRAME_MJPEG #3: 1024x768 @ 60/30 fps (34 B) */ \
    34, 0x24, 0x07, 3, 0x00, \
    0x00, 0x04, 0x00, 0x03, /* 1024 x 768 */ \
    0x00, 0x00, 0x80, 0x16, /* dwMinBitRate */ \
    0x00, 0x00, 0x00, 0x2D, /* dwMaxBitRate */ \
    0x00, 0x00, 0x18, 0x00, /* dwMaxVideoFrameBufferSize = 1,572,864 */ \
    0x0A, 0x8B, 0x02, 0x00, /* dwDefaultFrameInterval = 166,666 (60 fps) */ \
    2,                      /* 2 discrete intervals */ \
    0x0A, 0x8B, 0x02, 0x00, /* 60 fps */ \
    0x15, 0x16, 0x05, 0x00, /* 30 fps */ \
    /* CS_INTERFACE: VS_FRAME_MJPEG #4: 640x480 @ 60/30 fps (34 B) */ \
    34, 0x24, 0x07, 4, 0x00, \
    0x80, 0x02, 0xE0, 0x01, /* 640 x 480 */ \
    0x00, 0x00, 0xCA, 0x08, /* dwMinBitRate */ \
    0x00, 0x00, 0x94, 0x11, /* dwMaxBitRate */ \
    0x00, 0x60, 0x09, 0x00, /* dwMaxVideoFrameBufferSize = 614,400 */ \
    0x0A, 0x8B, 0x02, 0x00, /* dwDefaultFrameInterval = 166,666 (60 fps) */ \
    2,                      /* 2 discrete intervals */ \
    0x0A, 0x8B, 0x02, 0x00, /* 60 fps */ \
    0x15, 0x16, 0x05, 0x00, /* 30 fps */ \
    /* CS_INTERFACE: VS_COLORFORMAT (6 B; BT.709 primaries/transfer, BT.601 matrix = the CSC's output) */ \
    6, 0x24, 0x0D, 1, 1, 4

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

const __code uint8_t uvc_desc_config_ss[UVC_CFG_SS_LEN] = {
    /* Configuration Descriptor (9 B; wTotalLength=UVC_CFG_SS_LEN, 5 IFs, 496mA @ 8mA/unit) */
    9, 0x02, UVC_CFG_SS_LEN & 0xFF, UVC_CFG_SS_LEN >> 8, 5, 1, 0, 0x80, 62,
    UVC_COMMON_VC_AND_VS_IF,
    UVC_VS_INPUT_HEADER(357),
    UVC_VS_FORMAT_YUY2(4),
    UVC_VS_YUY2_FRAMES_SS,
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

const __code uint8_t uvc_desc_config_hs[UVC_CFG_HS_LEN] = {
    /* Configuration Descriptor (9 B; wTotalLength=UVC_CFG_HS_LEN, 5 IFs, 500mA @ 2mA/unit) */
    9, 0x02, UVC_CFG_HS_LEN & 0xFF, UVC_CFG_HS_LEN >> 8, 5, 1, 0, 0x80, 250,
    UVC_COMMON_VC_AND_VS_IF,
    UVC_VS_INPUT_HEADER(243),
    UVC_VS_FORMAT_YUY2(1),
    UVC_VS_YUY2_FRAMES_HS,
    UVC_VS_MJPEG,
    /* Bulk IN EP 0x83 (512 B) (7 B) */
    7, 0x05, 0x83, 0x02, 0x00, 0x02, 0x00,
    UAC_COMMON_AC_AND_AS_HEAD,
    UAC_CS_EP_AND_HID_IF4
};

__xdata uvc_state_t uvc_state;

/*
 * uvc_state.frame_index is the internal frame number (1 = 1080p, 2 = 720p, 3 = 1024x768,
 * 4 = 640x480) for both formats. At High-Speed the YUY2 format only has 640x480, as its
 * frame index 1 on the wire: hs_yuy2() maps between the two.
 */
static uint8_t hs_yuy2(uint8_t fmt) {
    return (fmt == 1u && !usb_hid_is_superspeed()) ? 1u : 0u;
}

uint16_t uvc_max_payload(void) {
    return usb_hid_is_superspeed() ? (uint16_t)UVC_MAX_PAYLOAD_SIZE : (uint16_t)UVC_MAX_PAYLOAD_SIZE_HS;
}

static uint32_t frame_size_for_idx(uint8_t idx) {
    if (idx == 2u) return UVC_FRAME_720P_SIZE;
    if (idx == 3u) return UVC_FRAME_1024_SIZE;
    if (idx == 4u) return UVC_FRAME_640_SIZE;
    return UVC_FRAME_1080P_SIZE;
}

static void uvc_get_frame_dims(uint8_t idx, uint16_t *w, uint16_t *h) {
    if (idx == 2u)      { *w = 1280u; *h = 720u; }
    else if (idx == 3u) { *w = 1024u; *h = 768u; }
    else if (idx == 4u) { *w = 640u;  *h = 480u; }
    else                { *w = 1920u; *h = 1080u; }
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
    uvc_state.frame_interval = UVC_IVAL_60FPS;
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

void uvc_fill_probe(__xdata uint8_t *buf, uint8_t req_code) {
    uint8_t fmt  = uvc_state.format_index;
    uint8_t fidx = uvc_state.frame_index;
    uint32_t ival = uvc_state.frame_interval;

    for (uint8_t i = 0; i < UVC_PROBE_LEN; i++) buf[i] = 0u;

    if (hs_yuy2(fmt)) fidx = 4u;

    if (req_code == UVC_GET_MIN) {
        ival = (fmt == 1u && fidx == 2u) ? UVC_IVAL_120FPS : UVC_IVAL_60FPS;
    } else if (req_code == UVC_GET_MAX) {
        ival = UVC_IVAL_30FPS;
    } else if (req_code == UVC_GET_DEF) {
        fmt  = 1u;
        fidx = hs_yuy2(1u) ? 4u : 1u;
        ival = UVC_IVAL_60FPS;
    }

    buf[0] = 0x01; /* bmHint = dwFrameInterval */
    buf[2] = fmt;  /* bFormatIndex: 1 = YUY2, 2 = MJPEG */
    buf[3] = hs_yuy2(fmt) ? 1u : fidx; /* bFrameIndex as the host's descriptors number it */
    put_u32le(buf + 4, ival);
    put_u32le(buf + 18, frame_size_for_idx(fidx));
    put_u32le(buf + 22, (uint32_t)uvc_max_payload());
}

void uvc_apply_probe(const __xdata uint8_t *buf, uint8_t is_commit) {
    uint8_t fmt  = buf[2];
    uint8_t fidx = buf[3];
    uint32_t ival = get_u32le(buf + 4);

    if (fmt < 1u || fmt > 2u) fmt = 1u;
    if (fidx < 1u || fidx > 4u) fidx = 1u;
    if (hs_yuy2(fmt)) fidx = 4u; /* the only High-Speed YUY2 frame */
    if (ival == 0uL) ival = (fmt == 1u && fidx == 2u) ? UVC_IVAL_120FPS : UVC_IVAL_60FPS;

    uvc_state.format_index   = fmt;
    uvc_state.frame_index    = fidx;
    uvc_state.frame_interval = ival;
    uvc_state.max_frame_size = frame_size_for_idx(fidx);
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

/* --- Live HDMI Hardware DMA <-> Pre-rendered "NO SIGNAL" Streamer --- */

void uvc_stream_start(void) {
    uint16_t w, h;
    uint8_t is_mjpeg;
    if (stream_active) return;
    if (hs_yuy2(uvc_state.format_index)) uvc_state.frame_index = 4u; /* committed without a probe */
    uvc_get_frame_dims(uvc_state.frame_index, &w, &h);
    is_mjpeg = (uvc_state.format_index == 2u) ? 1u : 0u;
    stream_active = 1u;
    switch_to_nosig = 0u;
    /* Live HDMI uses the hardware pipeline; when unlocked, both YUY2 and MJPEG stream the
     * CPU-composed animated NO SIGNAL screen from DWC3 SRAM (see nosig.c). */
    if (hdmirx_is_locked()) {
        nosig_invalidate_sram();
        video_stream_start(w, h, uvc_state.frame_interval, is_mjpeg);
    } else {
        nosig_stream_start(w, h, is_mjpeg, uvc_state.frame_interval);
    }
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
            /* Clean EOF handover from NO SIGNAL -> live HDMI hardware DMA */
            uvc_get_frame_dims(uvc_state.frame_index, &w, &h);
            if (hdmirx_is_locked()) {
                nosig_invalidate_sram();
                video_stream_start(w, h, uvc_state.frame_interval, is_mjpeg);
            } else {
                nosig_stream_start(w, h, is_mjpeg, uvc_state.frame_interval);
            }
        }
    } else if (hdmirx_is_locked()) {
        /* Unexpected XFERCOMPLETE on infinite HW ring (e.g. ZLP race on live restart):
         * re-arm 0xF120 + EP 7 circular TRB ring immediately. */
        uvc_get_frame_dims(uvc_state.frame_index, &w, &h);
        video_stream_start(w, h, uvc_state.frame_interval, is_mjpeg);
    }
}

void uvc_on_hdmi_locked(void) {
    if (!stream_active) return;
    if (nosig_is_active()) {
        nosig_request_hdmi_handover();
    }
}

void uvc_on_hdmi_unlocked(void) {
    if (!stream_active) return;
    if (!nosig_is_active()) {
        /* Stop hardware 0xF120 DMA & wait for DEPENDXFER EPCMDCMPLT, then launch NO SIGNAL */
        switch_to_nosig = 1u;
        video_stream_stop();
        if (!dwc3_ep_bulk_in_is_ending()) {
            uint16_t w, h;
            uvc_get_frame_dims(uvc_state.frame_index, &w, &h);
            switch_to_nosig = 0u;
            nosig_stream_start(w, h, (uvc_state.format_index == 2u) ? 1u : 0u, uvc_state.frame_interval);
        }
    }
}

void uvc_on_ep7_cmd_complete(void) {
    if (switch_to_nosig && stream_active) {
        uint16_t w, h;
        uint8_t is_mjpeg = (uvc_state.format_index == 2u) ? 1u : 0u;
        uvc_get_frame_dims(uvc_state.frame_index, &w, &h);
        switch_to_nosig = 0u;
        if (hdmirx_is_locked()) {
            nosig_invalidate_sram();
            video_stream_start(w, h, uvc_state.frame_interval, is_mjpeg);
        } else {
            nosig_stream_start(w, h, is_mjpeg, uvc_state.frame_interval);
        }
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
        uint16_t w, h;
        uint8_t is_mjpeg = (uvc_state.format_index == 2u) ? 1u : 0u;
        uvc_get_frame_dims(uvc_state.frame_index, &w, &h);
        switch_to_nosig = 0u;
        if (hdmirx_is_locked()) {
            video_stream_start(w, h, uvc_state.frame_interval, is_mjpeg);
        } else {
            nosig_stream_start(w, h, is_mjpeg, uvc_state.frame_interval);
        }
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
