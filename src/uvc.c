#include "uvc.h"
#include "dwc3.h"

/*
 * UVC 1.1 Descriptors & VS_PROBE/VS_COMMIT control state for open-ms2130.
 *
 * Exposes:
 *   IF 0: Video Control (Input Terminal 1 -> Output Terminal 2)
 *   IF 1: Video Streaming (YUY2 uncompressed, Bulk EP 0x83)
 *           Frame #1: 1920x1080 @ 60, 50, 30 fps
 *           Frame #2: 1280x720  @ 120, 60, 50, 30 fps
 *   IF 2..3: Placeholders (reserved for UAC Audio)
 *   IF 4: HID Vendor interface (ms213x_flash / ms2130_reg)
 */

#define UVC_COMMON_VC_AND_VS_BODY \
    /* IAD: Video Interface Collection (IF 0..1) (8 B) */ \
    8, 0x0B, 0, 2, 0x0E, 0x03, 0x00, 0, \
    /* IF 0: Video Control Interface (9 B) */ \
    9, 0x04, 0, 0, 0, 0x0E, 0x01, 0x00, 0, \
    /* CS_INTERFACE: VC_HEADER (13 B; wTotalLength = 13+8+9 = 30) */ \
    13, 0x24, 0x01, 0x10, 0x01, 30, 0, \
    0x00, 0x6C, 0xDC, 0x02, /* dwClockFrequency = 48,000,000 Hz */ \
    1, 1,                   /* bInCollection = 1, baInterfaceNr(1) = 1 */ \
    /* CS_INTERFACE: VC_INPUT_TERMINAL (8 B; ID=1, External 0x0200) */ \
    8, 0x24, 0x02, 1, 0x00, 0x02, 0, 0, \
    /* CS_INTERFACE: VC_OUTPUT_TERMINAL (9 B; ID=2, USB Streaming 0x0101, src=1) */ \
    9, 0x24, 0x03, 2, 0x01, 0x01, 0, 1, 0, \
    /* IF 1: Video Streaming Interface (9 B; Bulk EP 0x83) */ \
    9, 0x04, 1, 0, 1, 0x0E, 0x02, 0x00, 0, \
    /* CS_INTERFACE: VS_INPUT_HEADER (14 B; wTotalLength = 14+27+38+42+6 = 127) */ \
    14, 0x24, 0x01, 1, 127, 0, 0x83, 0, 2, 0, 0, 0, 1, 0, \
    /* CS_INTERFACE: VS_FORMAT_UNCOMPRESSED #1 (YUY2, 16bpp, 2 frames) (27 B) */ \
    27, 0x24, 0x04, 1, 2, \
    'Y','U','Y','2', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71, \
    16, 1, 0, 0, 0, 0, \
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
    /* CS_INTERFACE: VS_COLORFORMAT (6 B; BT.709) */ \
    6, 0x24, 0x0D, 1, 1, 1

#define UVC_COMMON_TAIL_IF2_TO_IF4 \
    /* IF 2..3: placeholders reserved for UAC audio (2 x 9 = 18 B) */ \
    9, 0x04, 2, 0, 0, 0xFF, 0x00, 0x00, 0, \
    9, 0x04, 3, 0, 0, 0xFF, 0x00, 0x00, 0, \
    /* IF 4: HID Vendor Interface (9 B + 9 B HID desc = 18 B) */ \
    9, 0x04, 4, 0, 0, 0x03, 0x00, 0x00, 0, \
    9, 0x21, 0x11, 0x01, 0x00, 1, 0x22, 24, 0

const __code uint8_t uvc_desc_config_ss[UVC_CFG_SS_LEN] = {
    /* Configuration Descriptor (9 B; wTotalLength=241, 5 IFs, 496mA @ 8mA/unit) */
    9, 0x02, UVC_CFG_SS_LEN & 0xFF, UVC_CFG_SS_LEN >> 8, 5, 1, 0, 0x80, 62,
    UVC_COMMON_VC_AND_VS_BODY,
    /* Bulk IN EP 0x83 (1024 B) + SuperSpeed Companion (bMaxBurst=15) (13 B) */
    7, 0x05, 0x83, 0x02, 0x00, 0x04, 0x00,
    6, 0x30, 15, 0x00, 0x00, 0x00,
    UVC_COMMON_TAIL_IF2_TO_IF4
};

const __code uint8_t uvc_desc_config_hs[UVC_CFG_HS_LEN] = {
    /* Configuration Descriptor (9 B; wTotalLength=235, 5 IFs, 500mA @ 2mA/unit) */
    9, 0x02, UVC_CFG_HS_LEN & 0xFF, UVC_CFG_HS_LEN >> 8, 5, 1, 0, 0x80, 250,
    UVC_COMMON_VC_AND_VS_BODY,
    /* Bulk IN EP 0x83 (512 B) (7 B) */
    7, 0x05, 0x83, 0x02, 0x00, 0x02, 0x00,
    UVC_COMMON_TAIL_IF2_TO_IF4
};

__xdata uvc_state_t uvc_state;

static uint32_t frame_size_for_idx(uint8_t idx) {
    return (idx == 2u) ? 1843200uL : 4147200uL;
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
static __xdata uint8_t  stream_fid = 0;
static __xdata uint8_t  stream_pattern_filled = 0;
static __xdata uint8_t  stream_frame_cnt = 0;
static __xdata uint32_t stream_rem = 0;

void uvc_init(void) {
    uvc_state.format_index   = 1u;
    uvc_state.frame_index    = 1u;
    uvc_state.frame_interval = 166666uL; /* 1080p60 default */
    uvc_state.max_frame_size = 4147200uL;
    uvc_state.committed      = 0u;
    stream_active            = 0u;
    stream_fid               = 0u;
    stream_pattern_filled    = 0u;
    stream_frame_cnt         = 0u;
    stream_rem               = 0uL;
}

void uvc_fill_probe(__xdata uint8_t *buf, uint8_t req_code) {
    uint8_t fidx = uvc_state.frame_index;
    uint32_t ival = uvc_state.frame_interval;

    for (uint8_t i = 0; i < UVC_PROBE_LEN; i++) buf[i] = 0u;

    if (req_code == 0x82u) {        /* GET_MIN */
        ival = (fidx == 2u) ? 83333uL : 166666uL;
    } else if (req_code == 0x83u) { /* GET_MAX */
        ival = 333333uL;
    } else if (req_code == 0x87u) { /* GET_DEF */
        fidx = 1u;
        ival = 166666uL;
    }

    buf[0] = 0x01; /* bmHint = dwFrameInterval */
    buf[2] = 1u;   /* bFormatIndex = 1 (YUY2) */
    buf[3] = fidx; /* bFrameIndex */
    put_u32le(buf + 4, ival);
    put_u32le(buf + 18, frame_size_for_idx(fidx));
    put_u32le(buf + 22, 16384uL); /* dwMaxPayloadTransferSize = 16 KB */
}

void uvc_apply_probe(const __xdata uint8_t *buf, uint8_t is_commit) {
    uint8_t fidx = buf[3];
    uint32_t ival = get_u32le(buf + 4);

    if (fidx < 1u || fidx > 2u) fidx = 1u;
    if (ival == 0uL) ival = (fidx == 2u) ? 83333uL : 166666uL;

    uvc_state.format_index   = 1u;
    uvc_state.frame_index    = fidx;
    uvc_state.frame_interval = ival;
    uvc_state.max_frame_size = frame_size_for_idx(fidx);
    if (is_commit) {
        uvc_state.committed = 1u;
    }
}

/* --- Stage 2a: Bulk IN EP 0x83 YUYV Color-Bar Streamer --- */

#define UVC_HDR_LEN     12u
#define UVC_PAYLOAD_MAX 1280u  /* exact divisor of 1280*2 (2560) and 1920*2 (3840) */

/* 8 SMPTE color bars in little-endian YUYV (Y0, U, Y1, V) */
static const __code uint32_t yuyv_bars[8] = {
    0x80EB80EBuL, /* White   (Y=235, U=128, V=128) */
    0x92D210D2uL, /* Yellow  (Y=210, U=16,  V=146) */
    0x10AAA6AAuL, /* Cyan    (Y=170, U=166, V=16)  */
    0x22913691uL, /* Green   (Y=145, U=54,  V=34)  */
    0xDE6ACA6AuL, /* Magenta (Y=106, U=202, V=222) */
    0xF0515A51uL, /* Red     (Y=81,  U=90,  V=240) */
    0x6E29F029uL, /* Blue    (Y=41,  U=240, V=110) */
    0x80108010uL  /* Black   (Y=16,  U=128, V=128) */
};

static void uvc_fill_test_pattern(void) {
    /* Fill 1280-byte YUYV half-line (320 words = 8 bars x 40 words = 80 px/bar) in 0xF00C..0xF50B */
    uint16_t addr = DWC3_DMA_BULK_BUF + UVC_HDR_LEN;
    for (uint8_t bar = 0; bar < 8u; bar++) {
        uint32_t pix = yuyv_bars[bar];
        for (uint8_t w = 0; w < 40u; w++) {
            dwc3_mem_write32(addr, pix);
            addr += 4u;
        }
    }
    stream_pattern_filled = 1u;
}

static void uvc_queue_next_chunk(void) {
    uint16_t payload;
    uint8_t flags = stream_fid & 0x01u;

    if (!stream_active) return;

    if (stream_rem <= (uint32_t)UVC_PAYLOAD_MAX) {
        payload = (uint16_t)stream_rem;
        flags |= 0x02u; /* EOF */
        stream_rem = 0uL;
    } else {
        payload = UVC_PAYLOAD_MAX;
        stream_rem -= (uint32_t)UVC_PAYLOAD_MAX;
    }

    /* Write 12-byte UVC payload header at DWC3_DMA_BULK_BUF */
    dwc3_mem_write32(DWC3_DMA_BULK_BUF + 0u, (uint32_t)UVC_HDR_LEN | ((uint32_t)flags << 8));
    dwc3_mem_write32(DWC3_DMA_BULK_BUF + 4u, 0uL);
    dwc3_mem_write32(DWC3_DMA_BULK_BUF + 8u, 0uL);

    /* Subtle animated bar on the first 16 pixels of each frame so motion is visible */
    if (flags & 0x02u) {
        uint32_t anim = yuyv_bars[stream_frame_cnt & 0x07u];
        dwc3_mem_write32(DWC3_DMA_BULK_BUF + UVC_HDR_LEN, anim);
    }

    dwc3_ep_bulk_in_start(3u, DWC3_DMA_BULK_BUF, (uint16_t)(UVC_HDR_LEN + payload));
}

void uvc_stream_start(void) {
    if (!stream_pattern_filled) {
        uvc_fill_test_pattern();
    }
    stream_active = 1u;
    stream_fid = 0u;
    stream_rem = uvc_state.max_frame_size;
    uvc_queue_next_chunk();
}

void uvc_stream_stop(void) {
    stream_active = 0u;
    uvc_state.committed = 0u;
}

void uvc_stream_on_xfer_complete(void) {
    if (!stream_active) return;
    if (stream_rem == 0uL) {
        stream_fid ^= 1u;
        stream_frame_cnt++;
        stream_rem = uvc_state.max_frame_size;
    }
    uvc_queue_next_chunk();
}
