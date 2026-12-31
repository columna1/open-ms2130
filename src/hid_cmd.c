/* SPDX-License-Identifier: MIT */
/*
 * What the HID interface can do: telemetry, settings, EDID, registers and the flash, as commands in 8-byte reports
 * (HID_OP_*), and the fast flash requests of open-ms2130-flash. usb_hid.c moves the bytes, and hosts find the
 * commands in docs/registers.md.
 */
#include "hid_cmd.h"
#include "usb_hid.h"
#include "dwc3.h"
#include "ms2130_regs.h"
#include "board.h"
#include "spi_flash.h"
#include "flash_update.h"
#include "uvc.h"
#include "audio.h"
#ifdef BOARD_MS2130S
#include "restart.h"
#endif
#include "hdmirx.h"
#include "nosig.h"
#include "video.h"
#include "settings.h"
#include "edid.h"
#include "reload.h"
#ifdef HAS_HDMI_OUT
#include "hdmitx.h"
#endif
#ifdef HAS_CODEC
#include "codec.h"
#endif
#include "fw_version.h" /* generated into build/ by tools/gen_version.py */

#define HID_OP_STATUS           0xA1u  /* open-ms213x telemetry: A1 page -> resp = A1 page d0..d5 (see docs) */
#define HID_OP_CONFIG           0xA2u  /* open-ms213x settings: A2 key set val -> resp = A2 key val known (see docs) */
#define HID_OP_EDID             0xA3u  /* open-ms213x live/saved EDID: A3 sub ... (see hid_handle_edid) */
#define HID_OP_RELOAD           0xA4u  /* open-ms213x restart through the ROM's flash loader: A4 go 'L' 'D' (see hid_handle_reload) */
#define HID_OP_READ_XDATA       0xB5u
#define HID_OP_WRITE_XDATA      0xB6u
#define HID_OP_READ_SFR         0xC5u
#define HID_OP_WRITE_SFR        0xC6u
#define HID_OP_DBG_DWC3_REG     0xD5u  /* open-ms213x debug: D5 hi lo -> resp[3..6] = DWC3 reg (LE) */
#define HID_OP_DBG_DWC3_MEM     0xD9u  /* open-ms213x debug: D9 hi lo -> resp[3..6] = DWC3 SRAM word (LE) */
#define HID_OP_DBG_SPI          0xDAu  /* open-ms213x debug: DA nout o0..o3 skip -> resp[1..7] = 7 bytes read (read-only opcodes) */
#define HID_OP_DBG_CODE         0xDCu  /* open-ms213x debug: DC hi lo -> resp[3..7] = 5 CODE bytes (MOVC) */
#define HID_OP_FLASH_WRITE      0xF8u
#define HID_OP_FLASH_ERASE      0xFEu

#define FLASH_SERIAL_ADDR 0xFC40uL /* MS2131 card serial number, see HID_OP_FLASH_ERASE */
#define FLASH_SERIAL_LEN  8u

/* One report on the wire: Windows and Linux hidraw put the report ID in front of the
   8 data bytes (9 in all), libusb clients send and expect the 8 data bytes alone */
#define HID_REPORT_ID 0x01u
__xdata uint8_t hid_cmd[HID_REPORT_LEN + 1u];
static __xdata uint8_t hid_resp_buf[HID_REPORT_LEN];
static __xdata uint8_t flash_page_buf[SPI_PAGE_SIZE];
static __xdata uint8_t flash_uid[SPI_UID_LEN];
static __xdata uint8_t flash_uid_valid;
__xdata char hid_serial[SPI_UID_LEN * 2u + 1u];
static __xdata uint32_t flash_write_addr;
static __xdata uint16_t flash_write_len;
static __xdata uint16_t flash_write_pos;
#ifndef BOARD_MS2130S
static __xdata uint8_t flash_update_on;   /* FLASH_REQ_BEGIN came, pages may be written */
#endif

static __xdata uint8_t reload_armed;      /* HID_OP_RELOAD was agreed to, and the host hasn't read the answer yet */
__bit hid_reload_now;

/* 9: page 3 bFrameIndex numbers the 11-size list (1 = 1920x1080 .. 11 = 640x480, uvc.c)
 * 10: HPD policy (HID_CFG_HPD_ON_STREAM; page 4 d5 b4/b5)
 * 11: input fit / OUT OF RANGE (HID_CFG_FIT, pages 15/16, page 0 b4 also = OUT OF RANGE screen)
 * 12: page 3 bFrameIndex 12..14 = 640x360, 384x216, 320x240 (small sizes after stock's 11)
 * 14: page 3 bFrameIndex 15 = 2560x1440
 * 15: first-copy search (HID_CFG_FIRST_COPY)
 * 16: fast SDRAM clock (HID_CFG_FAST_SDRAM; page 9 d3)
 * 17: page 17 (TMDS errors per channel)
 * 18: 88.2 / 96 kHz HDMI audio (page 14 d3 b1 is set above 96 kHz only)
 * 19: HID_OP_RELOAD; page 4 d4 b2 = this build can restart through the ROM's flash loader (hosts test the bit)
 * 20: fast USB bus clock (HID_CFG_FAST_USB; page 9 d4), HID_CFG_LOW_LATENCY = 2 (page 4 d3 b1)
 * 21: 2560x1440 at 60 fps: 273 MHz SDRAM clock (page 9 d3 b2..0 = 4), 309 MHz USB bus clock (d4 = 2)
 * 22: HID_CFG_PILLARBOX = 2 native (MS2130/MS2131), page 18 (where the picture is in the UVC frame)
 * 23: the fast USB bus clock was 336 MHz, for 2560x1440 at 60 fps too (page 9 d4 = 1, no 2)
 * 24: page 9 d4 as in 20 to 22 again: 1 = 320 MHz, 2 = 309 */
#define HID_STATUS_PROTO_VER    24u
#define HID_STATUS_NUM_PAGES    19u
#define HID_BUILD_RELOAD        0x04u  /* page 4 d4 b2 */

/*
 * HID_OP_CONFIG keys. 0x01..0x7F act on the live setting (RAM only); key | 0x80 is the saved
 * boot default for the same setting (SPI flash, 0xFF = not saved, set 0xFF to clear it).
 */
#define HID_CFG_LOW_LATENCY     0x01u  /* 1 = single-buffer FRC (low latency, can tear), 0 = double-buffer (tear-free),
                                        * 2 = extreme: 1, and keys 0x06, 0x09 and 0x0C count as on */
#define HID_CFG_PILLARBOX       0x02u  /* 1 = pillarbox/letterbox, 0 = stretch, 2 = native: 1:1 in the top-left corner
                                        * (MS2130/MS2131, protocol >= 22) (= UVC Backlight Compensation, VID_ASPECT_*) */
#define HID_CFG_FORCE_USB2      0x03u  /* 1 = High-Speed forced at boot (DCFG), 0 = SuperSpeed capable.
                                        * Live value is read-only (what this boot used); the saved
                                        * key 0x83 takes effect at the next replug. */
#define HID_CFG_HPD_ON_STREAM   0x04u  /* 1 = HPD high only while a UVC/UAC stream is open (stock), 0 = always */
#define HID_CFG_FIT             0x05u  /* 1 = fit over-budget inputs (narrower SDRAM copy), 0 = OUT OF RANGE */
#define HID_CFG_FIRST_COPY      0x06u  /* 1 = search for the first copy of a 30 fps game (low latency), 0 = don't */
#define HID_CFG_HDR             0x07u  /* MS2131: 1 = pass the monitor's HDR support on to the source */
#define HID_CFG_OUT_LEVEL       0x08u  /* MS2131 with a codec: output jack level (codec.h), unknown otherwise */
#define HID_CFG_FAST_SDRAM      0x09u  /* 1 = 282 MHz SDRAM clock for 2560x1440 with low latency, if the chip passed the test at boot
                                        * (which needs the saved key 0x89 = 1), 0 = 210 */
#define HID_CFG_PATTERN         0x0Au  /* live only: 0 = off, 1..17 = pattern generator code + 1 in the capture of a locked input */
#define HID_CFG_BLANK           0x0Bu  /* live only: bits 2:0 = 0 off, 1..5 black/white/red/green/blue; bit 4 = HDMI OUT,
                                        * bit 5 = USB capture (neither = both); bit 6 = their audio too. Read back:
                                        * what is blanked now, and bit 7 = this chip has an HDMI OUT */
#define HID_CFG_FAST_USB        0x0Cu  /* 1 = 320 MHz USB bus clock for 2560x1440 YUY2 with low latency, 0 = 250; from the next stream start */
#define HID_CFG_LINE_IN         0x0Du  /* MS2131S with a codec: 1 = line-in jack mixed into the USB audio */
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
 *              b7 aspect kept: pillarbox or native), d1..2 input width, d3..4 input height, d5 AVI colorspace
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
 *              d3 saved low-latency, d4 saved pillarbox (VID_ASPECT_*, 0xFF = not saved), d5 flash JEDEC capacity byte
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
 *  17 links  : (protocol >= 17) TMDS errors per channel
 *  18 layout : (protocol >= 22) d0..1 / d2..3 width / height of the picture in the UVC frame, d4 b0 it sits
 *              at (0, 0) (else centred), b1 1:1 (every input pixel is one output pixel), d5 layout setting
 *              (VID_ASPECT_*). As last programmed; all 0 on the MS2130S.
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
            if (usb_hid_is_superspeed()) i |= 0x20u;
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
            d[5] = usb_hid_audio_alt();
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
#ifndef BOARD_MS2130S
            if (lat_extreme) d[3] |= 0x02u;
#endif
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
#ifndef BOARD_MS2130S
            d[4] = video_get_usb_clock();
#endif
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
        case 18u:
#ifndef BOARD_MS2130S
            LE16(&d[0]) = vid_dbg_disp_w;
            LE16(&d[2]) = vid_dbg_disp_h;
            d[4] = vid_dbg_layout;
            d[5] = uvc_get_pillarbox();
#endif
            break;
        default:
            break;
    }
}

static void reload_cancel(void) {
    reload_armed = 0u;
    hid_reload_now = 0u;
}

static uint8_t hex_digit(uint8_t v) {
    v &= 0x0Fu;
    return (v < 10u) ? v + '0' : v + ('A' - 10);
}

void hid_init(void) {
    __xdata char *s = hid_serial;
    uint8_t i;

    reload_cancel();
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

/* An answer starts with the request's first bytes: op code and address or sub-command */
static void hid_resp_head(void) {
    hid_resp_buf[0] = hid_cmd[0];
    hid_resp_buf[1] = hid_cmd[1];
    hid_resp_buf[2] = hid_cmd[2];
}

static uint8_t read_sfr_by_addr(uint8_t addr) {
    switch (addr) {
#ifdef BOARD_MS2131S
        case 0x80: return P0;     /* the mic jack */
#endif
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

/* Blank (HID_CFG_BLANK): one colour for HDMI OUT, the USB capture, or both, with or without their
 * audio. Never saved. hid_blank is what is in force, in the key's own layout. */
#define HID_BLANK_COLOUR    0x07u
#define HID_BLANK_OUT       0x10u
#define HID_BLANK_CAPTURE   0x20u
#define HID_BLANK_MUTE      0x40u
#ifdef HAS_HDMI_OUT
#define HID_BLANK_HAS_OUT   0x80u
#else
#define HID_BLANK_HAS_OUT   0x00u
#endif
static __xdata uint8_t hid_blank;

static void hid_set_blank(uint8_t v) {
    uint8_t colour = v & HID_BLANK_COLOUR;
    uint8_t cap, mute;

    if (colour > 5u) colour = 1u;
#ifndef HAS_HDMI_OUT
    /* No HDMI OUT here. Asked for that side alone, nothing changes: what is blanked stays blanked */
    if (colour && (v & (HID_BLANK_OUT | HID_BLANK_CAPTURE)) == HID_BLANK_OUT) return;
#endif
    if (!(v & (HID_BLANK_OUT | HID_BLANK_CAPTURE))) v |= HID_BLANK_OUT | HID_BLANK_CAPTURE;
#ifndef HAS_HDMI_OUT
    v &= (uint8_t)~HID_BLANK_OUT;
#endif
    if (colour == 0u || !(v & (HID_BLANK_OUT | HID_BLANK_CAPTURE))) v = 0u;
    hid_blank = v ? ((v & (HID_BLANK_OUT | HID_BLANK_CAPTURE | HID_BLANK_MUTE)) | colour) : 0u;
    cap = (hid_blank & HID_BLANK_CAPTURE) ? colour : 0u;
    mute = (hid_blank & HID_BLANK_MUTE) ? 1u : 0u;
    video_set_blank(cap);
    audio_set_blank_mute((cap && mute) ? ((hid_blank & HID_BLANK_OUT) ? 2u : 1u) : 0u);
#ifdef HAS_HDMI_OUT
    hdmitx_set_blank((hid_blank & HID_BLANK_OUT) ? colour : 0u, mute);
#endif
}

/* The settings field of each saved default, indexed by the live key; SETTINGS_UNSET = no such key on this board */
static const __code uint8_t saved_field[] = {
#ifdef BOARD_MS2130S
    SETTINGS_UNSET, SETTINGS_UNSET, SETTING_PILLARBOX, SETTING_FORCE_USB2, SETTING_HPD_ON_STREAM,
#ifdef BOARD_MS2131S
    SETTINGS_UNSET, SETTINGS_UNSET, SETTING_HDR, SETTING_OUT_LEVEL, SETTINGS_UNSET, SETTINGS_UNSET, SETTINGS_UNSET,
    SETTINGS_UNSET, SETTING_LINE_IN
#endif
#else
    SETTINGS_UNSET, SETTING_LOW_LATENCY, SETTING_PILLARBOX, SETTING_FORCE_USB2, SETTING_HPD_ON_STREAM,
    SETTING_FIT, SETTING_FIRST_COPY,
#ifdef BOARD_MS2131
    SETTING_HDR, SETTING_OUT_LEVEL,
#else
    SETTINGS_UNSET, SETTINGS_UNSET,
#endif
    SETTING_FAST_SDRAM, SETTINGS_UNSET, SETTINGS_UNSET, SETTING_FAST_USB
#endif
};

/*
 * HID_OP_CONFIG: answers [A2, key, value, known, result]. known = 1 for supported keys.
 * result (protocol >= 5) = SETTINGS_* status of a saved-default write (0 = OK).
 * Saving can erase a 4 KB flash sector (once per 256 saves, tens of ms), never more.
 */
static void hid_handle_config(uint8_t key, uint8_t set, uint8_t val) {
    uint8_t field = SETTINGS_UNSET;
    uint8_t res = SETTINGS_OK;

    hid_resp_buf[0] = HID_OP_CONFIG;
    hid_resp_buf[1] = key;
    hid_resp_buf[2] = 0u;
    hid_resp_buf[3] = 1u;
    hid_resp_buf[4] = SETTINGS_OK;

    switch (key) {
#ifndef BOARD_MS2130S   /* its video driver doesn't have it: answer "unknown", as below */
        case HID_CFG_LOW_LATENCY:
            if (set) video_set_latency(val);
            hid_resp_buf[2] = video_get_latency();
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
        case HID_CFG_FAST_USB:
            if (set) video_set_fast_usb(val);
            hid_resp_buf[2] = video_get_fast_usb();
            return;
#endif
        case HID_CFG_PATTERN:
            if (set) video_set_pattern(val);
            hid_resp_buf[2] = video_get_pattern();
            return;
        case HID_CFG_BLANK:
            if (set) hid_set_blank(val);
            hid_resp_buf[2] = hid_blank | HID_BLANK_HAS_OUT;
            return;
#ifdef HAS_CODEC
        case HID_CFG_OUT_LEVEL:
            if (set) codec_set_out_level(val);
            hid_resp_buf[2] = codec_get_out_level();
            hid_resp_buf[3] = codec_dbg_present;
            return;
#endif
#ifdef BOARD_MS2131S
        case HID_CFG_LINE_IN:
            if (set) codec_set_line_in(val);
            hid_resp_buf[2] = codec_get_line_in();
            hid_resp_buf[3] = codec_dbg_present;
            return;
#endif
        case HID_CFG_FORCE_USB2:
            hid_resp_buf[2] = dwc3_forced_hs;
            return;
#ifdef HAS_HDMI_OUT
        case HID_CFG_HDR:
            if (set) hdmitx_set_hdr(val);
            hid_resp_buf[2] = hdmitx_get_hdr();
            return;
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
    }
    key ^= HID_CFG_SAVED;                    /* now below sizeof(saved_field) if it was a saved default's key */
    if (key < sizeof(saved_field)) field = saved_field[key];
    if (field == SETTINGS_UNSET) {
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

    hid_resp_head();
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
            break;
        case 0x02u:
            hdmirx_read_edid(hid_cmd[2], &hid_resp_buf[3], 5u);
            break;
        case 0x03u:
            hid_resp_buf[2] = edid_apply(hid_cmd[2]);
            hid_resp_buf[3] = edid_live_source();
            hid_resp_buf[4] = edid_has_saved();
            break;
        case 0x04u:
            for (i = 0; i < 5u; i++) hid_resp_buf[3u + i] = edid_staged_byte((uint8_t)(hid_cmd[2] + i));
            break;
        default:
            hid_resp_buf[0] = 0u; /* unknown sub-op */
            break;
    }
}

/*
 * HID_OP_RELOAD: restart through the mask ROM's flash loader, which loads the image in the SPI
 * flash again. What a replug does, without the replug (src/reload.c). On the MS2130 and the MS2131: the two
 * CODE addresses it needs were measured on an MS2131, and the same two work on an MS2130.
 *   A4 go 'L' 'D' -> A4 go result
 *   go = 0 only checks; go = 1 with result 0 starts the reload. The two letters keep a stray
 *   or foreign report from starting one.
 *   result: RELOAD_OK, or why not (RELOAD_ERR_*).
 * The reload does not run from here: the host first reads this answer (GET_REPORT), and
 * usb_hid_poll() leaves once that transfer is complete (hid_reload_now). Any other SET_REPORT before that calls
 * it off. The card then leaves USB and comes back with the new firmware about 3.5 s
 * later (measured on an MS2130), or as the ROM's own device (534d:2130) if the loader does not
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

#define REG_ROM_SWITCH_OK 0xFF10u
#ifndef RELOAD_CATCH_CODE       /* tests/usb_hid_test.c has its own */
#define RELOAD_CATCH_CODE ((const __code uint8_t *)RELOAD_CATCH_ADDR)
#endif

static uint8_t reload_check(void) {
#ifdef BOARD_MS2130S
    /* In the first seconds of a run the header is still cleared (trial boot): not now, but soon */
    if (trial_dbg_state >= TRIAL_WAIT && trial_dbg_state <= TRIAL_WRITE) return RELOAD_ERR_STATE;
#else
    if (XREG(REG_ROM_SWITCH_OK) != 0x02u) return RELOAD_ERR_STATE;
#endif
    flash_write_len = 0u; /* flash_page_buf is used here */
    spi_flash_read(0uL, flash_page_buf, 4u);
    if (flash_page_buf[0] != FLASH_MAGIC0 || flash_page_buf[1] != FLASH_MAGIC1) return RELOAD_ERR_NO_IMAGE;
#ifdef BOARD_MS2130S
    /* The ROM checks the rest. No image needs special code here: the ROM is entered by a reset (restart.c) */
    if (spi_flash_error) return RELOAD_ERR_NO_IMAGE;
#else
    /* code length, big-endian: the catch is CODE RELOAD_CATCH_ADDR .. + RELOAD_CATCH_LEN - 1 */
    if ((uint16_t)(((uint16_t)flash_page_buf[2] << 8) | flash_page_buf[3]) < (uint16_t)(RELOAD_CATCH_ADDR + RELOAD_CATCH_LEN))
        return RELOAD_ERR_NO_CATCH;
    spi_flash_read((uint32_t)FLASH_HEADER_LEN + RELOAD_CATCH_ADDR, flash_page_buf, RELOAD_CATCH_LEN);
    for (uint8_t i = 0u; i < RELOAD_CATCH_LEN; i++) {
        if (flash_page_buf[i] != RELOAD_CATCH_CODE[i]) return RELOAD_ERR_NO_CATCH;
    }
#endif
    return RELOAD_OK;
}

/* The host has taken an answer (GET_REPORT): a reload that was agreed to may run */
static void reload_answer_read(void) {
    if (reload_armed) hid_reload_now = 1u;
    reload_armed = 0u;
}

static void hid_handle_reload(void) {
    uint8_t r = RELOAD_ERR_KEY;
    hid_resp_head();
    if (hid_cmd[1] <= 1u && hid_cmd[2] == 'L' && hid_cmd[3] == 'D') {
        r = reload_check();
        if (r == RELOAD_OK && hid_cmd[1]) reload_armed = 1u;
    }
    hid_resp_buf[2] = r;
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
#pragma nogcse /* not for the RAM: gcse makes it 67 to 85 B larger (MS2130, MS2131) */
static void hid_handle_set_report(void) {
    uint8_t op = hid_cmd[0];
    uint8_t i;
    uint16_t addr16 = ((uint16_t)hid_cmd[1] << 8) | hid_cmd[2];
    uint16_t len = ((uint16_t)hid_cmd[5] << 8) | hid_cmd[6];

    reload_cancel(); /* any request calls off a reload that has not started */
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
#elif CPU_X > 1u
            /* "restart". Reset while it ran from PLL0, an MS2130 hung until a replug */
            if (addr16 == REG_CPU_RESET) XREG(REG_CPU_CLK) = 0u;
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

/* A SET_REPORT has arrived in the EP0 buffer */
void hid_report_received(void) {
    uint8_t i, n = (LE16(&ep0_setup[6]) > HID_REPORT_LEN) ? HID_REPORT_LEN + 1u : HID_REPORT_LEN;

    dwc3_mem_read_bytes(DWC3_DMA_EP0_DATA, hid_cmd, n);
    if (n > HID_REPORT_LEN) {
#ifdef BOARD_MS2130S
        /* Ignore invalid IDs instead of treating them as flash opcodes */
        if (hid_cmd[0] != HID_REPORT_ID) return;
#endif
        /* drop a leading report ID (no op code is 0x01) */
        if (hid_cmd[0] == HID_REPORT_ID) {
            for (i = 0u; i < HID_REPORT_LEN; i++) hid_cmd[i] = hid_cmd[(uint8_t)(i + 1u)];
        }
    }
    hid_handle_set_report();
}

void hid_send_report(void) {
    ep0_begin();
    if (LE16(&ep0_setup[6]) > HID_REPORT_LEN) ep0_put(HID_REPORT_ID); /* host wants it first (Windows, hidraw) */
    ep0_put_bytes(hid_resp_buf, HID_REPORT_LEN);
    ep0_end();
    reload_answer_read();
}

void hid_bus_reset(void) {
    reload_cancel();
#ifdef BOARD_MS2130S
    /* A page transfer must not span two host sessions. */
    flash_write_len = 0u;
    flash_update_abort();
#endif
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

uint8_t hid_flash_request(void) {
    uint8_t  in   = ep0_setup[0] & USB_RT_DIR_IN;
    uint16_t page = LE16(&ep0_setup[2]);
    uint16_t len  = LE16(&ep0_setup[6]);
    uint16_t off;

    if ((ep0_setup[0] & USB_RT_RECIP_MASK) != USB_RT_RECIP_IF || LE16(&ep0_setup[4]) != USB_IF_HID) return 0u;
    switch (ep0_setup[1]) {
        case FLASH_REQ_BEGIN:
            if (in || len || page != USB_PID) return 0u;
            flash_erase_image();
#ifndef BOARD_MS2130S
            flash_update_on = 1u;
#endif
            ep0_no_data();
            return 1u;
        case FLASH_REQ_WRITE:
            if (in || len != SPI_PAGE_SIZE) return 0u;
#ifdef BOARD_MS2130S
            if (flash_update_state != FLASH_UPDATE_ACTIVE || page != flash_update_next) return 0u;
#else
            if (!flash_update_on || page > 0xFFu) return 0u;    /* the settings are after the first 256 pages */
#endif
            ep0_receive_page();
            return 1u;
        case FLASH_REQ_READ:
            if (!in || !len || len > DWC3_DMA_EP0_MAXLEN || (uint8_t)len) return 0u;
            flash_write_len = 0u;                   /* flash_page_buf is used here */
#ifdef BOARD_MS2130S
            for (off = 0u; off < len; off += SPI_PAGE_SIZE, page++) {
                spi_flash_read_page_fast((uint32_t)page << 8, flash_page_buf);
                if (spi_flash_error) return 0u;
                dwc3_mem_write_page(DWC3_DMA_EP0_DATA + off, flash_page_buf);
            }
            ep0_data_in(len);
#else
            ep0_begin();
            for (; len; len -= SPI_PAGE_SIZE, page++) {
                spi_flash_read((uint32_t)page << 8, flash_page_buf, SPI_PAGE_SIZE);
                for (off = 0u; off < SPI_PAGE_SIZE; off++) ep0_put(flash_page_buf[off]);
            }
            ep0_end();
#endif
            return 1u;
        case FLASH_REQ_STATUS:
            if (!in) return 0u;
            ep0_begin();
            ep0_put16('O' | 'F' << 8);
#ifdef BOARD_MS2130S
            ep0_put16(FLASH_REQ_VERSION | (uint16_t)flash_update_state << 8);
            ep0_put32(flash_update_next);
#else
            ep0_put16(FLASH_REQ_VERSION | (uint16_t)flash_update_on << 8);
            ep0_put32(0uL);
#endif
            ep0_end();
            return 1u;
    }
    return 0u;
}

/* The page of a FLASH_REQ_WRITE has arrived in the EP0 buffer */
void hid_flash_page_received(void) {
#ifdef BOARD_MS2130S
    /* a reset in between ends the update, which refuses the page */
    dwc3_mem_read_page(DWC3_DMA_EP0_DATA, flash_page_buf);
    flash_update_page((uint32_t)flash_update_next << 8, flash_page_buf, SPI_PAGE_SIZE, 1u);
#else
    dwc3_mem_read_bytes(DWC3_DMA_EP0_DATA, flash_page_buf, 128u);
    dwc3_mem_read_bytes(DWC3_DMA_EP0_DATA + 128u, flash_page_buf + 128u, 128u);
    spi_flash_write_page((uint16_t)ep0_setup[2] << 8, flash_page_buf, SPI_PAGE_SIZE);
    flash_write_len = 0u;
#endif
}
