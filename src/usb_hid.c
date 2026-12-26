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
#include "restart.h"
#endif
#include "hdmirx.h"
#include "nosig.h"
#include "video.h"
#include "settings.h"
#include "edid.h"
#include "reload.h"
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
#define USB_EP_AUDIO_IN         0x82u
#define USB_EP_VIDEO_IN         0x83u
#define USB_EP_HID_IN           0x84u

#define HID_REQ_GET_REPORT      0x01u
#define HID_REQ_SET_REPORT      0x09u
#define HID_REQ_SET_IDLE        0x0Au
#define HID_REQ_SET_PROTOCOL    0x0Bu

#define HID_OP_STATUS           0xA1u  /* open-ms2130 telemetry: A1 page -> resp = A1 page d0..d5 (see docs) */
#define HID_OP_CONFIG           0xA2u  /* open-ms2130 settings: A2 key set val -> resp = A2 key val known (see docs) */
#define HID_OP_EDID             0xA3u  /* open-ms2130 live/saved EDID: A3 sub ... (see hid_handle_edid) */
#define HID_OP_RELOAD           0xA4u  /* open-ms2130 restart through the ROM's flash loader: A4 go 'L' 'D' (see hid_handle_reload) */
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

static const __code uint8_t sample_rate_48k[3] = { 0x80, 0xBB, 0x00 }; /* 48000 Hz */

static const __code uint8_t desc_str0[4] = { 4, 0x03, 0x09, 0x04 };
/* The other strings are ASCII, ep0_send_str() makes UTF-16 of them */
static const __code char str_manufacturer[] = "open-ms2130";
#ifdef BOARD_MS2130S
static const __code char str_product[] = "MS2130S Capture";
#elif defined(BOARD_MS2131)
static const __code char str_product[] = "MS2131 Capture"; /* many programs show it after the manufacturer's */
#else
#define str_product str_manufacturer
#endif

/* --- HID & UVC Protocol State --- */

#define FLASH_SERIAL_ADDR 0xFC40uL /* MS2131 card serial number, see HID_OP_FLASH_ERASE */
#define FLASH_SERIAL_LEN  8u

static __xdata uint8_t flash_page_buf[SPI_PAGE_SIZE];
static __xdata uint8_t hid_resp_buf[8];
/* One report on the wire: Windows and Linux hidraw put the report ID in front of the
   8 data bytes (9 in all), libusb clients send and expect the 8 data bytes alone */
#define HID_REPORT_ID 0x01u
static __xdata uint8_t hid_cmd[9];
static __xdata uint8_t hid_set_len; /* data stage length of the pending SET_REPORT: 8 or 9 */
static __xdata uint8_t uvc_ctrl_buf[UVC_PROBE_LEN];
static __xdata uint8_t flash_uid[SPI_UID_LEN];
static __xdata uint8_t flash_uid_valid;
/* USB serial number: the SPI flash's 128-bit unique ID as 32 hex digits, or "00000001" without one */
static __xdata char serial[SPI_UID_LEN * 2u + 1u];
static __xdata uint32_t flash_write_addr;
static __xdata uint16_t flash_write_len;
static __xdata uint16_t flash_write_pos;
static __xdata uint8_t flash_update_on;   /* FLASH_REQ_BEGIN came, pages may be written */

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

static __xdata uint8_t evt_pos;
static __xdata uint8_t ep0_state = EP0_SETUP;
static __xdata uint8_t ep0_setup_armed;
static __xdata uint8_t ep0_pending_out = OUT_NONE;
static __xdata uint8_t ep0_pu_cs;
static __xdata uint8_t usb_is_ss;

uint8_t usb_hid_is_superspeed(void) {
    return usb_is_ss;
}
static __xdata uint8_t usb_config_val;
static __xdata uint8_t audio_alt;
#ifdef BOARD_MS2130S
static __xdata uint8_t ep5_wants_start;    /* usb_hid_drain() took an XFERNOTREADY of the audio endpoint */
#endif
static __xdata uint8_t ep7_start_pending;
static __xdata uint8_t ep5_start_pending;
static __xdata uint16_t ep5_pending_uframe;
static __xdata uint8_t setup_pkt[8];

/* 9: page 3 bFrameIndex numbers the 11-size list (1 = 1920x1080 .. 11 = 640x480, uvc.c)
 * 10: HPD policy (HID_CFG_HPD_ON_STREAM; page 4 d5 b4/b5)
 * 11: input fit / OUT OF RANGE (HID_CFG_FIT, pages 15/16, page 0 b4 also = OUT OF RANGE screen)
 * 12: page 3 bFrameIndex 12..14 = 640x360, 384x216, 320x240 (small sizes after stock's 11)
 * 14: page 3 bFrameIndex 15 = 2560x1440
 * 15: first-copy search (HID_CFG_FIRST_COPY)
 * 16: fast SDRAM clock (HID_CFG_FAST_SDRAM; page 9 d3)
 * 17: page 17 (TMDS errors per channel)
 * 18: 88.2 / 96 kHz HDMI audio (page 14 d3 b1 is set above 96 kHz only)
 * 19: HID_OP_RELOAD; page 4 d4 b2 = this build can restart through the ROM's flash loader (hosts test the bit) */
#define HID_STATUS_PROTO_VER    19u
#define HID_STATUS_NUM_PAGES    18u
#define HID_BUILD_RELOAD        0x04u  /* page 4 d4 b2 */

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
#define HID_CFG_FAST_SDRAM      0x09u  /* 1 = 282 MHz SDRAM clock for 2560x1440 with low latency, if the chip passed the test at boot
                                        * (which needs the saved key 0x89 = 1), 0 = 210 */
#define HID_CFG_PATTERN         0x0Au  /* live only: 0 = off, 1..17 = pattern generator code + 1 in the capture of a locked input */
#define HID_CFG_BLANK           0x0Bu  /* live only: bits 2:0 = 0 off, 1..5 black/white/red/green/blue; bit 4 = HDMI OUT,
                                        * bit 5 = USB capture (neither = both); bit 6 = their audio too. Read back:
                                        * what is blanked now, and bit 7 = this chip has an HDMI OUT */
#define HID_CFG_SAVED           0x80u
#define HID_CFG_RESET_SAVED     0xFEu  /* set: clear every saved default; value = settings store state */

static void put_le24(__xdata uint8_t *p, uint32_t v) {
    LE16(p) = (uint16_t)v;
    p[2] = (uint8_t)(v >> 16);
}

/*
 * Live signal telemetry, one 6-byte page per SET/GET_REPORT pair (all values LE):
 *   0 signal : d0 flags (b0 HDMI locked, b1 +5V, b2 TMDS clk stable, b3 UVC streaming,
 *              b4 NO SIGNAL screen active, b5 USB SuperSpeed, b6 UAC streaming,
 *              b7 aspect pillarbox), d1..2 input width, d3..4 input height, d5 AVI colorspace
 *   1 timing : d0..3 input frame period (24 MHz ticks, 0 = unknown), d4..5 raw CKM TMDS rate
 *   2 audio  : d0..3 detected HDMI sample rate (Hz), d4 UAC mute, d5 UAC alt setting
 *   3 output : d0 UVC format index (1 YUY2, 2 MJPEG, MS2130S also 3 NV12, 4 RGB24), d1 frame size
 *              (1..15 = the MS2130's MJPEG bFrameIndex, 16 = 3840x2160, 17 = 4096x2160), d2..5
 *              interval (100 ns)
 *   4 info   : d0 protocol version, d1 page count, d2 flash UID valid,
 *              d3 settings (b0 low-latency single-buffer FRC), d4 build (b0 git dirty, b1 git ID valid,
 *              protocol >= 19: b2 HID_OP_RELOAD works in this build),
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
 *              d3 health (b0 RX audio FIFO wedged, b1 HDMI rate > 48 kHz = unsupported; protocol >= 18:
 *              88.2 / 96 kHz are resampled to 48 kHz and b1 is set above 96 kHz only, which stays unsupported),
 *              d4 FIFO wedge recoveries, d5 raw 0xE27C RX audio FIFO status
 *  15 fit    : (protocol >= 11) d0 input state for the committed mode (VID_IN_*: 0 no signal,
 *              1 live, 2 live fitted, 3 OUT OF RANGE size, 4 OUT OF RANGE bandwidth), d1 b0 fit
 *              policy on, b1 OUT OF RANGE screen shown, b2 clock but no frames, d2..3 stored SDRAM width, d4..5 unfitted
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
                LE16(&d[1]) = w;
                LE16(&d[3]) = h;
            }
            d[5] = hdmirx_get_colorspace();
            break;
        case 1u:
            LE32(&d[0]) = hdmirx_get_frame_ticks();
            LE16(&d[4]) = hdmirx_get_clk_raw();
            break;
        case 2u:
            LE32(&d[0]) = audio_get_rate();
            d[4] = audio_get_mute();
            d[5] = audio_alt;
            break;
        case 3u:
            d[0] = uvc_state.format_index;
            d[1] = uvc_get_size_id();
            LE32(&d[2]) = uvc_state.frame_interval;
            break;
        case 4u:
            d[0] = HID_STATUS_PROTO_VER;
            d[1] = HID_STATUS_NUM_PAGES;
            d[2] = flash_uid_valid;
            d[3] = video_get_low_latency();
            d[4] = (uint8_t)((FW_GIT_DIRTY ? 0x01u : 0u) | (FW_GIT_VALID ? 0x02u : 0u) | HID_BUILD_RELOAD);
            d[5] = (uint8_t)(edid_live_source() | (edid_has_saved() ? 0x04u : 0u)
                             | (hdmirx_hpd_pending() ? 0x08u : 0u)
                             | (hdmirx_get_hpd_policy() ? 0x10u : 0u)
                             | (hdmirx_get_hpd_level() ? 0x20u : 0u));
            break;
        case 5u:
        case 6u:
        case 10u:
            w = (page == 5u) ? 0u : (page == 6u) ? 6u : 12u;
            for (i = 0u; i < 6u && (uint8_t)w < SPI_UID_LEN; i++) d[i] = flash_uid[(uint8_t)w++];
            break;
        case 7u:
            put_le24(&d[0], video_get_jpeg_last());
            put_le24(&d[3], video_get_jpeg_avg());
            break;
        case 8u:
            d[0] = video_get_pclk_div();
            LE16(&d[1]) = video_get_htot();
            LE16(&d[3]) = video_get_vtot();
            d[5] = video_is_live();
            break;
        case 9u:
            put_le24(&d[0], video_get_jpeg_peak());
            d[3] = video_get_sdram_clock();
            break;
        case 11u:
            LE32(&d[0]) = FW_GIT_HASH;
            LE16(&d[4]) = FW_GIT_COUNT;
            break;
        case 12u:
            d[0] = settings_state();
            LE16(&d[1]) = settings_slots_used();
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
            LE16(&d[0]) = (uint16_t)audio_get_volume();
            d[2] = audio_get_gain();
            d[3] = audio_get_health();
            d[4] = aud_dbg_recovers;
            d[5] = audio_get_fifo_sts();
            break;
        case 15u:
            d[0] = video_get_input_state();
            d[1] = (uint8_t)(video_get_fit()
                   | ((nosig_is_active() && nosig_shown_message() == NOSIG_MSG_OUT_OF_RANGE) ? 0x02u : 0u)
                   | (hdmi_dbg_no_frames ? 0x04u : 0u));
            LE16(&d[2]) = video_get_mem_w();
            LE16(&d[4]) = video_get_sdram_load();
            break;
        case 16u:
            hdmirx_get_raw_size(&w, &h);
            LE16(&d[0]) = w;
            LE16(&d[2]) = h;
            LE16(&d[4]) = hdmirx_get_input_htot();
            break;
        case 17u:
            hdmirx_get_link_errors((__xdata uint16_t *)d);
            break;
        default:
            break;
    }
}

static uint8_t hex_digit(uint8_t v) {
    v &= 0x0Fu;
    return (v < 10u) ? v + '0' : v + ('A' - 10);
}

static void build_serial_from_uid(void) {
    __xdata char *s = serial;
    uint8_t i;

    flash_uid_valid = spi_flash_read_uid(flash_uid);
    if (flash_uid_valid) {
        for (i = 0u; i < SPI_UID_LEN; i++) {
            *s++ = hex_digit(flash_uid[i] >> 4);
            *s++ = hex_digit(flash_uid[i]);
        }
    } else {
        for (i = 0u; i < SPI_UID_LEN; i++) flash_uid[i] = 0u;
        for (i = 0u; i < 7u; i++) *s++ = '0';
        *s++ = '1';
    }
    *s = 0;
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
#ifndef BOARD_MS2130S    /* no blank or pattern there: "unknown" */
/* Blank (HID_CFG_BLANK): one colour for HDMI OUT, the USB capture, or both, with or without their
 * audio. Never saved. hid_blank is what is in force, in the key's own layout. */
#define HID_BLANK_COLOUR    0x07u
#define HID_BLANK_OUT       0x10u
#define HID_BLANK_CAPTURE   0x20u
#define HID_BLANK_MUTE      0x40u
#ifdef BOARD_MS2131
#define HID_BLANK_HAS_OUT   0x80u
#else
#define HID_BLANK_HAS_OUT   0x00u
#endif
static __xdata uint8_t hid_blank;

static void hid_set_blank(uint8_t v) {
    uint8_t colour = v & HID_BLANK_COLOUR;
    uint8_t cap, mute;

    if (colour > 5u) colour = 1u;
#ifndef BOARD_MS2131
    /* No HDMI OUT here. Asked for that side alone, nothing changes: what is blanked stays blanked */
    if (colour && (v & (HID_BLANK_OUT | HID_BLANK_CAPTURE)) == HID_BLANK_OUT) return;
#endif
    if (!(v & (HID_BLANK_OUT | HID_BLANK_CAPTURE))) v |= HID_BLANK_OUT | HID_BLANK_CAPTURE;
#ifndef BOARD_MS2131
    v &= (uint8_t)~HID_BLANK_OUT;
#endif
    if (colour == 0u || !(v & (HID_BLANK_OUT | HID_BLANK_CAPTURE))) v = 0u;
    hid_blank = v ? ((v & (HID_BLANK_OUT | HID_BLANK_CAPTURE | HID_BLANK_MUTE)) | colour) : 0u;
    cap = (hid_blank & HID_BLANK_CAPTURE) ? colour : 0u;
    mute = (hid_blank & HID_BLANK_MUTE) ? 1u : 0u;
    video_set_blank(cap);
    audio_set_blank_mute((cap && mute) ? ((hid_blank & HID_BLANK_OUT) ? 2u : 1u) : 0u);
#ifdef BOARD_MS2131
    hdmitx_set_blank((hid_blank & HID_BLANK_OUT) ? colour : 0u, mute);
#endif
}
#endif

static void hid_handle_config(uint8_t key, uint8_t set, uint8_t val) {
    uint8_t field = 0xFFu;
    uint8_t res = SETTINGS_OK;

    hid_resp_buf[0] = HID_OP_CONFIG;
    hid_resp_buf[1] = key;
    hid_resp_buf[2] = 0u;
    hid_resp_buf[3] = 1u;
    hid_resp_buf[4] = SETTINGS_OK;

    switch (key) {
#ifndef BOARD_MS2130S   /* its video driver doesn't have it: answer "unknown", as below */
        case HID_CFG_LOW_LATENCY:
            if (set) video_set_low_latency(val);
            hid_resp_buf[2] = video_get_low_latency();
            return;
#endif
        case HID_CFG_PILLARBOX:
            if (set) uvc_set_pillarbox(val);
            hid_resp_buf[2] = uvc_get_pillarbox();
            return;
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
        case HID_CFG_FAST_SDRAM:
            if (set) video_set_fast_sdram(val);
            hid_resp_buf[2] = video_get_fast_sdram();
            return;
        case HID_CFG_PATTERN:
            if (set) video_set_pattern(val);
            hid_resp_buf[2] = video_get_pattern();
            return;
        case HID_CFG_BLANK:
            if (set) hid_set_blank(val);
            hid_resp_buf[2] = hid_blank | HID_BLANK_HAS_OUT;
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
        case HID_CFG_SAVED | HID_CFG_PILLARBOX:   field = SETTING_PILLARBOX;   break;
        case HID_CFG_SAVED | HID_CFG_FORCE_USB2:  field = SETTING_FORCE_USB2;  break;
        case HID_CFG_SAVED | HID_CFG_HPD_ON_STREAM: field = SETTING_HPD_ON_STREAM; break;
#ifndef BOARD_MS2130S
        case HID_CFG_SAVED | HID_CFG_FIT:           field = SETTING_FIT;           break;
        case HID_CFG_SAVED | HID_CFG_FIRST_COPY:    field = SETTING_FIRST_COPY;    break;
        case HID_CFG_SAVED | HID_CFG_FAST_SDRAM:    field = SETTING_FAST_SDRAM;    break;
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
static void hid_handle_edid(void) {
    uint8_t sub = hid_cmd[1];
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
            edid_stage(hid_cmd[2], &hid_cmd[3], 5u);
            hid_resp_buf[2] = hid_cmd[2];
            break;
        case 0x02u:
            hid_resp_buf[2] = hid_cmd[2];
            hdmirx_read_edid(hid_cmd[2], &hid_resp_buf[3], 5u);
            break;
        case 0x03u:
            hid_resp_buf[2] = edid_apply(hid_cmd[2]);
            hid_resp_buf[3] = edid_live_source();
            hid_resp_buf[4] = edid_has_saved();
            break;
        case 0x04u:
            hid_resp_buf[2] = hid_cmd[2];
            for (i = 0; i < 5u; i++) hid_resp_buf[3u + i] = edid_staged_byte((uint8_t)(hid_cmd[2] + i));
            break;
        default:
            hid_resp_buf[0] = 0u; /* unknown sub-op */
            break;
    }
}

/*
 * HID_OP_RELOAD: restart through the mask ROM's flash loader, which loads the image in the SPI
 * flash again. What a replug does, without the replug (src/reload.c). On both boards: the two
 * CODE addresses it needs were measured on an MS2131, and the same two work on an MS2130.
 *   A4 go 'L' 'D' -> A4 go result
 *   go = 0 only checks; go = 1 with result 0 starts the reload. The two letters keep a stray
 *   or foreign report from starting one.
 *   result: RELOAD_OK, or why not (RELOAD_ERR_*).
 * The reload does not run from here: the host first reads this answer (GET_REPORT), and
 * usb_hid_poll() leaves once that transfer is complete. Any other SET_REPORT before that calls
 * it off. The card then leaves USB and comes back with the new firmware about a second
 * later (measured on an MS2131), or as the ROM's own device (534d:2130) if the loader does not
 * accept the image, e.g. for a wrong checksum.
 *
 * Before it agrees, the firmware looks at the image in the flash, because a reload into an
 * image without the hand-over catch (src/reload_catch.c: an older release) ends in a card that
 * hangs until a replug: the image must have its magic, reach past the catch, and have the same
 * bytes there as this firmware. The checksums are left to the loader: with a wrong one the
 * card is still reachable over USB.
 */
#define RELOAD_OK            0u
#define RELOAD_ERR_BOARD     1u /* not in this build (earlier MS2130S builds) */
#define RELOAD_ERR_KEY       2u /* not 'L' 'D', or go is not 0 or 1 */
#define RELOAD_ERR_NO_IMAGE  3u /* the flash does not start with an image header */
#define RELOAD_ERR_NO_CATCH  4u /* the image in the flash has no hand-over catch */
#define RELOAD_ERR_STATE     5u /* 0xFF10 is not 2: the chip would not switch to its ROM (see ROADMAP.md).
                                * MS2130S: the firmware is still writing its header back after a start */

#define FLASH_HEADER_LEN 0x30u
#define REG_ROM_SWITCH_OK 0xFF10u
#ifndef RELOAD_CATCH_CODE       /* tests/usb_hid_test.c has its own */
#define RELOAD_CATCH_CODE ((const __code uint8_t *)RELOAD_CATCH_ADDR)
#endif

enum { RELOAD_IDLE = 0, RELOAD_ARMED, RELOAD_ANSWERED };
static __xdata uint8_t reload_state;

#ifndef BOARD_MS2130S
static uint8_t reload_check(void) {
    uint8_t i;
    if (XREG(REG_ROM_SWITCH_OK) != 0x02u) return RELOAD_ERR_STATE;
    flash_write_len = 0u; /* flash_page_buf is used here */
    spi_flash_read(0uL, flash_page_buf, 4u);
    if (flash_page_buf[0] != 0x3Cu || flash_page_buf[1] != 0xC3u) return RELOAD_ERR_NO_IMAGE;
    /* code length, big-endian: the catch is CODE RELOAD_CATCH_ADDR .. + RELOAD_CATCH_LEN - 1 */
    if ((uint16_t)(((uint16_t)flash_page_buf[2] << 8) | flash_page_buf[3]) < (uint16_t)(RELOAD_CATCH_ADDR + RELOAD_CATCH_LEN))
        return RELOAD_ERR_NO_CATCH;
    spi_flash_read((uint32_t)FLASH_HEADER_LEN + RELOAD_CATCH_ADDR, flash_page_buf, RELOAD_CATCH_LEN);
    for (i = 0u; i < RELOAD_CATCH_LEN; i++) {
        if (flash_page_buf[i] != RELOAD_CATCH_CODE[i]) return RELOAD_ERR_NO_CATCH;
    }
    return RELOAD_OK;
}
#else
/* The ROM checks the rest. No image needs special code here: the ROM is entered by a reset (restart.c).
 * In the first seconds of a run the header is still cleared (trial boot): not now, but soon. */
static uint8_t reload_check(void) {
    if (trial_dbg_state >= TRIAL_WAIT && trial_dbg_state <= TRIAL_WRITE) return RELOAD_ERR_STATE;
    flash_write_len = 0u; /* flash_page_buf is used here */
    spi_flash_read(0uL, flash_page_buf, 2u);
    if (spi_flash_error || flash_page_buf[0] != 0x3Cu || flash_page_buf[1] != 0xC3u) return RELOAD_ERR_NO_IMAGE;
    return RELOAD_OK;
}
#endif

/* The host has taken an answer (GET_REPORT): a reload that was agreed to may run */
static void reload_answer_read(void) {
    if (reload_state == RELOAD_ARMED) reload_state = RELOAD_ANSWERED;
}

static void hid_handle_reload(void) {
    uint8_t r = RELOAD_ERR_KEY;
    hid_resp_buf[0] = HID_OP_RELOAD;
    hid_resp_buf[1] = hid_cmd[1];
    if (hid_cmd[1] <= 1u && hid_cmd[2] == 'L' && hid_cmd[3] == 'D') {
        r = reload_check();
        if (r == RELOAD_OK && hid_cmd[1]) reload_state = RELOAD_ARMED;
    }
    hid_resp_buf[2] = r;
}

/* The answer to a read starts with the request's op code and address */
static void hid_resp_head(void) {
    hid_resp_buf[0] = hid_cmd[0];
    hid_resp_buf[1] = hid_cmd[1];
    hid_resp_buf[2] = hid_cmd[2];
}

/* 24-bit flash address of a flash read or write request */
static uint32_t hid_flash_addr(void) {
    return ((uint32_t)hid_cmd[2] << 16) | (uint16_t)(((uint16_t)hid_cmd[3] << 8) | hid_cmd[4]);
}

/* Erase the firmware image area */
static void flash_erase_image(void) {
#ifdef BOARD_MS2130S
    flash_update_begin();
#else
    /* An MS2131 keeps the card's own serial number in this area, after the code: one
       digit (0..9) per byte at FLASH_SERIAL_ADDR. Put it back after the erase. Anything
       else found there (blank flash, code) is left erased. */
    uint8_t keep = 1u;
    uint8_t i;
    spi_flash_read(FLASH_SERIAL_ADDR, flash_page_buf, FLASH_SERIAL_LEN);
    for (i = 0u; i < FLASH_SERIAL_LEN; i++) {
        if (flash_page_buf[i] > 9u) keep = 0u;
    }
    /* With a settings store (flash >= 128 KB) only the 64 KB block holding the image
       (max 0x10000 bytes) is erased, so saved settings at 0x10000 survive a reflash */
    if (settings_state() != SETTINGS_ST_DISABLED) spi_flash_block_erase(0x000000uL);
    else spi_flash_chip_erase();
    if (keep) spi_flash_write_page(FLASH_SERIAL_ADDR, flash_page_buf, FLASH_SERIAL_LEN);
#endif
    flash_write_len = 0u; /* flash_page_buf was used here */
}

#pragma save
#pragma nogcse /* needs too much internal RAM with it, see Makefile */
static void hid_handle_set_report(void) {
    uint8_t op = hid_cmd[0];
    uint8_t i;
    uint16_t addr16 = ((uint16_t)hid_cmd[1] << 8) | hid_cmd[2];
    uint16_t len = ((uint16_t)hid_cmd[5] << 8) | hid_cmd[6];

    reload_state = RELOAD_IDLE; /* any request calls off a reload that has not started */
    switch (op) {
        case HID_OP_STATUS: /* Telemetry: A1 page -> resp[0..7] */
            hid_fill_status(hid_cmd[1]);
            break;

        case HID_OP_CONFIG: /* Settings: A2 key set val -> resp = A2 key value known result */
            hid_handle_config(hid_cmd[1], hid_cmd[2], hid_cmd[3]);
            break;

        case HID_OP_EDID: /* Live/saved EDID: A3 sub ... (see hid_handle_edid) */
            hid_handle_edid();
            break;

        case HID_OP_RELOAD: /* Restart through the ROM's flash loader: A4 go 'L' 'D' -> resp = A4 go result */
            hid_handle_reload();
            break;

        case HID_OP_READ_XDATA: /* Read XDATA: B5 hi lo -> resp[3] */
            hid_resp_head();
#ifdef BOARD_MS2130S
            /* Four bytes, like stock. HDMI core registers share one 32-bit read latch that
             * byte 0 loads, so load it from the register asked for first. */
            if ((hid_cmd[1] & 0xF0u) == 0xE0u) (void)XREG(addr16 & 0xFFFCu);
            for (i = 0u; i < 4u; i++) hid_resp_buf[3u + i] = XREG(addr16 + i);
            hid_resp_buf[7] = 0u;
#else
            hid_resp_buf[3] = XREG(addr16);
#endif
            break;

        case HID_OP_WRITE_XDATA: /* Write XDATA: B6 hi lo val */
#ifdef BOARD_MS2130S
            if (addr16 == 0xFFFFu) {    /* the MS2130's 8051 reset, which this chip doesn't have */
                restart_request(hid_cmd[3]);
                break;
            }
#endif
            XREG(addr16) = hid_cmd[3];
            break;

        case HID_OP_READ_SFR: /* Read SFR: C5 sfr -> resp[2] */
            hid_resp_head();
            hid_resp_buf[2] = read_sfr_by_addr(hid_cmd[1]);
            break;

        case HID_OP_WRITE_SFR: /* Write SFR: C6 sfr val */
            write_sfr_by_addr(hid_cmd[1], hid_cmd[2]);
            break;

        case HID_OP_DBG_DWC3_REG: /* Read-only debug: 32-bit DWC3 core register */
        case HID_OP_DBG_DWC3_MEM: /* Read-only debug: 32-bit word of DWC3 SRAM (TRBs, events, buffers) */
            hid_resp_head();
            LE32(&hid_resp_buf[3]) = (op == HID_OP_DBG_DWC3_REG) ? dwc3_reg_read(addr16) : dwc3_mem_read32(addr16);
            break;

        case HID_OP_DBG_CODE: /* Read-only debug: 5 bytes of 8051 CODE memory as the CPU sees it */
            hid_resp_head();
            for (i = 0u; i < 5u; i++) {
                hid_resp_buf[3u + i] = ((const __code uint8_t *)0)[(uint16_t)(addr16 + i)];
            }
            break;

        case HID_OP_DBG_SPI: /* Read-only debug: raw SPI ID/status/SFDP transaction */
            hid_resp_buf[0] = op;
            if (!spi_flash_raw_read(&hid_cmd[2], hid_cmd[1] > 4u ? 0u : hid_cmd[1], hid_cmd[6], &hid_resp_buf[1], 7u)) {
                for (i = 1u; i < 8u; i++) hid_resp_buf[i] = 0u;
                hid_resp_buf[0] = 0u; /* rejected */
            }
            break;

        case HID_OP_FLASH_READ: /* Read SPI flash */
            if (hid_cmd[1] == 0x01) {
                if (len > SPI_PAGE_SIZE) len = SPI_PAGE_SIZE;
                spi_flash_read(hid_flash_addr(), flash_page_buf, len);
            } else if (hid_cmd[1] == 0x00) {
                for (i = 0u; i < 8u; i++) {
                    hid_resp_buf[i] = (len < SPI_PAGE_SIZE) ? flash_page_buf[len] : 0xFF;
                    len++;                          /* here an offset, not a length */
                }
            }
            break;

        case HID_OP_FLASH_WRITE: /* Write SPI flash */
            if (hid_cmd[1] == 0x01) {
                flash_write_addr = hid_flash_addr();
                flash_write_len = len;
                if (flash_write_len > SPI_PAGE_SIZE) flash_write_len = SPI_PAGE_SIZE;
                flash_write_pos = 0;
            } else if (hid_cmd[1] == 0x00) {
                for (i = 0u; i < 6u && flash_write_pos < flash_write_len; i++) {
                    flash_page_buf[flash_write_pos++] = hid_cmd[2 + i];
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

        case HID_OP_FLASH_ERASE: /* Erase the firmware image area (ms213x_flash -w) */
            flash_erase_image();
            break;

        default:
            break;
    }
}

#pragma restore

static void ep0_arm_setup(void) {
    ep0_state = EP0_SETUP;
    ep0_pending_out = OUT_NONE;
    if (!ep0_setup_armed) {
        ep0_setup_armed = 1;
        dwc3_ep0_start_trb(0, DWC3_DMA_EP0_SETUP, 8u, DWC3_TRBCTL_CONTROL_SETUP);
    }
}

#ifdef BOARD_MS2130S
/*
 * While video and sound stream over USB 3.0, a control transfer at the wrong moment made the controller miss
 * audio packets (2 ms lost per gap, ~10 times a second at 1000 requests a second). It depends on the
 * microframe in which the data stage starts: from microframe 0 of the 8 per audio packet there was no loss,
 * from 3 or 4 it was 40 to 60 gaps a second. So wait for microframe 0, 1 ms at most.
 */
__xdata uint8_t usb_dbg_ep0_late;    /* data stages started without their microframe */

static void ep0_wait_slot(void) {
    static __xdata uint8_t n;
    if (!usb_is_ss || !audio_is_streaming() || !uvc_is_streaming()) return;
    for (n = 60u; n; n--)
        if (((uint8_t)dwc3_uframe() & 7u) == 0u) return;
    usb_dbg_ep0_late++;
}
#else
#define ep0_wait_slot()
#endif

/*
 * EP0 IN data stage: bytes go into DWC3 DMA RAM in 4-byte LE words, the first 1 KB to
 * DWC3_DMA_EP0_DATA, the rest (UVC config descriptors) to DWC3_DMA_EP0_DATA2 (chained TRB).
 * ep0_begin(), ep0_put*(), ep0_end() starts the transfer. Bytes past the request's wLength are dropped.
 */
static __xdata uint16_t ep0_pos, ep0_lim;
static __xdata uint8_t  ep0_word[4];

static void ep0_begin(void) {
    ep0_pos = 0u;
    ep0_lim = LE16(&setup_pkt[6]);           /* wLength */
    if (ep0_lim > DWC3_DMA_EP0_MAXLEN + DWC3_DMA_EP0_LEN2) ep0_lim = DWC3_DMA_EP0_MAXLEN + DWC3_DMA_EP0_LEN2;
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
        ep0_wait_slot();
        dwc3_ep0_start_trb(1, DWC3_DMA_EP0_DATA, len, DWC3_TRBCTL_CONTROL_DATA);
    }
}

/* Data stage to the host: len bytes from CODE or XDATA (a generic pointer) */
static void ep0_send(const uint8_t *src, uint8_t len) {
    ep0_begin();
    ep0_put_bytes(src, len);
    ep0_end();
}

/* The low len (1 or 2) bytes of a value */
static void ep0_send_val(uint16_t v, uint8_t len) {
    ep0_begin();
    ep0_put((uint8_t)v);
    if (len > 1u) ep0_put((uint8_t)(v >> 8));
    ep0_end();
}

/* A string descriptor */
static void ep0_send_str(const char *str) {
    uint8_t n = 0u;
    while (str[n]) n++;
    ep0_begin();
    ep0_put((uint8_t)(2u + 2u * n));
    ep0_put(USB_DT_STRING);
    while (n--) ep0_put16((uint8_t)*str++);
    ep0_end();
}

/* Data stage from the host; out = what to do with the data (OUT_*) */
static void ep0_receive(uint8_t out) {
    ep0_pending_out = out;
    ep0_state = EP0_DATA_OUT;
    ep0_wait_slot();
    /* Whole packets: a flash page is a short 512-byte packet, or four of 64 */
    dwc3_ep0_start_trb(0, DWC3_DMA_EP0_DATA, usb_is_ss ? 512u : (out == OUT_FLASH_PAGE) ? 256u : 64u,
                       DWC3_TRBCTL_CONTROL_DATA);
}

#pragma save
#pragma nogcse /* needs too much internal RAM with it, see Makefile */
/* Standard requests. Returns 0 to stall. */
static uint8_t ep0_std_request(void) {
    uint8_t  value  = setup_pkt[2];                 /* wValue, low byte */
    uint16_t wIndex = LE16(&setup_pkt[4]);
    uint8_t  ep     = 0u;                           /* endpoint address if the recipient is one */

    if ((setup_pkt[0] & USB_RT_RECIP_MASK) == USB_RT_RECIP_EP && setup_pkt[5] == 0u) ep = setup_pkt[4];

    switch (setup_pkt[1]) {
        case USB_REQ_GET_DESCRIPTOR:
            switch (setup_pkt[3]) {
                case USB_DT_DEVICE:
                    ep0_send(usb_is_ss ? desc_dev_usb3 : desc_dev_usb2, sizeof(desc_dev_usb2));
                    return 1u;
                case USB_DT_CONFIG:
                    ep0_begin();
                    uvc_put_config();
                    ep0_end();
                    return 1u;
                case USB_DT_BOS:
                    ep0_send(desc_bos, sizeof(desc_bos));
                    return 1u;
                case USB_DT_STRING:
                    if (value == 0u)      ep0_send(desc_str0, sizeof(desc_str0));
                    else if (value == 1u) ep0_send_str(str_manufacturer);
                    else if (value == 2u) ep0_send_str(str_product);
                    else if (value == 3u) ep0_send_str(serial);
                    else return 0u;
                    return 1u;
                case USB_DT_HID_REPORT:
                    ep0_send(desc_hid_report, sizeof(desc_hid_report));
                    return 1u;
            }
            return 0u;
        case USB_REQ_GET_CONFIG:
            ep0_send_val(usb_config_val, 1u);
            return 1u;
        case USB_REQ_GET_INTERFACE:
            ep0_send_val((wIndex == USB_IF_UAC_AS) ? audio_alt : 0u, 1u);
            return 1u;
        case USB_REQ_GET_STATUS:
            ep0_send_val(0u, 2u);
            return 1u;
        case USB_REQ_SET_SEL:
            ep0_receive(OUT_NONE);
            return 1u;

        /* The rest has no data stage */
        case USB_REQ_SET_ADDRESS:
            dwc3_set_address(value);
            break;
        case USB_REQ_SET_CONFIG:
            usb_config_val = value;
            audio_alt = 0u;
            if (value == 1u) {
                dwc3_ep_start_cfg();
                dwc3_ep_bulk_in_cfg(usb_is_ss ? 1024u : 512u, usb_is_ss ? 15u : 0u);
                dwc3_ep_isoch_in_cfg(UAC_EP_LEN, 4u);
                dwc3_ep_intr_in_cfg(64u, 16u);
            }
            break;
        case USB_REQ_CLEAR_FEATURE:
#ifdef BOARD_MS2130S
            if ((setup_pkt[0] & USB_RT_RECIP_MASK) == USB_RT_RECIP_EP && ep != USB_EP_HID_IN
                && ep != USB_EP_VIDEO_IN && ep != USB_EP_AUDIO_IN) return 0u;
#endif
            if (ep == USB_EP_VIDEO_IN) {
                uvc_stream_stop();
                dwc3_ep_bulk_in_clear_halt();
            } else if (ep == USB_EP_AUDIO_IN) {
                audio_stream_stop();
                /* Never issue a command while the async End Transfer is pending;
                 * the EPCMDCMPLT handler issues CLEARSTALL / re-arms instead. */
                if (!dwc3_ep_isoch_in_is_ending()) {
                    dwc3_ep_cmd0(DWC3_EP_ISOCH_IN_PHYS, DWC3_DEPCMD_CLEARSTALL);
                }
            } else if (ep == USB_EP_HID_IN) {
                /* usbhid clears a halt after an error; resets the data toggle / seq num */
                dwc3_ep_cmd0(DWC3_EP_HID_IN_PHYS, DWC3_DEPCMD_CLEARSTALL);
            }
            break;
        case USB_REQ_SET_INTERFACE:
#ifdef BOARD_MS2130S
            if (wIndex > USB_IF_HID || LE16(&setup_pkt[2]) > (wIndex == USB_IF_UAC_AS ? 1u : 0u)) return 0u;
#endif
            if (wIndex == USB_IF_UAC_AS) {
                audio_alt = value;
#ifdef BOARD_MS2130S
                ep5_wants_start = 0u;
#endif
                if (value == 0u) {
                    ep5_start_pending = 0u;
                    audio_stream_stop();
                } else if (!dwc3_ep_isoch_in_is_active() && !dwc3_ep_isoch_in_is_ending()) {
                    dwc3_ep_cmd0(DWC3_EP_ISOCH_IN_PHYS, DWC3_DEPCMD_CLEARSTALL);
                }
            }
            break;
        case USB_REQ_SET_FEATURE:
        case USB_REQ_SET_ISOCH_DELAY:
            break;
        default:
            return 0u;
    }
    ep0_state = EP0_STATUS2_IN_WAIT;
    return 1u;
}

/* Class requests to the UVC (IF 0/1), UAC (IF 2, EP 0x82) and HID (IF 4) interfaces.
 * Returns 0 to stall. */
static uint8_t ep0_class_request(void) {
    uint8_t in    = setup_pkt[0] & USB_RT_DIR_IN;
    uint8_t bReq  = setup_pkt[1];
    uint8_t cs    = setup_pkt[3];                   /* control selector */
    uint8_t iface = setup_pkt[4];                   /* or endpoint */
    uint8_t unit  = setup_pkt[5];
    uint8_t n;

#ifdef BOARD_MS2130S
    if (iface >= USB_IF_HID && (unit != 0u || (iface != USB_IF_HID && iface != USB_EP_AUDIO_IN))) return 0u;
    /* ms213x_flash asks an S device for 64 bytes and gets the 9 there are */
    if (iface == USB_IF_HID && (bReq == HID_REQ_GET_REPORT || bReq == HID_REQ_SET_REPORT)
        && (LE16(&setup_pkt[2]) != 0x0301u || LE16(&setup_pkt[6]) < 8u
            || (bReq == HID_REQ_SET_REPORT && LE16(&setup_pkt[6]) > 9u))) return 0u;
#endif
    switch (iface) {
        case USB_IF_HID:
            if (bReq == HID_REQ_GET_REPORT && in) {
                ep0_begin();
                if (ep0_lim > 8u) ep0_put(HID_REPORT_ID); /* host wants it first (Windows, hidraw) */
                ep0_put_bytes(hid_resp_buf, 8u);
                ep0_end();
                reload_answer_read();
                return 1u;
            }
            if (bReq == HID_REQ_SET_REPORT && !in) {
                hid_set_len = (LE16(&setup_pkt[6]) > 8u) ? 9u : 8u;
                ep0_receive(OUT_HID_SET);
                return 1u;
            }
            if (bReq == HID_REQ_SET_IDLE || bReq == HID_REQ_SET_PROTOCOL) {
                ep0_state = EP0_STATUS2_IN_WAIT;
                return 1u;
            }
            return 0u;

        case USB_IF_UVC_VS: /* VS_PROBE / VS_COMMIT */
            if (cs != UVC_VS_PROBE_CONTROL && cs != UVC_VS_COMMIT_CONTROL) return 0u;
            if (!in) {
                if (bReq != UVC_SET_CUR) return 0u;
                ep0_receive((cs == UVC_VS_COMMIT_CONTROL) ? OUT_UVC_COMMIT : OUT_UVC_PROBE);
                return 1u;
            }
            switch (bReq) {
                case UVC_GET_CUR:
                case UVC_GET_MIN:
                case UVC_GET_MAX:
                case UVC_GET_DEF:
                    uvc_fill_probe(uvc_ctrl_buf, bReq);
                    ep0_send(uvc_ctrl_buf, UVC_PROBE_LEN);
                    return 1u;
                case UVC_GET_LEN:
                    ep0_send_val(UVC_PROBE_LEN, 2u);
                    return 1u;
                case UVC_GET_INFO:
                    ep0_send_val(0x03u, 1u);        /* GET + SET supported */
                    return 1u;
            }
            return 0u;

        case USB_IF_UVC_VC:
            if (unit != UVC_PU_UNIT_ID) {           /* GET_CUR (e.g. error code) */
                if (bReq != UVC_GET_CUR || !in) return 0u;
                ep0_send_val(0u, 1u);
                return 1u;
            }
            if (in) {
                n = uvc_pu_get(cs, bReq, uvc_ctrl_buf);
                if (n == 0u) return 0u;
                ep0_send(uvc_ctrl_buf, n);
                return 1u;
            }
            if (bReq != UVC_SET_CUR || !uvc_pu_known(cs)) return 0u;
            ep0_pu_cs = cs;
            ep0_receive(OUT_UVC_PU);
            return 1u;

        case USB_IF_UAC_AC: /* Feature Unit ID 2: mute, volume */
            if (cs == UAC_FU_VOLUME_CONTROL) {
                if (in) {
                    int16_t v;
                    if (bReq == UVC_GET_CUR)      v = audio_get_volume();
                    else if (bReq == UVC_GET_MIN) v = AUDIO_VOL_MIN;
                    else if (bReq == UVC_GET_MAX) v = 0;
                    else if (bReq == UVC_GET_RES) v = AUDIO_VOL_RES;
                    else return 0u;
                    ep0_send_val((uint16_t)v, 2u);
                    return 1u;
                }
                n = OUT_UAC_VOLUME;
            } else if (cs == UAC_FU_MUTE_CONTROL) {
                if (in) {
                    if (bReq != UVC_GET_CUR) return 0u;
                    ep0_send_val(audio_get_mute(), 1u);
                    return 1u;
                }
                n = OUT_UAC_MUTE;
            } else {
                return 0u;
            }
            if (bReq != UVC_SET_CUR) return 0u;
            ep0_receive(n);
            return 1u;

        case USB_EP_AUDIO_IN: /* sample rate, fixed at 48 kHz */
            if ((setup_pkt[0] & USB_RT_RECIP_MASK) != USB_RT_RECIP_EP || unit != 0u) return 0u;
            if (in && bReq == UVC_GET_CUR) {
                ep0_send(sample_rate_48k, sizeof(sample_rate_48k));
                return 1u;
            }
            if (in || bReq != UVC_SET_CUR) return 0u;
            ep0_receive(OUT_NONE);
            return 1u;
    }
    return 0u;
}

/*
 * Fast flash access for open-ms2130-flash: vendor requests to the HID interface that move whole
 * pages, not 6 or 8 bytes per report. wValue is the page number (address / 256).
 *   BEGIN  OUT, no data    erase the image; wValue = the product ID the image is made for, stalls
 *                          when that is another board
 *   WRITE  OUT, 256 bytes  one page of the image area, after BEGIN. MS2130S: only the next page
 *   READ   IN, 256..1024   whole pages
 *   STATUS IN, 8 bytes     'O' 'F' version updating 0 0 0 0. MS2130S: FLASH_UPDATE_* and the next page
 */
#define FLASH_REQ_BEGIN   1u
#define FLASH_REQ_WRITE   2u
#define FLASH_REQ_READ    3u
#define FLASH_REQ_STATUS  4u
#define FLASH_REQ_VERSION 1u

#ifdef BOARD_MS2130S
/* Returns 0 to stall */
static uint8_t ep0_vendor_request(void) {
    uint8_t  in   = setup_pkt[0] & USB_RT_DIR_IN;
    uint8_t  bReq = setup_pkt[1];
    uint16_t page = LE16(&setup_pkt[2]);
    uint16_t wLen = LE16(&setup_pkt[6]);
    static __xdata uint16_t off;

    if ((setup_pkt[0] & USB_RT_RECIP_MASK) != USB_RT_RECIP_IF || LE16(&setup_pkt[4]) != USB_IF_HID) return 0u;

    if (bReq == FLASH_REQ_BEGIN && !in && wLen == 0u && page == (0x2100u | USB_PID_LO)) {
        flash_write_len = 0u;
        flash_update_begin();
        ep0_state = EP0_STATUS2_IN_WAIT;
        return 1u;
    }
    if (bReq == FLASH_REQ_WRITE && !in && wLen == SPI_PAGE_SIZE) {
        if (flash_update_state != FLASH_UPDATE_ACTIVE || page != flash_update_next) return 0u;
        ep0_receive(OUT_FLASH_PAGE);
        return 1u;
    }
    if (bReq == FLASH_REQ_READ && in && wLen != 0u && wLen <= DWC3_DMA_EP0_MAXLEN && (uint8_t)wLen == 0u) {
        for (off = 0u; off < wLen; off += SPI_PAGE_SIZE, page++) {
            spi_flash_read_page_fast((uint32_t)page << 8, flash_page_buf);
            if (spi_flash_error) return 0u;
            dwc3_mem_write_page(DWC3_DMA_EP0_DATA + off, flash_page_buf);
        }
        ep0_state = EP0_DATA_IN;
        ep0_wait_slot();
        dwc3_ep0_start_trb(1, DWC3_DMA_EP0_DATA, wLen, DWC3_TRBCTL_CONTROL_DATA);
        return 1u;
    }
    if (bReq == FLASH_REQ_STATUS && in) {
        ep0_begin();
        ep0_put16('O' | 'F' << 8);
        ep0_put16(FLASH_REQ_VERSION | (uint16_t)flash_update_state << 8);
        ep0_put32(flash_update_next);
        ep0_end();
        return 1u;
    }
    return 0u;
}
#else
/* Returns 0 to stall */
static uint8_t ep0_vendor_request(void) {
    uint8_t in  = setup_pkt[0] & USB_RT_DIR_IN;
    uint8_t len = setup_pkt[7];                     /* wLength / 256 */
    uint8_t i;

    if ((setup_pkt[0] & USB_RT_RECIP_MASK) != USB_RT_RECIP_IF || setup_pkt[4] != USB_IF_HID) return 0u;
    switch (setup_pkt[1]) {
        case FLASH_REQ_BEGIN:
            if (in || len || setup_pkt[6] || setup_pkt[2] != USB_PID_LO || setup_pkt[3] != 0x21u) return 0u;
            flash_erase_image();
            flash_update_on = 1u;
            ep0_state = EP0_STATUS2_IN_WAIT;
            return 1u;
        case FLASH_REQ_WRITE:                       /* the settings are after the first 256 pages */
            if (in || len != 1u || setup_pkt[6] || setup_pkt[3] || !flash_update_on) return 0u;
            ep0_receive(OUT_FLASH_PAGE);
            return 1u;
        case FLASH_REQ_READ:
            if (!in || !len || len > 4u || setup_pkt[6]) return 0u;
            flash_write_len = 0u;                   /* flash_page_buf is used here */
            ep0_begin();
            do {
                spi_flash_read((uint32_t)LE16(&setup_pkt[2]) << 8, flash_page_buf, SPI_PAGE_SIZE);
                i = 0u;
                do ep0_put(flash_page_buf[i]); while (++i);
                LE16(&setup_pkt[2])++;
            } while (--len);
            ep0_end();
            return 1u;
        case FLASH_REQ_STATUS:
            if (!in) return 0u;
            ep0_begin();
            ep0_put16('O' | 'F' << 8);
            ep0_put16(FLASH_REQ_VERSION | (uint16_t)flash_update_on << 8);
            ep0_put32(0uL);
            ep0_end();
            return 1u;
    }
    return 0u;
}
#endif

static void ep0_handle_setup(void) {
    uint8_t type = setup_pkt[0] & USB_RT_TYPE_MASK;

    if ((type == USB_RT_TYPE_STD && ep0_std_request())
        || (type == USB_RT_TYPE_CLASS && ep0_class_request())
        || (type == USB_RT_TYPE_VENDOR && ep0_vendor_request())) return;
    dwc3_ep0_stall();
    ep0_arm_setup();
}
#pragma restore

/* The data stage of a request from the host is complete: act on it */
static void ep0_handle_data_out(void) {
    __xdata uint8_t *buf = uvc_ctrl_buf;
    uint8_t out = ep0_pending_out;
    uint8_t n = 2u;                          /* mute, volume, Processing Unit */

    if (out == OUT_NONE) return;
#ifdef BOARD_MS2130S
    if (out == OUT_FLASH_PAGE) {
        /* a reset in between ends the update, which refuses the page */
        dwc3_mem_read_page(DWC3_DMA_EP0_DATA, flash_page_buf);
        flash_update_page((uint32_t)flash_update_next << 8, flash_page_buf, SPI_PAGE_SIZE, 1u);
        return;
    }
#else
    if (out == OUT_FLASH_PAGE) {
        dwc3_mem_read_bytes(DWC3_DMA_EP0_DATA, flash_page_buf, 128u);
        dwc3_mem_read_bytes(DWC3_DMA_EP0_DATA + 128u, flash_page_buf + 128u, 128u);
        spi_flash_write_page((uint16_t)setup_pkt[2] << 8, flash_page_buf, SPI_PAGE_SIZE);
        flash_write_len = 0u;
        return;
    }
#endif
    if (out == OUT_HID_SET) {
        buf = hid_cmd;
        n = hid_set_len;
    } else if (out == OUT_UVC_PROBE || out == OUT_UVC_COMMIT) {
        n = UVC_PROBE_LEN;
    }
    dwc3_mem_read_bytes(DWC3_DMA_EP0_DATA, buf, n);
    switch (out) {
        case OUT_HID_SET:
#ifdef BOARD_MS2130S
            /* Ignore invalid IDs instead of treating them as flash opcodes */
            if (hid_set_len > 8u && hid_cmd[0] != HID_REPORT_ID) break;
#endif
            /* drop a leading report ID (no op code is 0x01) */
            if (hid_set_len > 8u && hid_cmd[0] == HID_REPORT_ID) {
                for (out = 0u; out < 8u; out++) hid_cmd[out] = hid_cmd[(uint8_t)(out + 1u)];
            }
            hid_handle_set_report();
            break;
        case OUT_UVC_PROBE:
        case OUT_UVC_COMMIT:
            uvc_apply_probe(buf, out == OUT_UVC_COMMIT);
            break;
        case OUT_UVC_PU:
            uvc_pu_set(ep0_pu_cs, buf);
            break;
        case OUT_UAC_MUTE:
            audio_set_mute(buf[0]);
            break;
        case OUT_UAC_VOLUME:
            audio_set_volume((int16_t)LE16(buf));
            break;
    }
}

static void usb_bus_reset(void) {
    /* Returning to SETUP here aborts GET_REPORT without completing its status stage. */
    reload_state = RELOAD_IDLE;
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
}

#ifndef USB_HID_TEST /* tests/usb_hid_test.c has its own */
static void handle_dwc3_event(uint32_t ev) {
    /* Bits 15:0 say what happened, 31:16 are the event's parameter */
    uint16_t what = (uint16_t)ev;
    uint16_t parm = (uint16_t)(ev >> 16);
    uint8_t  ev_type;

    if ((uint8_t)what & 1u) {
        /* Device Event */
        ev_type = (uint8_t)(what >> 8) & 0x0Fu;
        if (ev_type == DWC3_DEVT_USBRST) {
            usb_bus_reset();
        } else if (ev_type == DWC3_DEVT_CONNECTDONE) {
            uint16_t mps;
            usb_is_ss = (((uint8_t)dwc3_reg_read(DWC3_DSTS) & 0x07u) == DWC3_DSTS_SUPERSPEED) ? 1u : 0u;
            mps = usb_is_ss ? 512u : 64u;
            dwc3_ep0_cfg(0, mps, 1);
            dwc3_ep0_cfg(1, mps, 1);
            ep0_arm_setup();
        }
    } else {
        /* Endpoint Event */
        uint8_t ep = ((uint8_t)what >> 1) & 0x1Fu;
        uint8_t cmd_type = (uint8_t)(parm >> 8) & 0x0Fu;     /* EPCMDCMPLT */
        ev_type = (uint8_t)(what >> 6) & 0x0Fu;

        if (ep == DWC3_EP_ISOCH_IN_PHYS) { /* Isoch IN EP 0x82 (UAC Audio) */
            if (ev_type == DWC3_DEPEVT_EPCMDCMPLT) {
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
                if (audio_alt == 1u) {
                    if (dwc3_ep_isoch_in_is_ending()) {
                        ep5_start_pending = 1u;
                        ep5_pending_uframe = parm;
                    } else {
                        audio_on_xfer_not_ready(parm);
                    }
                }
            } else if (ev_type == DWC3_DEPEVT_XFERCOMPLETE) {
                audio_on_xfer_complete();
            }
            return;
        }

        if (ep == DWC3_EP_BULK_IN_PHYS) { /* Bulk IN EP 0x83 (UVC Video) */
            if (ev_type == DWC3_DEPEVT_EPCMDCMPLT) {
                if (cmd_type == (uint8_t)DWC3_DEPCMD_ENDTRANSFER) {
                    dwc3_ep_bulk_in_on_cmd_complete();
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
                ep0_handle_data_out();
                ep0_pending_out = OUT_NONE;
                ep0_state = EP0_STATUS3_IN_WAIT;
            } else if (ep0_state == EP0_STATUS_ACTIVE) {
                ep0_arm_setup();
            }
        } else if (ev_type == DWC3_DEPEVT_XFERNOTREADY
                   && (uint8_t)(what >> 12) == DWC3_DEPEVT_STATUS_CTRL_STS) {
            /* The host waits for the status stage */
            if (ep0_state == ((ep == 0u) ? EP0_STATUS3_OUT_WAIT : EP0_STATUS3_IN_WAIT)) {
                dwc3_ep0_start_trb(ep, DWC3_DMA_EP0_DATA, 0u, DWC3_TRBCTL_CONTROL_STATUS3);
            } else if (ep0_state == EP0_STATUS2_IN_WAIT && ep == 1u) {
                dwc3_ep0_start_trb(1, DWC3_DMA_EP0_DATA, 0u, DWC3_TRBCTL_CONTROL_STATUS2);
            } else {
                return;
            }
            ep0_state = EP0_STATUS_ACTIVE;
        }
    }
}
#endif

#ifndef BOARD_MS2130S
/* Events usb_hid_drain_long() set aside, oldest first. usb_hid_poll() handles them before newer ones */
#define EVT_KEPT_MAX 4u
static __xdata uint32_t evt_kept[EVT_KEPT_MAX];
static __xdata uint8_t evt_kept_n, evt_kept_pos;
#endif

static __xdata uint8_t in_usb_poll;

void usb_hid_init(void) {
    evt_pos = 0;
#ifndef BOARD_MS2130S
    evt_kept_n = evt_kept_pos = 0u;
#endif
    in_usb_poll = 0u;
    ep0_state = EP0_SETUP;
    ep0_setup_armed = 1; /* dwc3_core_init() arms initial SETUP TRB */
    ep0_pending_out = OUT_NONE;
    ep7_start_pending = 0u;
    ep5_start_pending = 0u;
    audio_alt = 0u;
    usb_is_ss = 0;
    usb_config_val = 0;
    reload_state = RELOAD_IDLE;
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

/*
 * The controller's event buffer holds 64 events. A video start keeps the main loop busy for
 * more than 100 ms, and meanwhile two endpoints can add events about once a millisecond: audio
 * without a transfer, and video whose transfer waits for its first payload. Blocking waits
 * therefore call usb_hid_drain(), which moves the events to a queue and drops those two kinds
 * (it notes the first for usb_hid_drain_start_audio(), nothing uses the second). Before that the card once stopped
 * answering control requests at a video start with audio running.
 */
#define EVQ_LEN 32u
static __xdata uint32_t evq[EVQ_LEN];
static __xdata uint8_t  evq_head, evq_n;
static __xdata uint32_t evq_ev;
static __xdata uint16_t evq_cnt;
__xdata uint8_t  usb_dbg_evt_max;     /* most events found waiting (64 = full) */
__xdata uint8_t  usb_dbg_evq_lost;    /* events dropped because the queue was full */
static __xdata uint16_t ep5_wait_uframe;
static __xdata uint8_t  ep5_rearm_calls;
__xdata uint8_t  usb_dbg_aud_early;   /* audio streams started from inside a video start */
__xdata uint8_t  usb_dbg_aud_nrdy;    /* XFERNOTREADYs drained while audio was not running */
__xdata uint8_t  usb_dbg_aud_rearm;   /* CLEARSTALLs issued from inside a video start to get one */

static uint8_t evt_read(void) {
    evq_cnt = (uint16_t)dwc3_reg_read(DWC3_GEVNTCOUNT0) & 0xFFFCu;
    if ((uint8_t)(evq_cnt >> 2) > usb_dbg_evt_max) usb_dbg_evt_max = (uint8_t)(evq_cnt >> 2);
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

void usb_hid_drain(void) {
    uint8_t n;
    for (n = 0u; n < 64u && evt_read(); n++) {
        if (((uint16_t)evq_ev & 0x03FFu)
            == ((DWC3_EP_ISOCH_IN_PHYS << 1) | (DWC3_DEPEVT_XFERNOTREADY << 6))) {
            ep5_wait_uframe = (uint16_t)(evq_ev >> 16);
            ep5_wants_start = 1u;
            if (!audio_is_streaming()) usb_dbg_aud_nrdy++;
            continue;
        }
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

/* For flash work under a request handler. The queue above keeps what means something. Only while video
 * streams: flash reads also run before the USB core is set up, when its event count means nothing. */
void usb_hid_drain_long(void) {
    if (uvc_is_streaming()) usb_hid_drain();
}

/*
 * For the waits of a video start (~0.5 s). Audio opened together with the video would only start after it,
 * and Linux gives up on a recording after 0.55 s without sound. The XFERNOTREADY that would start it can be
 * missing: the controller did not raise another in 21 such starts until CLEARSTALL asked for one. Nothing on the way here may be in the middle
 * of an endpoint command or use the audio functions.
 */
void usb_hid_drain_start_audio(void) {
    usb_hid_drain();
    if (audio_alt != 1u || audio_is_streaming()) {
        ep5_wants_start = 0u;
        ep5_rearm_calls = 0u;
        return;
    }
    if (dwc3_ep_isoch_in_is_ending()) return;
    if (ep5_wants_start) {      /* perhaps taken by an earlier usb_hid_drain() */
        ep5_wants_start = 0u;
        ep5_rearm_calls = 0u;
        audio_stream_start(ep5_wait_uframe);
        if (audio_is_streaming()) usb_dbg_aud_early++;
    } else if (++ep5_rearm_calls >= 32u) {
        /* No event: ask for a new one, as audio_watchdog_poll() does, which can't run now */
        ep5_rearm_calls = 0u;
        usb_dbg_aud_rearm++;
        dwc3_ep_cmd0(DWC3_EP_ISOCH_IN_PHYS, DWC3_DEPCMD_CLEARSTALL);
    }
}

void usb_hid_poll(void) {
    uint8_t n;
    wd_feed();
    if (in_usb_poll) {
        usb_hid_drain();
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
    /* HID_OP_RELOAD: the host has read the answer. The streams end first (restart_tick) */
    if (reload_state == RELOAD_ANSWERED) {
        reload_state = RELOAD_IDLE;
        restart_reload();
    }
    /* "restart" or a reload, between two requests, so that none is cut off */
    if (restart_due && ep0_state == EP0_SETUP) {
        dwc3_stop();
        if (restart_due == RESTART_DUE_ROM) restart_go_rom();
        restart_go();
    }
    in_usb_poll = 0u;
}
#else
/* Most events found waiting (write 0 over HID to restart). The buffer holds 64. When it overflows, USB is
 * dead until a replug, so 64 minus this is the margin of the longest time without a poll or drain */
__xdata uint8_t usb_dbg_evt_max;
#define EVT_BUF_ENTRIES ((uint8_t)(DWC3_DMA_EVT_SIZE / 4u))
/* Events the drains took, for the loop below. Stops at a full buffer: usb_hid_drain_long() can take more
 * than 255 under one handler, and the loop never has more than a full buffer left to do */
static __xdata uint8_t evt_drained;

static uint8_t evt_waiting(void) {
    uint8_t n = (uint8_t)((uint16_t)dwc3_reg_read(DWC3_GEVNTCOUNT0) >> 2);
    if (n > usb_dbg_evt_max) usb_dbg_evt_max = n;
    return n;
}

static void evt_next(void) {
    evt_pos = (uint8_t)((evt_pos + 4u) & 0xFCu);
    dwc3_reg_write(DWC3_GEVNTCOUNT0, 4uL);
}

/*
 * For code that keeps the main loop busy for milliseconds. While video streams, EP 7 raises an
 * XFERNOTREADY for about every 30 KB payload (8 per ms at 1080p60 YUY2, up to 12 at 2560x1440), so the
 * event buffer is full after 5..8 ms. They mean nothing then (uvc_stream_start() returns at once). This
 * takes them out up to the first event that does mean something. Unlike usb_hid_poll() it handles nothing,
 * so it can't start or stop a stream or answer a request under the caller, and is safe anywhere.
 */
void usb_hid_drain(void) {
    uint8_t n;
    if (!uvc_is_streaming() || dwc3_ep_bulk_in_is_ending()) return;
    for (n = evt_waiting(); n; n--) {
        /* Endpoint event (bit 0 = 0), EP 7 (bits 5..1), XFERNOTREADY (bits 9..6). The low byte alone is the
         * same for EPCMDCMPLT */
        if (((uint16_t)dwc3_mem_read32((uint16_t)(DWC3_DMA_EVT_BUF + evt_pos)) & 0x03FFu)
            != ((DWC3_EP_BULK_IN_PHYS << 1) | (DWC3_DEPEVT_XFERNOTREADY << 6))) return;
        evt_next();
        if (evt_drained < EVT_BUF_ENTRIES) evt_drained++;
    }
}

/*
 * For flash work under a request handler (saving an EDID: checksums, a sector erase, a 256-byte page).
 * usb_hid_drain() stops at the first event that means something, and here one always comes: the host
 * asks for the status stage of the request that is being handled. The EP 7 events then collect behind
 * it and the buffer overflows. So this one sets such events aside in their order for usb_hid_poll() and
 * goes on. With the list full it stops like usb_hid_drain(). Measured: one event set aside per save.
 */
void usb_hid_drain_long(void) {
    uint8_t n;
    uint32_t ev;
    if (!uvc_is_streaming()) return;
    for (n = evt_waiting(); n; n--) {
        ev = dwc3_mem_read32((uint16_t)(DWC3_DMA_EVT_BUF + evt_pos));
        if (((uint16_t)ev & 0x03FFu) != ((DWC3_EP_BULK_IN_PHYS << 1) | (DWC3_DEPEVT_XFERNOTREADY << 6))
            || dwc3_ep_bulk_in_is_ending()) {
            if (evt_kept_n == EVT_KEPT_MAX) return;
            evt_kept[evt_kept_n++] = ev;
        }
        evt_next();
        if (evt_drained < EVT_BUF_ENTRIES) evt_drained++;
    }
}

void usb_hid_poll(void) {
    uint8_t n;
    uint32_t ev;
    /* SDCC 8051 functions are non-reentrant: guard against nested calls from event callbacks */
    if (in_usb_poll) return;
    in_usb_poll = 1u;
    n = evt_waiting();
    for (;;) {
        if (evt_kept_pos != evt_kept_n) {
            ev = evt_kept[evt_kept_pos++];   /* older than anything still in the buffer */
        } else {
            evt_kept_pos = evt_kept_n = 0u;
            if (!n) break;
            n--;
            ev = dwc3_mem_read32((uint16_t)(DWC3_DMA_EVT_BUF + evt_pos));
            evt_next();
        }
        evt_drained = 0u;
        handle_dwc3_event(ev);
        n = (evt_drained >= n) ? 0u : (uint8_t)(n - evt_drained);   /* the handler drained these */
    }
    /* HID_OP_RELOAD: the host has read the answer and that transfer's status stage is through */
    if (reload_state == RELOAD_ANSWERED && ep0_state == EP0_SETUP) reload_go();
    in_usb_poll = 0u;
}
#endif
