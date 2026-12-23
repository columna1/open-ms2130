/* SPDX-License-Identifier: MIT */
#include "usb_hid.h"
#include "dwc3.h"
#include "ms2130_regs.h"
#include "spi_flash.h"
#include "flash_update.h"
#include "uvc.h"
#include "audio.h"
#ifdef BOARD_MS2130S
#include "watchdog.h"
#endif
#include "hdmirx.h"
#include "nosig.h"
#include "video.h"
#include "settings.h"
#include "edid.h"
#ifdef BOARD_MS2131
#include "hdmitx.h"
#include "codec.h"
#endif
#include "fw_version.h" /* generated into build/ by tools/gen_version.py */

/*
 * USB 2.0/3.0 EP0 control engine, DWC3 event dispatcher, and HID flash/register server.
 *
 * Enumerates as VID 0x345F with a board-specific PID and:
 *   IF 0..1: UVC 1.10 Video Control + Video Streaming (YUY2 1080p60 / 720p120, Bulk EP 0x83)
 *   IF 2..3: UAC 1.0 Audio Control + Audio Streaming (48 kHz 16-bit stereo, Isoch EP 0x82)
 *   IF 4:    HID vendor interface (ms213x_flash / register access)
 */

/* --- USB / HID / UAC Protocol Constants --- */

#define USB_RT_DIR_IN           0x80u
#define USB_RT_TYPE_MASK        0x60u
#define USB_RT_TYPE_STD         0x00u
#define USB_RT_TYPE_CLASS       0x20u
#define USB_RT_TYPE_VENDOR      0x40u
#define USB_RT_RECIP_MASK       0x1Fu
#define USB_RT_RECIP_IF         0x01u
#define USB_RT_RECIP_EP         0x02u

#define USB_REQ_GET_STATUS      0x00u
#define USB_REQ_CLEAR_FEATURE   0x01u
#define USB_REQ_SET_FEATURE     0x03u
#define USB_REQ_SET_ADDRESS     0x05u
#define USB_REQ_GET_DESCRIPTOR  0x06u
#define USB_REQ_GET_CONFIG      0x08u
#define USB_REQ_SET_CONFIG      0x09u
#define USB_REQ_GET_INTERFACE   0x0Au
#define USB_REQ_SET_INTERFACE   0x0Bu
#define USB_REQ_SET_SEL         0x30u
#define USB_REQ_SET_ISOCH_DELAY 0x31u

#define USB_DT_DEVICE           0x01u
#define USB_DT_CONFIG           0x02u
#define USB_DT_STRING           0x03u
#define USB_DT_BOS              0x0Fu
#define USB_DT_HID_REPORT       0x22u

#define USB_IF_UVC_VC           0u
#define USB_IF_UVC_VS           1u
#define USB_IF_UAC_AC           2u
#define USB_IF_UAC_AS           3u
#define USB_IF_HID              4u
#define USB_EP_AUDIO_IN         0x0082u
#define USB_EP_VIDEO_IN         0x0083u
#define USB_EP_HID_IN           0x0084u

#define HID_REQ_GET_REPORT      0x01u
#define HID_REQ_SET_REPORT      0x09u
#define HID_REQ_SET_IDLE        0x0Au
#define HID_REQ_SET_PROTOCOL    0x0Bu

#define HID_OP_STATUS           0xA1u  /* open-ms2130 telemetry: A1 page -> resp = A1 page d0..d5 (see docs) */
#define HID_OP_CONFIG           0xA2u  /* open-ms2130 settings: A2 key set val -> resp = A2 key val known (see docs) */
#define HID_OP_EDID             0xA3u  /* open-ms2130 live/saved EDID: A3 sub ... (see hid_handle_edid) */
#define HID_OP_READ_XDATA       0xB5u
#define HID_OP_WRITE_XDATA      0xB6u
#define HID_OP_READ_SFR         0xC5u
#define HID_OP_WRITE_SFR        0xC6u
#define HID_OP_DBG_DWC3_REG     0xD5u  /* open-ms2130 debug: D5 hi lo -> resp[3..6] = DWC3 reg (LE) */
#define HID_OP_DBG_DWC3_MEM     0xD9u  /* open-ms2130 debug: D9 hi lo -> resp[3..6] = DWC3 SRAM word (LE) */
#define HID_OP_DBG_SPI          0xDAu  /* open-ms2130 debug: DA nout o0..o3 skip -> resp[1..7] = 7 bytes read (read-only opcodes) */
#define HID_OP_DBG_CODE         0xDCu  /* open-ms2130 debug: DC hi lo -> resp[3..7] = 5 CODE bytes (MOVC) */
#define HID_OP_FLASH_READ       0xF7u
#define HID_OP_FLASH_WRITE      0xF8u
#define HID_OP_FLASH_ERASE      0xFEu

#define UAC_FU_MUTE_CONTROL     0x01u
#define UAC_FU_VOLUME_CONTROL   0x02u

/* --- USB Descriptors (stored in 8051 CODE flash) --- */

#if defined(BOARD_MS2130S)
#define USB_PID_LO 0x32
#elif defined(BOARD_MS2131)
#define USB_PID_LO 0x31
#else
#define USB_PID_LO 0x30
#endif

static const __code uint8_t desc_dev_usb2[18] = {
    18, 0x01,       /* bLength, DEVICE */
    0x00, 0x02,     /* bcdUSB 2.00 */
    0xEF, 0x02, 0x01, /* Miscellaneous / IAD */
    64,             /* bMaxPacketSize0 = 64 */
    0x5F, 0x34,     /* idVendor  = 0x345F */
    USB_PID_LO, 0x21, /* board-specific idProduct */
    0x00, 0x21,     /* bcdDevice */
    1, 2, 3,        /* iManufacturer, iProduct, iSerialNumber */
    1               /* bNumConfigurations */
};

static const __code uint8_t desc_dev_usb3[18] = {
    18, 0x01,       /* bLength, DEVICE */
    0x00, 0x03,     /* bcdUSB 3.00 */
    0xEF, 0x02, 0x01, /* Miscellaneous / IAD */
    9,              /* bMaxPacketSize0 = 2^9 = 512 */
    0x5F, 0x34,     /* idVendor  = 0x345F */
    USB_PID_LO, 0x21, /* board-specific idProduct */
    0x00, 0x31,     /* bcdDevice */
    1, 2, 3,
    1
};

/* USB 3.0 BOS Descriptor (22 bytes: BOS + USB2 Ext + SS Device Cap) */
static const __code uint8_t desc_bos[22] = {
    5, 0x0F, 22, 0, 2,
    /* USB 2.0 Extension */
    7, 0x10, 0x02, 0x02, 0x00, 0x00, 0x00,
    /* SuperSpeed USB Device Capability */
    10, 0x10, 0x03, 0x00, 0x0E, 0x00, 0x01, 0x0A, 0xFF, 0x07
};

/* Minimal 23-byte HID Vendor Feature Report Descriptor (Report ID 1, 8 bytes) */
static const __code uint8_t desc_hid_report[HID_REPORT_DESC_LEN] = {
    0x06, 0x00, 0xFF, /* Usage Page (Vendor Defined 0xFF00) */
    0x09, 0x01,       /* Usage (0x01) */
    0xA1, 0x01,       /* Collection (Application) */
    0x85, 0x01,       /*   Report ID (1) */
    0x09, 0x01,       /*   Usage (0x01) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x26, 0xFF, 0x00, /*   Logical Maximum (255) */
    0x75, 0x08,       /*   Report Size (8) */
    0x95, 0x08,       /*   Report Count (8) */
    0xB1, 0x02,       /*   Feature (Data,Var,Abs) */
    0xC0              /* End Collection */
};

static const __code uint8_t desc_str0[4] = { 4, 0x03, 0x09, 0x04 };
static const __code uint8_t desc_str1[24] = {
    24, 0x03,
    'o',0,'p',0,'e',0,'n',0,'-',0,'m',0,'s',0,'2',0,'1',0,'3',0,'0',0
};
#ifdef BOARD_MS2130S
static const __code uint8_t desc_str2[] = {
    32, 0x03,
    'M',0,'S',0,'2',0,'1',0,'3',0,'0',0,'S',0,' ',0,'C',0,'a',0,'p',0,'t',0,'u',0,'r',0,'e',0
};
#elif defined(BOARD_MS2131)
/* Product name: many programs show it after the manufacturer's */
static const __code uint8_t desc_str2[30] = {
    30, 0x03,
    'M',0,'S',0,'2',0,'1',0,'3',0,'1',0,' ',0,'C',0,'a',0,'p',0,'t',0,'u',0,'r',0,'e',0
};
#else
static const __code uint8_t desc_str2[24] = {
    24, 0x03,
    'o',0,'p',0,'e',0,'n',0,'-',0,'m',0,'s',0,'2',0,'1',0,'3',0,'0',0
};
#endif
/* Fallback serial when the SPI flash has no readable Unique ID */
static const __code uint8_t desc_str3[18] = {
    18, 0x03,
    '0',0,'0',0,'0',0,'0',0,'0',0,'0',0,'0',0,'1',0
};

/* --- HID & UVC Protocol State --- */

#define FLASH_SERIAL_ADDR 0xFC40uL /* MS2131 card serial number, see HID_OP_FLASH_ERASE */
#define FLASH_SERIAL_LEN  8u

static __xdata uint8_t flash_page_buf[SPI_PAGE_SIZE];
static __xdata uint8_t hid_resp_buf[8];
/* One report on the wire: Windows and Linux hidraw put the report ID in front of the
   8 data bytes (9 in all), libusb clients send and expect the 8 data bytes alone */
#define HID_REPORT_ID 0x01u
static __xdata uint8_t hid_cmd_buf[9];
static __xdata uint8_t hid_set_len; /* data stage length of the pending SET_REPORT: 8 or 9 */
static __xdata uint8_t uvc_ctrl_buf[UVC_PROBE_LEN];
/* Serial string descriptor built at boot from the SPI flash 128-bit UID (32 hex chars) */
#define DESC_STR3_UID_LEN (2u + SPI_UID_LEN * 4u)
static __xdata uint8_t flash_uid[SPI_UID_LEN];
static __xdata uint8_t flash_uid_valid;
static __xdata uint8_t desc_str3_uid[DESC_STR3_UID_LEN];
static __xdata uint32_t flash_write_addr = 0;
static __xdata uint16_t flash_write_len = 0;
static __xdata uint16_t flash_write_pos = 0;

/* --- DWC3 Event Ring & EP0 State --- */

enum {
    EP0_SETUP = 0,
    EP0_DATA_IN,
    EP0_DATA_OUT,
    EP0_STATUS2_IN_WAIT,
    EP0_STATUS3_OUT_WAIT,
    EP0_STATUS3_IN_WAIT,
    EP0_STATUS_ACTIVE
};

enum {
    OUT_NONE = 0,
    OUT_HID_SET,
    OUT_UVC_PROBE,
    OUT_UVC_COMMIT,
    OUT_UVC_PU,
    OUT_UAC_MUTE,
    OUT_UAC_VOLUME,
    OUT_FLASH_PAGE
};

static __xdata uint8_t evt_pos = 0;
static __xdata uint8_t ep0_state = EP0_SETUP;
static __xdata uint8_t ep0_setup_armed = 0;
static __xdata uint8_t ep0_pending_out = OUT_NONE;
static __xdata uint8_t ep0_pu_cs = 0;
static __xdata uint8_t usb_is_ss = 0;

uint8_t usb_hid_is_superspeed(void) {
    return usb_is_ss;
}
static __xdata uint8_t usb_config_val = 0;
static __xdata uint8_t audio_alt = 0;
static __xdata uint8_t ep7_start_pending = 0;
static __xdata uint8_t ep5_start_pending = 0;
static __xdata uint16_t ep5_pending_uframe = 0;
static __xdata uint8_t setup_pkt[8];

/* 9: page 3 bFrameIndex numbers the 11-size list (1 = 1920x1080 .. 11 = 640x480, uvc.c)
 * 10: HPD policy (HID_CFG_HPD_ON_STREAM; page 4 d5 b4/b5)
 * 11: input fit / OUT OF RANGE (HID_CFG_FIT, pages 15/16, page 0 b4 also = OUT OF RANGE screen)
 * 12: page 3 bFrameIndex 12..14 = 640x360, 384x216, 320x240 (small sizes after stock's 11)
 * 14: page 3 bFrameIndex 15 = 2560x1440
 * 15: first-copy search (HID_CFG_FIRST_COPY) */
#define HID_STATUS_PROTO_VER    15u
#define HID_STATUS_NUM_PAGES    17u

/*
 * HID_OP_CONFIG keys. 0x01..0x7F act on the live setting (RAM only); key | 0x80 is the saved
 * boot default for the same setting (SPI flash, 0xFF = not saved, set 0xFF to clear it).
 */
#define HID_CFG_LOW_LATENCY     0x01u  /* 1 = single-buffer FRC (low latency, can tear), 0 = double-buffer (tear-free) */
#define HID_CFG_PILLARBOX       0x02u  /* 1 = pillarbox/letterbox, 0 = stretch (= UVC Backlight Compensation) */
#define HID_CFG_FORCE_USB2      0x03u  /* 1 = High-Speed forced at boot (DCFG), 0 = SuperSpeed capable.
                                        * Live value is read-only (what this boot used); the saved
                                        * key 0x83 takes effect at the next replug. */
#define HID_CFG_HPD_ON_STREAM   0x04u  /* 1 = HPD high only while a UVC/UAC stream is open (stock), 0 = always */
#define HID_CFG_FIT             0x05u  /* 1 = fit over-budget inputs (narrower SDRAM copy), 0 = OUT OF RANGE */
#define HID_CFG_FIRST_COPY      0x06u  /* 1 = search for the first copy of a 30 fps game (2560x1440, low latency), 0 = don't */
#define HID_CFG_HDR             0x07u  /* MS2131: 1 = pass the monitor's HDR support on to the source */
#define HID_CFG_OUT_LEVEL       0x08u  /* MS2131 with a codec: output jack level (codec.h), unknown otherwise */
#define HID_CFG_SAVED           0x80u
#define HID_CFG_RESET_SAVED     0xFEu  /* set: clear every saved default; value = settings store state */

static void put_le16(__xdata uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static void put_le24(__xdata uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
}

static void put_le32(__xdata uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)(v >> 24);
}

/*
 * Live signal telemetry, one 6-byte page per SET/GET_REPORT pair (all values LE):
 *   0 signal : d0 flags (b0 HDMI locked, b1 +5V, b2 TMDS clk stable, b3 UVC streaming,
 *              b4 NO SIGNAL screen active, b5 USB SuperSpeed, b6 UAC streaming,
 *              b7 aspect pillarbox), d1..2 input width, d3..4 input height, d5 AVI colorspace
 *   1 timing : d0..3 input frame period (24 MHz ticks, 0 = unknown), d4..5 raw CKM TMDS rate
 *   2 audio  : d0..3 detected HDMI sample rate (Hz), d4 UAC mute, d5 UAC alt setting
 *   3 output : d0 UVC format index (1 YUY2, 2 MJPEG), d1 frame index, d2..5 interval (100 ns)
 *   4 info   : d0 protocol version, d1 page count, d2 flash UID valid,
 *              d3 settings (b0 low-latency single-buffer FRC), d4 build (b0 git dirty, b1 git ID valid),
 *              d5 (protocol >= 6) EDID: b0..1 live source (EDID_SRC_*), b2 saved EDID present,
 *              b3 HPD pulse in progress, (protocol >= 10) b4 HPD policy on-stream, b5 HPD high now
 *   5/6/10 uid: d0..5 = UID bytes 0..5 / 6..11, page 10 d0..3 = UID bytes 12..15
 *   7 mjpeg  : d0..2 last encoded frame size, d3..5 ~1 s average (bytes, 0 unless live MJPEG)
 *   8 otiming: d0 0xF006 pixel clock divider, d1..2 htot, d3..4 vtot, d5 b0 hardware path live
 *   9 mjpeg  : d0..2 largest encoded frame size in the last ~1 s
 *  11 build  : d0..3 first 8 hex digits of the git commit (LE u32), d4..5 git commit count
 *  12 store  : d0 settings store state (0 disabled, 1 empty, 2 loaded), d1..2 slots used (of 256),
 *              d3 saved low-latency, d4 saved pillarbox (0xFF = not saved), d5 flash JEDEC capacity byte
 *  13 range  : (protocol >= 7) d0 AVI RGB quantization Q1:Q0 (0 default, 1 limited, 2 full, 0xFF = DVI),
 *              d1 AVI VIC, d2 b0 = RGB input treated as full range (CSC scales it to limited),
 *              (protocol >= 13) d3 input bits per component (8, 10, 12, 16: HDMI deep colour)
 *  14 audio2 : (protocol >= 8) d0..1 UAC volume (int16, 1/256 dB), d2 0xF0A3 hardware gain,
 *              d3 health (b0 RX audio FIFO wedged, b1 HDMI rate > 48 kHz = unsupported),
 *              d4 FIFO wedge recoveries, d5 raw 0xE27C RX audio FIFO status
 *  15 fit    : (protocol >= 11) d0 input state for the committed mode (VID_IN_*: 0 no signal,
 *              1 live, 2 live fitted, 3 OUT OF RANGE size, 4 OUT OF RANGE bandwidth), d1 b0 fit
 *              policy on, b1 OUT OF RANGE screen shown, d2..3 stored SDRAM width, d4..5 unfitted
 *              SDRAM load (Mpx/s, 0 = unknown). Computed when the input or stream changes.
 *  16 rawin  : (protocol >= 11) d0..1 / d2..3 raw detected active width / height (also when
 *              unsupported), d4..5 input htot (protocol >= 13: in pixels with deep colour too)
 * Firmware without this op never writes 0xA1 into the response, so hosts detect support by
 * checking resp[0] == 0xA1 && resp[1] == page.
 */
static void hid_fill_status(uint8_t page) {
    __xdata uint8_t *d = &hid_resp_buf[2];
    uint8_t i;
    uint16_t w = 0u, h = 0u;

    hid_resp_buf[0] = HID_OP_STATUS;
    hid_resp_buf[1] = page;
    for (i = 0; i < 6u; i++) d[i] = 0u;

    switch (page) {
        case 0u:
            i = 0u;
            if (hdmirx_is_locked())    i |= 0x01u;
            if (hdmirx_has_5v())       i |= 0x02u;
            if (hdmirx_clk_is_stable()) i |= 0x04u;
            if (uvc_is_streaming())    i |= 0x08u;
            if (nosig_is_active())     i |= 0x10u;
            if (usb_is_ss)             i |= 0x20u;
            if (audio_is_streaming())  i |= 0x40u;
            if (uvc_get_pillarbox())   i |= 0x80u;
            d[0] = i;
            if (hdmirx_get_input_size(&w, &h)) {
                put_le16(&d[1], w);
                put_le16(&d[3], h);
            }
            d[5] = hdmirx_get_colorspace();
            break;
        case 1u:
            put_le32(&d[0], hdmirx_get_frame_ticks());
            put_le16(&d[4], hdmirx_get_clk_raw());
            break;
        case 2u:
            put_le32(&d[0], audio_get_rate());
            d[4] = audio_get_mute();
            d[5] = audio_alt;
            break;
        case 3u:
            d[0] = uvc_state.format_index;
            d[1] = uvc_state.frame_index;
            put_le32(&d[2], uvc_state.frame_interval);
            break;
        case 4u:
            d[0] = HID_STATUS_PROTO_VER;
            d[1] = HID_STATUS_NUM_PAGES;
            d[2] = flash_uid_valid;
            d[3] = video_get_low_latency();
            d[4] = (uint8_t)((FW_GIT_DIRTY ? 0x01u : 0u) | (FW_GIT_VALID ? 0x02u : 0u));
            d[5] = (uint8_t)(edid_live_source() | (edid_has_saved() ? 0x04u : 0u)
                             | (hdmirx_hpd_pending() ? 0x08u : 0u)
                             | (hdmirx_get_hpd_policy() ? 0x10u : 0u)
                             | (hdmirx_get_hpd_level() ? 0x20u : 0u));
            break;
        case 5u:
            for (i = 0; i < 6u; i++) d[i] = flash_uid[i];
            break;
        case 6u:
            for (i = 0; i < 6u; i++) d[i] = flash_uid[6u + i];
            break;
        case 10u:
            for (i = 0; i < 4u; i++) d[i] = flash_uid[12u + i];
            break;
        case 7u:
            put_le24(&d[0], video_get_jpeg_last());
            put_le24(&d[3], video_get_jpeg_avg());
            break;
        case 8u:
            d[0] = video_get_pclk_div();
            put_le16(&d[1], video_get_htot());
            put_le16(&d[3], video_get_vtot());
            d[5] = video_is_live();
            break;
        case 9u:
            put_le24(&d[0], video_get_jpeg_peak());
            break;
        case 11u:
            put_le32(&d[0], FW_GIT_HASH);
            put_le16(&d[4], FW_GIT_COUNT);
            break;
        case 12u:
            d[0] = settings_state();
            put_le16(&d[1], settings_slots_used());
            d[3] = settings_get(SETTING_LOW_LATENCY);
            d[4] = settings_get(SETTING_PILLARBOX);
            d[5] = settings_flash_capacity();
            break;
        case 13u:
            d[0] = hdmi_dbg_avi_q;
            d[1] = hdmi_dbg_avi_vic;
            d[2] = hdmirx_get_rgb_full_range();
            d[3] = hdmirx_get_bpc();
            break;
        case 14u:
            put_le16(&d[0], (uint16_t)audio_get_volume());
            d[2] = audio_get_gain();
            d[3] = audio_get_health();
            d[4] = aud_dbg_recovers;
            d[5] = audio_get_fifo_sts();
            break;
        case 15u:
            d[0] = video_get_input_state();
            d[1] = (uint8_t)(video_get_fit()
                   | ((nosig_is_active() && nosig_shown_message() == NOSIG_MSG_OUT_OF_RANGE) ? 0x02u : 0u));
            put_le16(&d[2], video_get_mem_w());
            put_le16(&d[4], video_get_sdram_load());
            break;
        case 16u:
            hdmirx_get_raw_size(&w, &h);
            put_le16(&d[0], w);
            put_le16(&d[2], h);
            put_le16(&d[4], hdmirx_get_input_htot());
            break;
        default:
            break;
    }
}

static void build_serial_from_uid(void) {
    static const __code char hex[] = "0123456789ABCDEF";
    flash_uid_valid = spi_flash_read_uid(flash_uid);
    if (!flash_uid_valid) {
        for (uint8_t i = 0; i < SPI_UID_LEN; i++) flash_uid[i] = 0u;
        return;
    }
    desc_str3_uid[0] = DESC_STR3_UID_LEN;
    desc_str3_uid[1] = USB_DT_STRING;
    for (uint8_t i = 0; i < SPI_UID_LEN; i++) {
        uint8_t o = (uint8_t)(2u + i * 4u);
        desc_str3_uid[o + 0u] = (uint8_t)hex[flash_uid[i] >> 4];
        desc_str3_uid[o + 1u] = 0u;
        desc_str3_uid[o + 2u] = (uint8_t)hex[flash_uid[i] & 0x0Fu];
        desc_str3_uid[o + 3u] = 0u;
    }
}

static uint8_t read_sfr_by_addr(uint8_t addr) {
    switch (addr) {
        case 0xA0: return P2;
        case 0xB0: return P3;
        case 0xC7: return SPI_CTRL2;
        case 0xC8: return SPICON;
        case 0xCA: return SPICFG;
        default:   return 0x00;
    }
}

static void write_sfr_by_addr(uint8_t addr, uint8_t val) {
    switch (addr) {
        case 0xA0: P2 = val; break;
        case 0xB0: P3 = val; break;
        case 0xC7: SPI_CTRL2 = val; break;
        case 0xC8: SPICON = val; break;
        case 0xCA: SPICFG = val; break;
        default:   break;
    }
}

/*
 * HID_OP_CONFIG: answers [A2, key, value, known, result]. known = 1 for supported keys.
 * result (protocol >= 5) = SETTINGS_* status of a saved-default write (0 = OK).
 * Saving can erase a 4 KB flash sector (once per 256 saves, tens of ms), never more.
 */
static void hid_handle_config(uint8_t key, uint8_t set, uint8_t val) {
    uint8_t field = 0xFFu;
    uint8_t res = SETTINGS_OK;

    hid_resp_buf[0] = HID_OP_CONFIG;
    hid_resp_buf[1] = key;
    hid_resp_buf[2] = 0u;
    hid_resp_buf[3] = 1u;
    hid_resp_buf[4] = SETTINGS_OK;

    switch (key) {
#ifndef BOARD_MS2130S   /* its video driver has none of these: answer "unknown" */
        case HID_CFG_LOW_LATENCY:
            if (set) video_set_low_latency(val);
            hid_resp_buf[2] = video_get_low_latency();
            return;
        case HID_CFG_PILLARBOX:
            if (set) uvc_set_pillarbox(val);
            hid_resp_buf[2] = uvc_get_pillarbox();
            return;
#endif
        case HID_CFG_HPD_ON_STREAM:
            if (set) hdmirx_set_hpd_policy(val);
            hid_resp_buf[2] = hdmirx_get_hpd_policy();
            return;
#ifndef BOARD_MS2130S
        case HID_CFG_FIT:
            if (set) video_set_fit(val);
            hid_resp_buf[2] = video_get_fit();
            return;
        case HID_CFG_FIRST_COPY:
            if (set) video_set_first_copy(val);
            hid_resp_buf[2] = video_get_first_copy();
            return;
#endif
#ifdef BOARD_MS2131
        case HID_CFG_OUT_LEVEL:
            if (set) codec_set_out_level(val);
            hid_resp_buf[2] = codec_get_out_level();
            hid_resp_buf[3] = codec_dbg_present;
            return;
        case HID_CFG_SAVED | HID_CFG_OUT_LEVEL: field = SETTING_OUT_LEVEL; break;
#endif
#ifndef BOARD_MS2130S
        case HID_CFG_SAVED | HID_CFG_LOW_LATENCY: field = SETTING_LOW_LATENCY; break;
#endif
        case HID_CFG_FORCE_USB2:
            hid_resp_buf[2] = dwc3_forced_hs;
            return;
#ifndef BOARD_MS2130S
        case HID_CFG_SAVED | HID_CFG_PILLARBOX:   field = SETTING_PILLARBOX;   break;
#endif
        case HID_CFG_SAVED | HID_CFG_FORCE_USB2:  field = SETTING_FORCE_USB2;  break;
        case HID_CFG_SAVED | HID_CFG_HPD_ON_STREAM: field = SETTING_HPD_ON_STREAM; break;
#ifndef BOARD_MS2130S
        case HID_CFG_SAVED | HID_CFG_FIT:           field = SETTING_FIT;           break;
        case HID_CFG_SAVED | HID_CFG_FIRST_COPY:    field = SETTING_FIRST_COPY;    break;
#endif
#ifdef BOARD_MS2131
        case HID_CFG_HDR:
            if (set) hdmitx_set_hdr(val);
            hid_resp_buf[2] = hdmitx_get_hdr();
            return;
        case HID_CFG_SAVED | HID_CFG_HDR:           field = SETTING_HDR;           break;
#endif
        case HID_CFG_RESET_SAVED:
            /* Also drops the saved EDID; the live one stays until replug or "edid default" */
            if (set) {
                res = settings_reset();
                if (res == SETTINGS_OK) res = edid_clear_saved();
                hid_resp_buf[4] = res;
            }
            hid_resp_buf[2] = settings_state();
            return;
        default:
            hid_resp_buf[3] = 0u;
            return;
    }
    if (set) res = settings_set(field, val);
    hid_resp_buf[2] = settings_get(field);
    hid_resp_buf[4] = res;
}

/*
 * HID_OP_EDID (protocol >= 6). Every answer starts [A3, sub]:
 *   A3 00          info : -> d2 live source (EDID_SRC_*), d3 saved EDID present (0xFF = no
 *                         flash store), d4 HPD pulse in progress, d5 last result, d6 applies
 *   A3 01 off b0..b4 stage up to 5 bytes at off into the 256-byte buffer -> d2 off
 *   A3 02 off      read 5 bytes of the live DDC EDID RAM -> d2 off, d3..7 bytes
 *   A3 03 flags    apply the staged EDID (or built-in with EDID_APPLY_DEFAULT), drop HPD for
 *                  ~600 ms, and with EDID_APPLY_SAVE save it (built-in: clear the saved one)
 *                  -> d2 result (EDID_*), d3 live source, d4 saved. Saving erases a 4 KB sector.
 *   A3 04 off      read 5 staged bytes -> d2 off, d3..7 bytes
 */
static void hid_handle_edid(const __xdata uint8_t *cmd) {
    uint8_t sub = cmd[1];
    uint8_t i;

    hid_resp_buf[0] = HID_OP_EDID;
    hid_resp_buf[1] = sub;
    switch (sub) {
        case 0x00u:
            hid_resp_buf[2] = edid_live_source();
            hid_resp_buf[3] = settings_state() == SETTINGS_ST_DISABLED ? 0xFFu : edid_has_saved();
            hid_resp_buf[4] = hdmirx_hpd_pending() ? 1u : 0u;
            hid_resp_buf[5] = edid_last_result();
            hid_resp_buf[6] = edid_dbg_applies;
            break;
        case 0x01u:
            edid_stage(cmd[2], &cmd[3], 5u);
            hid_resp_buf[2] = cmd[2];
            break;
        case 0x02u:
            hid_resp_buf[2] = cmd[2];
            hdmirx_read_edid(cmd[2], &hid_resp_buf[3], 5u);
            break;
        case 0x03u:
            hid_resp_buf[2] = edid_apply(cmd[2]);
            hid_resp_buf[3] = edid_live_source();
            hid_resp_buf[4] = edid_has_saved();
            break;
        case 0x04u:
            hid_resp_buf[2] = cmd[2];
            for (i = 0; i < 5u; i++) hid_resp_buf[3u + i] = edid_staged_byte((uint8_t)(cmd[2] + i));
            break;
        default:
            hid_resp_buf[0] = 0u; /* unknown sub-op */
            break;
    }
}

void usb_hid_handle_set_report(const __xdata uint8_t *cmd) {
    uint8_t op = cmd[0];
    uint16_t addr16;
    uint32_t addr24;
    uint16_t len;

    switch (op) {
        case HID_OP_STATUS: /* Telemetry: A1 page -> resp[0..7] */
            hid_fill_status(cmd[1]);
            break;

        case HID_OP_CONFIG: /* Settings: A2 key set val -> resp = A2 key value known result */
            hid_handle_config(cmd[1], cmd[2], cmd[3]);
            break;

        case HID_OP_EDID: /* Live/saved EDID: A3 sub ... (see hid_handle_edid) */
            hid_handle_edid(cmd);
            break;

        case HID_OP_READ_XDATA: /* Read XDATA: B5 hi lo -> resp[3] */
            addr16 = ((uint16_t)cmd[1] << 8) | cmd[2];
            hid_resp_buf[0] = HID_OP_READ_XDATA;
            hid_resp_buf[1] = cmd[1];
            hid_resp_buf[2] = cmd[2];
#ifdef BOARD_MS2130S
            /* Four bytes, like stock. HDMI core registers share one 32-bit read latch that
             * byte 0 loads, so load it from the register asked for first. */
            if ((cmd[1] & 0xF0u) == 0xE0u) (void)xdata_read(addr16 & 0xFFFCu);
            for (uint8_t i = 0u; i < 4u; i++) hid_resp_buf[3u + i] = xdata_read(addr16 + i);
            hid_resp_buf[7] = 0u;
#else
            hid_resp_buf[3] = xdata_read(addr16);
#endif
            break;

        case HID_OP_WRITE_XDATA: /* Write XDATA: B6 hi lo val */
            addr16 = ((uint16_t)cmd[1] << 8) | cmd[2];
            xdata_write(addr16, cmd[3]);
            break;

        case HID_OP_READ_SFR: /* Read SFR: C5 sfr -> resp[2] */
            hid_resp_buf[0] = HID_OP_READ_SFR;
            hid_resp_buf[1] = cmd[1];
            hid_resp_buf[2] = read_sfr_by_addr(cmd[1]);
            break;

        case HID_OP_WRITE_SFR: /* Write SFR: C6 sfr val */
            write_sfr_by_addr(cmd[1], cmd[2]);
            break;

        case HID_OP_DBG_DWC3_REG: /* Read-only debug: 32-bit DWC3 core register */
        case HID_OP_DBG_DWC3_MEM: /* Read-only debug: 32-bit word of DWC3 SRAM (TRBs, events, buffers) */
            addr16 = ((uint16_t)cmd[1] << 8) | cmd[2];
            addr24 = (op == HID_OP_DBG_DWC3_REG) ? dwc3_reg_read(addr16) : dwc3_mem_read32(addr16);
            hid_resp_buf[0] = op;
            hid_resp_buf[1] = cmd[1];
            hid_resp_buf[2] = cmd[2];
            hid_resp_buf[3] = (uint8_t)(addr24 & 0xFFu);
            hid_resp_buf[4] = (uint8_t)((addr24 >> 8) & 0xFFu);
            hid_resp_buf[5] = (uint8_t)((addr24 >> 16) & 0xFFu);
            hid_resp_buf[6] = (uint8_t)(addr24 >> 24);
            break;

        case HID_OP_DBG_CODE: /* Read-only debug: 5 bytes of 8051 CODE memory as the CPU sees it */
            addr16 = ((uint16_t)cmd[1] << 8) | cmd[2];
            hid_resp_buf[0] = op;
            hid_resp_buf[1] = cmd[1];
            hid_resp_buf[2] = cmd[2];
            for (uint8_t i = 0; i < 5u; i++) {
                hid_resp_buf[3u + i] = ((const __code uint8_t *)0)[(uint16_t)(addr16 + i)];
            }
            break;

        case HID_OP_DBG_SPI: /* Read-only debug: raw SPI ID/status/SFDP transaction */
            hid_resp_buf[0] = op;
            if (!spi_flash_raw_read(&cmd[2], cmd[1] > 4u ? 0u : cmd[1], cmd[6], &hid_resp_buf[1], 7u)) {
                for (uint8_t i = 1; i < 8u; i++) hid_resp_buf[i] = 0u;
                hid_resp_buf[0] = 0u; /* rejected */
            }
            break;

        case HID_OP_FLASH_READ: /* Read SPI flash */
            if (cmd[1] == 0x01) {
                addr24 = ((uint32_t)cmd[2] << 16) | ((uint32_t)cmd[3] << 8) | cmd[4];
                len = ((uint16_t)cmd[5] << 8) | cmd[6];
                if (len > SPI_PAGE_SIZE) len = SPI_PAGE_SIZE;
                spi_flash_read(addr24, flash_page_buf, len);
            } else if (cmd[1] == 0x00) {
                uint16_t off = ((uint16_t)cmd[5] << 8) | cmd[6];
                for (uint8_t i = 0; i < 8; i++) {
                    hid_resp_buf[i] = (off + i < SPI_PAGE_SIZE) ? flash_page_buf[off + i] : 0xFF;
                }
            }
            break;

        case HID_OP_FLASH_WRITE: /* Write SPI flash */
            if (cmd[1] == 0x01) {
                flash_write_addr = ((uint32_t)cmd[2] << 16) | ((uint32_t)cmd[3] << 8) | cmd[4];
                flash_write_len = ((uint16_t)cmd[5] << 8) | cmd[6];
                if (flash_write_len > SPI_PAGE_SIZE) flash_write_len = SPI_PAGE_SIZE;
                flash_write_pos = 0;
            } else if (cmd[1] == 0x00) {
                for (uint8_t i = 0; i < 6 && flash_write_pos < flash_write_len; i++) {
                    flash_page_buf[flash_write_pos++] = cmd[2 + i];
                }
                if (flash_write_len > 0 && flash_write_pos >= flash_write_len) {
#ifdef BOARD_MS2130S
                    flash_update_page(flash_write_addr, flash_page_buf, flash_write_len, 0u);
#else
                    spi_flash_write_page(flash_write_addr, flash_page_buf, flash_write_len);
#endif
                    flash_write_len = 0;
                }
            }
            break;

        case HID_OP_FLASH_ERASE: { /* Erase the firmware image area (ms213x_flash -w) */
#ifdef BOARD_MS2130S
            flash_update_begin();
#else
            /* An MS2131 keeps the card's own serial number in this area, after the code: one
               digit (0..9) per byte at FLASH_SERIAL_ADDR. Put it back after the erase. Anything
               else found there (blank flash, code) is left erased. */
            uint8_t keep = 1u;
            spi_flash_read(FLASH_SERIAL_ADDR, flash_page_buf, FLASH_SERIAL_LEN);
            for (uint8_t i = 0; i < FLASH_SERIAL_LEN; i++) {
                if (flash_page_buf[i] > 9u) keep = 0u;
            }
            /* With a settings store (flash >= 128 KB) only the 64 KB block holding the image
               (max 0x10000 bytes) is erased, so saved settings at 0x10000 survive a reflash */
            if (settings_state() != SETTINGS_ST_DISABLED) spi_flash_block_erase(0x000000uL);
            else spi_flash_chip_erase();
            if (keep) spi_flash_write_page(FLASH_SERIAL_ADDR, flash_page_buf, FLASH_SERIAL_LEN);
#endif
            flash_write_len = 0u;
            break;
        }

        default:
            break;
    }
}

void usb_hid_handle_get_report(__xdata uint8_t *resp) {
    for (uint8_t i = 0; i < 8; i++) {
        resp[i] = hid_resp_buf[i];
    }
}

static void ep0_arm_setup(void) {
    ep0_state = EP0_SETUP;
    ep0_pending_out = OUT_NONE;
    if (!ep0_setup_armed) {
        ep0_setup_armed = 1;
        dwc3_ep0_start_trb(0, DWC3_DMA_EP0_SETUP, 8u, DWC3_TRBCTL_CONTROL_SETUP);
    }
}

/*
 * EP0 IN data stage: bytes go into DWC3 DMA RAM in 4-byte LE words, the first 1 KB to
 * DWC3_DMA_EP0_DATA, the rest (UVC config descriptors) to DWC3_DMA_EP0_DATA2 (chained TRB).
 * ep0_begin(wLength), ep0_put*(), ep0_end() starts the transfer.
 */
static __xdata uint16_t ep0_pos, ep0_lim;
static __xdata uint8_t  ep0_word[4];

static void ep0_begin(uint16_t wLength) {
    ep0_pos = 0u;
    ep0_lim = (wLength > 2u * DWC3_DMA_EP0_MAXLEN) ? 2u * DWC3_DMA_EP0_MAXLEN : wLength;
}

static void ep0_flush(uint16_t i) {
    dwc3_mem_write32((i < DWC3_DMA_EP0_MAXLEN) ? (uint16_t)(DWC3_DMA_EP0_DATA + i)
                     : (uint16_t)(DWC3_DMA_EP0_DATA2 - DWC3_DMA_EP0_MAXLEN + i),
                     *(__xdata uint32_t *)ep0_word);
}

void ep0_put(uint8_t b) {
    if (ep0_pos >= ep0_lim) return;
    ep0_word[(uint8_t)ep0_pos & 3u] = b;
    ep0_pos++;
    if (((uint8_t)ep0_pos & 3u) == 0u) ep0_flush(ep0_pos - 4u);
}

void ep0_put16(uint16_t v) {
    ep0_put((uint8_t)v);
    ep0_put((uint8_t)(v >> 8));
}

void ep0_put32(uint32_t v) {
    ep0_put16((uint16_t)v);
    ep0_put16((uint16_t)(v >> 16));
}

void ep0_put_bytes(const uint8_t *src, uint8_t len) {
    while (len--) ep0_put(*src++);
}

static void ep0_end(void) {
    uint16_t len = ep0_pos;
    if ((uint8_t)len & 3u) {
        for (uint8_t b = (uint8_t)len & 3u; b < 4u; b++) ep0_word[b] = 0u;
        ep0_flush(len & ~3u);
    }
    ep0_state = EP0_DATA_IN;
    if (len > DWC3_DMA_EP0_MAXLEN) {
        dwc3_ep0_start_data_in_chained((uint16_t)(len - DWC3_DMA_EP0_MAXLEN));
    } else {
        dwc3_ep0_start_trb(1, DWC3_DMA_EP0_DATA, len, DWC3_TRBCTL_CONTROL_DATA);
    }
}

/* Send len bytes from CODE or XDATA (a generic pointer) */
static void ep0_send(const uint8_t *src, uint8_t len, uint16_t wLength) {
    ep0_begin(wLength);
    ep0_put_bytes(src, len);
    ep0_end();
}

#ifdef BOARD_MS2130S
/*
 * Fast flash access for open-ms2130-flash: vendor requests to the HID interface that move whole
 * pages instead of 6 or 8 bytes per HID report. wValue is the page number (address / 256).
 *   BEGIN  OUT, no data   start an update (erases the header's sector)
 *   WRITE  OUT, 256 bytes the next page in order; stalls on any other page and after an error
 *   READ   IN, 256..1024  whole pages
 *   STATUS IN, 8 bytes    'O' 'F' version state next_lo next_hi 0 0
 */
#define FLASH_REQ_BEGIN  1u
#define FLASH_REQ_WRITE  2u
#define FLASH_REQ_READ   3u
#define FLASH_REQ_STATUS 4u
#define FLASH_REQ_VERSION 1u

/* Returns 0 to stall */
static uint8_t ep0_flash_request(uint8_t in, uint8_t bReq, uint16_t page, uint16_t wLen) {
    static __xdata uint16_t off;

    if (bReq == FLASH_REQ_BEGIN && !in && wLen == 0u) {
        flash_write_len = 0u;
        flash_update_begin();
        ep0_state = EP0_STATUS2_IN_WAIT;
        return 1u;
    }
    if (bReq == FLASH_REQ_WRITE && !in && wLen == SPI_PAGE_SIZE) {
        if (flash_update_state != FLASH_UPDATE_ACTIVE || page != flash_update_next) return 0u;
        ep0_pending_out = OUT_FLASH_PAGE;
        ep0_state = EP0_DATA_OUT;
        /* A TRB of whole packets: 256 bytes are a short 512-byte packet or exactly 4 x 64 */
        dwc3_ep0_start_trb(0, DWC3_DMA_EP0_DATA, usb_is_ss ? 512u : 256u, DWC3_TRBCTL_CONTROL_DATA);
        return 1u;
    }
    if (bReq == FLASH_REQ_READ && in && wLen != 0u && wLen <= DWC3_DMA_EP0_MAXLEN && (uint8_t)wLen == 0u) {
        for (off = 0u; off < wLen; off += SPI_PAGE_SIZE, page++) {
            spi_flash_read_page_fast((uint32_t)page << 8, flash_page_buf);
            if (spi_flash_error) return 0u;
            dwc3_mem_write_page(DWC3_DMA_EP0_DATA + off, flash_page_buf);
        }
        ep0_state = EP0_DATA_IN;
        dwc3_ep0_start_trb(1, DWC3_DMA_EP0_DATA, wLen, DWC3_TRBCTL_CONTROL_DATA);
        return 1u;
    }
    if (bReq == FLASH_REQ_STATUS && in) {
        hid_cmd_buf[0] = 'O';
        hid_cmd_buf[1] = 'F';
        hid_cmd_buf[2] = FLASH_REQ_VERSION;
        hid_cmd_buf[3] = flash_update_state;
        put_le16(&hid_cmd_buf[4], flash_update_next);
        hid_cmd_buf[6] = 0u;
        hid_cmd_buf[7] = 0u;
        ep0_send(hid_cmd_buf, 8u, wLen);
        return 1u;
    }
    return 0u;
}
#endif

#pragma save
#pragma nogcse /* needs too much internal RAM with it, see Makefile */
static void ep0_handle_setup(void) {
    uint8_t bmReq = setup_pkt[0];
    uint8_t bReq  = setup_pkt[1];
    uint16_t wVal = ((uint16_t)setup_pkt[3] << 8) | setup_pkt[2];
    uint16_t wIdx = ((uint16_t)setup_pkt[5] << 8) | setup_pkt[4];
    uint16_t wLen = ((uint16_t)setup_pkt[7] << 8) | setup_pkt[6];
    uint16_t out_mps = usb_is_ss ? 512u : 64u;

    /* --- Standard Device/Interface Requests --- */
    if ((bmReq & USB_RT_TYPE_MASK) == USB_RT_TYPE_STD) {
        switch (bReq) {
            case USB_REQ_GET_DESCRIPTOR: {
                uint8_t dtype = (uint8_t)(wVal >> 8);
                uint8_t didx  = (uint8_t)(wVal & 0xFFu);
                if (dtype == USB_DT_DEVICE) {
                    if (usb_is_ss) ep0_send(desc_dev_usb3, sizeof(desc_dev_usb3), wLen);
                    else           ep0_send(desc_dev_usb2, sizeof(desc_dev_usb2), wLen);
                    return;
                } else if (dtype == USB_DT_CONFIG) {
                    ep0_begin(wLen);
                    uvc_put_config();
                    ep0_end();
                    return;
                } else if (dtype == USB_DT_BOS) {
                    ep0_send(desc_bos, sizeof(desc_bos), wLen);
                    return;
                } else if (dtype == USB_DT_STRING) {
                    if (didx == 0)      ep0_send(desc_str0, sizeof(desc_str0), wLen);
                    else if (didx == 1) ep0_send(desc_str1, sizeof(desc_str1), wLen);
                    else if (didx == 2) ep0_send(desc_str2, sizeof(desc_str2), wLen);
                    else if (didx == 3) {
                        if (flash_uid_valid) ep0_send(desc_str3_uid, DESC_STR3_UID_LEN, wLen);
                        else                 ep0_send(desc_str3, sizeof(desc_str3), wLen);
                    }
                    else goto stall;
                    return;
                } else if (dtype == USB_DT_HID_REPORT) {
                    ep0_send(desc_hid_report, sizeof(desc_hid_report), wLen);
                    return;
                }
                goto stall;
            }
            case USB_REQ_SET_ADDRESS:
                dwc3_set_address((uint8_t)(wVal & 0x7Fu));
                ep0_state = EP0_STATUS2_IN_WAIT;
                return;
            case USB_REQ_SET_CONFIG:
                usb_config_val = (uint8_t)(wVal & 0xFFu);
                audio_alt = 0u;
                if (usb_config_val == 1u) {
                    dwc3_ep_start_cfg();
                    dwc3_ep_bulk_in_cfg(DWC3_EP_BULK_IN_NUM, usb_is_ss ? 1024u : 512u, usb_is_ss ? 15u : 0u);
                    dwc3_ep_isoch_in_cfg(DWC3_EP_ISOCH_IN_NUM, 192u, 4u);
                    dwc3_ep_intr_in_cfg(DWC3_EP_HID_IN_NUM, 64u, 16u);
                }
                ep0_state = EP0_STATUS2_IN_WAIT;
                return;
            case USB_REQ_GET_CONFIG:
                hid_cmd_buf[0] = usb_config_val;
                ep0_send(hid_cmd_buf, 1, wLen);
                return;
            case USB_REQ_GET_INTERFACE:
                hid_cmd_buf[0] = (wIdx == USB_IF_UAC_AS) ? audio_alt : 0u;
                ep0_send(hid_cmd_buf, 1, wLen);
                return;
            case USB_REQ_GET_STATUS:
                hid_cmd_buf[0] = 0;
                hid_cmd_buf[1] = 0;
                ep0_send(hid_cmd_buf, 2, wLen);
                return;
            case USB_REQ_CLEAR_FEATURE:
#ifdef BOARD_MS2130S
                if ((bmReq & USB_RT_RECIP_MASK) == USB_RT_RECIP_EP && wIdx != USB_EP_HID_IN
                    && wIdx != USB_EP_VIDEO_IN && wIdx != USB_EP_AUDIO_IN) goto stall;
#endif
                if ((bmReq & USB_RT_RECIP_MASK) == USB_RT_RECIP_EP && wIdx == USB_EP_VIDEO_IN) {
                    uvc_stream_stop();
                    dwc3_ep_bulk_in_clear_halt(DWC3_EP_BULK_IN_NUM);
                } else if ((bmReq & USB_RT_RECIP_MASK) == USB_RT_RECIP_EP && wIdx == USB_EP_AUDIO_IN) {
                    audio_stream_stop();
                    /* Never issue a command while the async End Transfer is pending;
                     * the EPCMDCMPLT handler issues CLEARSTALL / re-arms instead. */
                    if (!dwc3_ep_isoch_in_is_ending()) {
                        dwc3_ep_cmd0(DWC3_EP_ISOCH_IN_PHYS, DWC3_DEPCMD_CLEARSTALL);
                    }
                } else if ((bmReq & USB_RT_RECIP_MASK) == USB_RT_RECIP_EP && wIdx == USB_EP_HID_IN) {
                    /* usbhid clears a halt after an error; resets the data toggle / seq num */
                    dwc3_ep_cmd0(DWC3_EP_HID_IN_PHYS, DWC3_DEPCMD_CLEARSTALL);
                }
                ep0_state = EP0_STATUS2_IN_WAIT;
                return;
            case USB_REQ_SET_INTERFACE:
#ifdef BOARD_MS2130S
                if (wIdx > USB_IF_HID || wVal > (wIdx == USB_IF_UAC_AS ? 1u : 0u)) goto stall;
#endif
                if (wIdx == USB_IF_UAC_AS) {
                    uint8_t new_alt = (uint8_t)(wVal & 0xFFu);
                    audio_alt = new_alt;
                    if (new_alt == 0u) {
                        ep5_start_pending = 0u;
                        audio_stream_stop();
                    } else if (!dwc3_ep_isoch_in_is_active() && !dwc3_ep_isoch_in_is_ending()) {
                        dwc3_ep_cmd0(DWC3_EP_ISOCH_IN_PHYS, DWC3_DEPCMD_CLEARSTALL);
                    }
                } else if ((bmReq & USB_RT_RECIP_MASK) == USB_RT_RECIP_EP && wIdx == USB_EP_HID_IN) {
                    /* usbhid clears a halt after an error; resets the data toggle / seq num */
                    dwc3_ep_cmd0(DWC3_EP_HID_IN_PHYS, DWC3_DEPCMD_CLEARSTALL);
                }
                ep0_state = EP0_STATUS2_IN_WAIT;
                return;
            case USB_REQ_SET_FEATURE:
            case USB_REQ_SET_ISOCH_DELAY:
                ep0_state = EP0_STATUS2_IN_WAIT;
                return;
            case USB_REQ_SET_SEL:
                ep0_pending_out = OUT_NONE;
                ep0_state = EP0_DATA_OUT;
                dwc3_ep0_start_trb(0, DWC3_DMA_EP0_DATA, out_mps, DWC3_TRBCTL_CONTROL_DATA);
                return;
            default:
                goto stall;
        }
    }

#ifdef BOARD_MS2130S
    if ((bmReq & USB_RT_TYPE_MASK) == USB_RT_TYPE_VENDOR) {
        if ((bmReq & USB_RT_RECIP_MASK) != USB_RT_RECIP_IF || wIdx != USB_IF_HID
            || !ep0_flash_request(bmReq & USB_RT_DIR_IN, bReq, wVal, wLen)) goto stall;
        return;
    }
#endif

    /* --- Class-Specific Interface Requests (UVC IF 0/1, UAC IF 2/EP 0x82 & HID IF 4) --- */
    if ((bmReq & USB_RT_TYPE_MASK) == USB_RT_TYPE_CLASS) {
        uint8_t iface = (uint8_t)(wIdx & 0xFFu);
        uint8_t cs    = (uint8_t)(wVal >> 8);

#ifdef BOARD_MS2130S
        if (iface >= USB_IF_HID && wIdx != USB_IF_HID && wIdx != USB_EP_AUDIO_IN) goto stall;
        /* ms213x_flash asks an S device for 64 bytes and gets the 9 there are */
        if (iface == USB_IF_HID && (bReq == HID_REQ_GET_REPORT || bReq == HID_REQ_SET_REPORT) &&
            (wVal != 0x0301u || wLen < 8u || (bReq == HID_REQ_SET_REPORT && wLen > 9u))) goto stall;
#endif
        if (iface == USB_IF_HID) {
            if (bReq == HID_REQ_GET_REPORT && (bmReq & USB_RT_DIR_IN)) {
                if (wLen > 8u) { /* host wants the report ID first (Windows, hidraw) */
                    hid_cmd_buf[0] = HID_REPORT_ID;
                    usb_hid_handle_get_report(&hid_cmd_buf[1]);
                    ep0_send(hid_cmd_buf, 9u, wLen);
                } else {
                    usb_hid_handle_get_report(hid_cmd_buf);
                    ep0_send(hid_cmd_buf, 8u, wLen);
                }
                return;
            }
            if (bReq == HID_REQ_SET_REPORT && !(bmReq & USB_RT_DIR_IN)) {
                hid_set_len = (wLen > 8u) ? 9u : 8u;
                ep0_pending_out = OUT_HID_SET;
                ep0_state = EP0_DATA_OUT;
                dwc3_ep0_start_trb(0, DWC3_DMA_EP0_DATA, out_mps, DWC3_TRBCTL_CONTROL_DATA);
                return;
            }
            if (bReq == HID_REQ_SET_IDLE || bReq == HID_REQ_SET_PROTOCOL) {
                ep0_state = EP0_STATUS2_IN_WAIT;
                return;
            }
        } else if (iface == USB_IF_UVC_VS) { /* UVC Video Streaming (VS_PROBE / VS_COMMIT) */
            if (cs == UVC_VS_PROBE_CONTROL || cs == UVC_VS_COMMIT_CONTROL) {
                if (bReq == UVC_SET_CUR && !(bmReq & USB_RT_DIR_IN)) {
                    ep0_pending_out = (cs == UVC_VS_COMMIT_CONTROL) ? OUT_UVC_COMMIT : OUT_UVC_PROBE;
                    ep0_state = EP0_DATA_OUT;
                    dwc3_ep0_start_trb(0, DWC3_DMA_EP0_DATA, out_mps, DWC3_TRBCTL_CONTROL_DATA);
                    return;
                }
                if ((bmReq & USB_RT_DIR_IN) && (bReq == UVC_GET_CUR || bReq == UVC_GET_MIN || bReq == UVC_GET_MAX || bReq == UVC_GET_DEF)) {
                    uvc_fill_probe(uvc_ctrl_buf, bReq);
                    ep0_send(uvc_ctrl_buf, UVC_PROBE_LEN, wLen);
                    return;
                }
                if (bReq == UVC_GET_LEN && (bmReq & USB_RT_DIR_IN)) {
                    uvc_ctrl_buf[0] = UVC_PROBE_LEN;
                    uvc_ctrl_buf[1] = 0;
                    ep0_send(uvc_ctrl_buf, 2u, wLen);
                    return;
                }
                if (bReq == UVC_GET_INFO && (bmReq & USB_RT_DIR_IN)) {
                    uvc_ctrl_buf[0] = 0x03; /* GET + SET supported */
                    ep0_send(uvc_ctrl_buf, 1u, wLen);
                    return;
                }
            }
        } else if (iface == USB_IF_UAC_AC) { /* UAC 1.0 Audio Control (Feature Unit ID 2 Mute + Volume) */
            if (cs == UAC_FU_VOLUME_CONTROL) {
                int16_t v;
                if (bReq == UVC_SET_CUR && !(bmReq & USB_RT_DIR_IN)) {
                    ep0_pending_out = OUT_UAC_VOLUME;
                    ep0_state = EP0_DATA_OUT;
                    dwc3_ep0_start_trb(0, DWC3_DMA_EP0_DATA, out_mps, DWC3_TRBCTL_CONTROL_DATA);
                    return;
                }
                if (bmReq & USB_RT_DIR_IN) {
                    if (bReq == UVC_GET_CUR)      v = audio_get_volume();
                    else if (bReq == UVC_GET_MIN) v = AUDIO_VOL_MIN;
                    else if (bReq == UVC_GET_MAX) v = 0;
                    else if (bReq == UVC_GET_RES) v = AUDIO_VOL_RES;
                    else goto stall;
                    put_le16(uvc_ctrl_buf, (uint16_t)v);
                    ep0_send(uvc_ctrl_buf, 2u, wLen);
                    return;
                }
            }
            if (cs == UAC_FU_MUTE_CONTROL) {
                if (bReq == UVC_SET_CUR && !(bmReq & USB_RT_DIR_IN)) {
                    ep0_pending_out = OUT_UAC_MUTE;
                    ep0_state = EP0_DATA_OUT;
                    dwc3_ep0_start_trb(0, DWC3_DMA_EP0_DATA, out_mps, DWC3_TRBCTL_CONTROL_DATA);
                    return;
                }
                if (bReq == UVC_GET_CUR && (bmReq & USB_RT_DIR_IN)) {
                    uvc_ctrl_buf[0] = audio_get_mute();
                    ep0_send(uvc_ctrl_buf, 1u, wLen);
                    return;
                }
            }
        } else if ((bmReq & USB_RT_RECIP_MASK) == USB_RT_RECIP_EP && wIdx == USB_EP_AUDIO_IN) {
            if (!(bmReq & USB_RT_DIR_IN) && bReq == UVC_SET_CUR) { /* SET_CUR sample rate (fixed 48 kHz) */
                ep0_pending_out = OUT_NONE;
                ep0_state = EP0_DATA_OUT;
                dwc3_ep0_start_trb(0, DWC3_DMA_EP0_DATA, out_mps, DWC3_TRBCTL_CONTROL_DATA);
                return;
            }
            if ((bmReq & USB_RT_DIR_IN) && bReq == UVC_GET_CUR) { /* GET_CUR sample rate -> 48000 Hz */
                uvc_ctrl_buf[0] = 0x80u;
                uvc_ctrl_buf[1] = 0xBBu;
                uvc_ctrl_buf[2] = 0x00u;
                ep0_send(uvc_ctrl_buf, 3u, wLen);
                return;
            }
        } else if (iface == USB_IF_UVC_VC) { /* UVC Video Control */
            uint8_t unit_id = (uint8_t)(wIdx >> 8);
            if (unit_id == UVC_PU_UNIT_ID) {
                if (bReq == UVC_SET_CUR && !(bmReq & USB_RT_DIR_IN)) {
                    if (cs == UVC_PU_BACKLIGHT_COMP || cs == UVC_PU_BRIGHTNESS
                        || cs == UVC_PU_CONTRAST || cs == UVC_PU_HUE
                        || cs == UVC_PU_SATURATION) {
                        ep0_pu_cs = cs;
                        ep0_pending_out = OUT_UVC_PU;
                        ep0_state = EP0_DATA_OUT;
                        dwc3_ep0_start_trb(0, DWC3_DMA_EP0_DATA, out_mps, DWC3_TRBCTL_CONTROL_DATA);
                        return;
                    }
                } else if (bmReq & USB_RT_DIR_IN) {
                    uint8_t n = uvc_pu_get(cs, bReq, uvc_ctrl_buf);
                    if (n > 0u) {
                        ep0_send(uvc_ctrl_buf, n, wLen);
                        return;
                    }
                }
            } else if (bReq == UVC_GET_CUR && (bmReq & USB_RT_DIR_IN)) { /* GET_CUR (e.g. error code) */
                uvc_ctrl_buf[0] = 0x00;
                ep0_send(uvc_ctrl_buf, 1u, wLen);
                return;
            }
        }
    }

stall:
    dwc3_ep0_stall();
    ep0_arm_setup();
}
#pragma restore

static void handle_dwc3_event(uint32_t ev) {
    if (ev & 1uL) {
        /* Device Event */
        uint8_t ev_type = (uint8_t)((ev >> 8) & 0x0Fu);
        if (ev_type == DWC3_DEVT_USBRST) {
            ep7_start_pending = 0u;
            ep5_start_pending = 0u;
            audio_alt = 0u;
#ifdef BOARD_MS2130S
            /* A page transfer must not span two host sessions. */
            flash_write_len = 0u;
            flash_update_abort();
#endif
            uvc_stream_stop();
            audio_stream_stop();
            dwc3_ep_bulk_in_reset_state();
            dwc3_ep_isoch_in_reset_state();
            dwc3_set_address(0u);
            usb_config_val = 0u;
            ep0_arm_setup();
        } else if (ev_type == DWC3_DEVT_CONNECTDONE) {
            uint8_t speed = (uint8_t)(dwc3_reg_read(DWC3_DSTS) & 0x07u);
            uint16_t mps = (speed == DWC3_DSTS_SUPERSPEED) ? 512u : 64u;
            usb_is_ss = (speed == DWC3_DSTS_SUPERSPEED) ? 1u : 0u;
            dwc3_ep0_cfg(0, mps, 1);
            dwc3_ep0_cfg(1, mps, 1);
            ep0_arm_setup();
        }
    } else {
        /* Endpoint Event */
        uint8_t ep = (uint8_t)((ev >> 1) & 0x1Fu);
        uint8_t ev_type = (uint8_t)((ev >> 6) & 0x0Fu);
        uint8_t ev_status = (uint8_t)((ev >> 12) & 0x0Fu);

        if (ep == DWC3_EP_ISOCH_IN_PHYS) { /* Isoch IN EP 0x82 (UAC Audio) */
            if (ev_type == DWC3_DEPEVT_EPCMDCMPLT) {
                uint8_t cmd_type = (uint8_t)((ev >> 24) & 0x0Fu);
                if (cmd_type == (uint8_t)DWC3_DEPCMD_ENDTRANSFER) {
                    dwc3_ep_isoch_in_on_cmd_complete();
                    if (audio_alt == 1u) {
                        if (ep5_start_pending) {
                            ep5_start_pending = 0u;
                            audio_stream_start(ep5_pending_uframe);
                        } else {
                            /* Guarantee DWC3 fires a fresh 16-bit uFrame XFERNOTREADY on next 1 ms poll */
                            dwc3_ep_cmd0(DWC3_EP_ISOCH_IN_PHYS, DWC3_DEPCMD_CLEARSTALL);
                        }
                    } else {
                        ep5_start_pending = 0u;
                    }
                }
            } else if (ev_type == DWC3_DEPEVT_XFERNOTREADY) { /* bits 31:16 = current uFrame */
                uint16_t uframe = (uint16_t)(ev >> 16);
                if (audio_alt == 1u) {
                    if (dwc3_ep_isoch_in_is_ending()) {
                        ep5_start_pending = 1u;
                        ep5_pending_uframe = uframe;
                    } else {
                        audio_on_xfer_not_ready(uframe);
                    }
                }
            } else if (ev_type == DWC3_DEPEVT_XFERCOMPLETE) {
                audio_on_xfer_complete();
            }
            return;
        }

        if (ep == DWC3_EP_BULK_IN_PHYS) { /* Bulk IN EP 0x83 (UVC Video) */
            if (ev_type == DWC3_DEPEVT_EPCMDCMPLT) {
                uint8_t cmd_type = (uint8_t)((ev >> 24) & 0x0Fu);
                if (cmd_type == (uint8_t)DWC3_DEPCMD_ENDTRANSFER) {
                    dwc3_ep_bulk_in_on_cmd_complete(DWC3_EP_BULK_IN_NUM);
                    uvc_on_ep7_cmd_complete();
                    if (ep7_start_pending) {
                        ep7_start_pending = 0u;
                        uvc_stream_start();
                    }
                }
            } else if (ev_type == DWC3_DEPEVT_XFERNOTREADY) {
                if (dwc3_ep_bulk_in_is_ending()) {
                    ep7_start_pending = 1u;
                } else {
                    uvc_stream_start();
                }
            } else if (ev_type == DWC3_DEPEVT_XFERCOMPLETE) {
                uvc_stream_on_xfer_complete();
            }
            return;
        }
        if (ep > 1u) return;

        if (ev_type == DWC3_DEPEVT_XFERCOMPLETE) {
            if (ep0_state == EP0_SETUP && ep == 0u) {
                ep0_setup_armed = 0;
                dwc3_mem_read_bytes(DWC3_DMA_EP0_SETUP, setup_pkt, 8u);
                ep0_handle_setup();
            } else if (ep0_state == EP0_DATA_IN && ep == 1u) {
                ep0_state = EP0_STATUS3_OUT_WAIT;
            } else if (ep0_state == EP0_DATA_OUT && ep == 0u) {
                if (ep0_pending_out == OUT_HID_SET) {
                    dwc3_mem_read_bytes(DWC3_DMA_EP0_DATA, hid_cmd_buf, hid_set_len);
#ifdef BOARD_MS2130S
                    /* Ignore invalid IDs instead of treating them as flash opcodes. */
                    if (hid_set_len == 8u || hid_cmd_buf[0] == HID_REPORT_ID) {
                        usb_hid_handle_set_report(&hid_cmd_buf[hid_set_len - 8u]);
                    }
#else
                    /* skip a leading report ID (no op code is 0x01) */
                    usb_hid_handle_set_report((hid_set_len > 8u && hid_cmd_buf[0] == HID_REPORT_ID)
                                              ? &hid_cmd_buf[1] : hid_cmd_buf);
#endif
#ifdef BOARD_MS2130S
                } else if (ep0_pending_out == OUT_FLASH_PAGE) {
                    /* a reset in between ends the update, which refuses the page */
                    dwc3_mem_read_page(DWC3_DMA_EP0_DATA, flash_page_buf);
                    flash_update_page((uint32_t)flash_update_next << 8, flash_page_buf, SPI_PAGE_SIZE, 1u);
#endif
                } else if (ep0_pending_out == OUT_UVC_PROBE || ep0_pending_out == OUT_UVC_COMMIT) {
                    uint8_t is_commit = (ep0_pending_out == OUT_UVC_COMMIT);
                    dwc3_mem_read_bytes(DWC3_DMA_EP0_DATA, uvc_ctrl_buf, UVC_PROBE_LEN);
                    uvc_apply_probe(uvc_ctrl_buf, is_commit);
                } else if (ep0_pending_out == OUT_UVC_PU) {
                    dwc3_mem_read_bytes(DWC3_DMA_EP0_DATA, uvc_ctrl_buf, 2u);
                    uvc_pu_set(ep0_pu_cs, uvc_ctrl_buf);
                } else if (ep0_pending_out == OUT_UAC_MUTE) {
                    dwc3_mem_read_bytes(DWC3_DMA_EP0_DATA, uvc_ctrl_buf, 1u);
                    audio_set_mute(uvc_ctrl_buf[0]);
                } else if (ep0_pending_out == OUT_UAC_VOLUME) {
                    dwc3_mem_read_bytes(DWC3_DMA_EP0_DATA, uvc_ctrl_buf, 2u);
                    audio_set_volume((int16_t)((uint16_t)uvc_ctrl_buf[0] | ((uint16_t)uvc_ctrl_buf[1] << 8)));
                }
                ep0_pending_out = OUT_NONE;
                ep0_state = EP0_STATUS3_IN_WAIT;
            } else if (ep0_state == EP0_STATUS_ACTIVE) {
                ep0_arm_setup();
            }
        } else if (ev_type == DWC3_DEPEVT_XFERNOTREADY) {
            if (ev_status == DWC3_DEPEVT_STATUS_CTRL_STS) {
                if (ep0_state == EP0_STATUS2_IN_WAIT && ep == 1u) {
                    ep0_state = EP0_STATUS_ACTIVE;
                    dwc3_ep0_start_trb(1, DWC3_DMA_EP0_DATA, 0u, DWC3_TRBCTL_CONTROL_STATUS2);
                } else if (ep0_state == EP0_STATUS3_OUT_WAIT && ep == 0u) {
                    ep0_state = EP0_STATUS_ACTIVE;
                    dwc3_ep0_start_trb(0, DWC3_DMA_EP0_DATA, 0u, DWC3_TRBCTL_CONTROL_STATUS3);
                } else if (ep0_state == EP0_STATUS3_IN_WAIT && ep == 1u) {
                    ep0_state = EP0_STATUS_ACTIVE;
                    dwc3_ep0_start_trb(1, DWC3_DMA_EP0_DATA, 0u, DWC3_TRBCTL_CONTROL_STATUS3);
                }
            }
        }
    }
}

static __xdata uint8_t in_usb_poll = 0;

void usb_hid_init(void) {
    evt_pos = 0;
    in_usb_poll = 0u;
    ep0_state = EP0_SETUP;
    ep0_setup_armed = 1; /* dwc3_core_init() arms initial SETUP TRB */
    ep0_pending_out = OUT_NONE;
    ep7_start_pending = 0u;
    ep5_start_pending = 0u;
    audio_alt = 0u;
    usb_is_ss = 0;
    usb_config_val = 0;
    build_serial_from_uid(); /* before dwc3_core_init(): the host reads iSerial during enumeration */
    uvc_init();
    dwc3_core_init();
}

uint8_t usb_hid_audio_alt(void) {
    return audio_alt;
}

#ifdef BOARD_MS2130S
uint8_t usb_hid_is_configured(void) {
    return usb_config_val == 1u;
}
#endif

#ifdef BOARD_MS2130S
/*
 * The controller's event buffer holds 64 events. A video start keeps the main loop busy for
 * more than 100 ms, and meanwhile two endpoints can add events about once a millisecond: audio
 * without a transfer, and video whose transfer waits for its first payload. Blocking waits
 * therefore call usb_hid_collect(), which moves the events to a queue and drops those two kinds
 * (the controller repeats the first, nothing uses the second). Before that the card once stopped
 * answering control requests at a video start with audio running.
 */
#define EVQ_LEN 32u
static __xdata uint32_t evq[EVQ_LEN];
static __xdata uint8_t  evq_head, evq_n;
static __xdata uint32_t evq_ev;
static __xdata uint16_t evq_cnt;
__xdata uint16_t usb_dbg_evt_max;     /* most event bytes found waiting (256 = full) */
__xdata uint8_t  usb_dbg_evq_lost;    /* events dropped because the queue was full */

static uint8_t evt_read(void) {
    evq_cnt = (uint16_t)dwc3_reg_read(DWC3_GEVNTCOUNT0) & 0xFFFCu;
    if (evq_cnt > usb_dbg_evt_max) usb_dbg_evt_max = evq_cnt;
    if (evq_cnt < 4u) return 0u;
    evq_ev = dwc3_mem_read32((uint16_t)(DWC3_DMA_EVT_BUF + evt_pos));
    evt_pos = (uint8_t)((evt_pos + 4u) & 0xFCu);
    dwc3_reg_write(DWC3_GEVNTCOUNT0, 4uL);
    /* Full: events were lost, perhaps a SETUP, and control transfers would stay dead. Let the
     * watchdog restart the firmware; its record then shows this loop. */
    if ((evq_cnt >= DWC3_DMA_EVT_SIZE - 4u || ((uint16_t)evq_ev & 0x0F01u) == 0x0B01u) && EA) {
        for (;;) { }
    }
    return 1u;
}

void usb_hid_collect(void) {
    uint8_t n;
    for (n = 0u; n < 64u && evt_read(); n++) {
        if (((uint16_t)evq_ev & 0x03FFu)
            == ((DWC3_EP_ISOCH_IN_PHYS << 1) | (DWC3_DEPEVT_XFERNOTREADY << 6))) continue;
        if (((uint16_t)evq_ev & 0x83FFu)    /* bit 15: a transfer is active */
            == (0x8000u | (DWC3_EP_BULK_IN_PHYS << 1) | (DWC3_DEPEVT_XFERNOTREADY << 6))) continue;
        if (evq_n == EVQ_LEN) {
            usb_dbg_evq_lost++;
            continue;
        }
        evq[(uint8_t)(evq_head + evq_n) & (EVQ_LEN - 1u)] = evq_ev;
        evq_n++;
    }
}

void usb_hid_poll(void) {
    uint8_t n;
    wd_feed();
    if (in_usb_poll) {
        usb_hid_collect();
        return;
    }
    in_usb_poll = 1u;
    for (n = 0u; n < 64u; n++) {
        if (evq_n) {
            evq_ev = evq[evq_head];
            evq_head = (evq_head + 1u) & (EVQ_LEN - 1u);
            evq_n--;
        } else if (!evt_read()) {
            break;
        }
        handle_dwc3_event(evq_ev);
    }
    in_usb_poll = 0u;
}
#else
void usb_hid_poll(void) {
    uint32_t cnt;
    /* SDCC 8051 functions are non-reentrant: guard against nested calls from event callbacks */
    if (in_usb_poll) return;
    in_usb_poll = 1u;
    cnt = dwc3_reg_read(DWC3_GEVNTCOUNT0) & 0xFFFCuL;
    while (cnt >= 4uL) {
        uint32_t ev = dwc3_mem_read32((uint16_t)(DWC3_DMA_EVT_BUF + evt_pos));
        evt_pos = (uint8_t)((evt_pos + 4u) & 0xFCu);
        dwc3_reg_write(DWC3_GEVNTCOUNT0, 4uL);
        handle_dwc3_event(ev);
        cnt -= 4uL;
    }
    in_usb_poll = 0u;
}
#endif
