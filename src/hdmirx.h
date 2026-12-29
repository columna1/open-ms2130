/* SPDX-License-Identifier: MIT */
#ifndef HDMIRX_H
#define HDMIRX_H

#include "board.h"
#include <stdint.h>

/*
 * Synopsys DWC HDMI RX (XDATA 0xE000..0xEFFF) + DDC/EDID RAM (0xF900..0xF9FF)
 * + TMDS PHY wrapper (0xFC00..0xFC3F) for open-ms213x.
 */

/* Little-endian DWC HDMI RX register access shared with the audio path. */
uint32_t dwc_hdmi_read32(uint16_t addr);
void dwc_hdmi_write32(uint16_t addr, uint32_t val);
void dwc_hdmi_mod32(uint16_t addr, uint32_t mask, uint32_t val);

/* Load the EDID (256 bytes, or the built-in one if NULL), initialize the DWC HDMI RX
 * controller, and assert HPD */
void hdmirx_init(const __xdata uint8_t *edid);

/* Live EDID change: drop HPD, rewrite the EDID RAM (src, or built-in if NULL; both block
 * checksums are recomputed) and raise HPD again ~600 ms later from hdmirx_poll(), so the
 * source re-reads it. Doesn't block. */
void hdmirx_set_edid(const __xdata uint8_t *src);

/* Copy n bytes of the live EDID RAM from offset off (wraps at 256) */
void hdmirx_read_edid(uint8_t off, __xdata uint8_t *dst, uint8_t n);

/* HPD policy. ALWAYS (default): HPD high from boot, so the source always sees a display
 * (splitters, desktops, consoles; ~100 mA idle with a locked source). ON_STREAM (like stock):
 * HPD high only while a UVC or UAC stream is open, dropped ~3 s after the last one stops, so
 * the source stops driving TMDS (lowest idle current), at the cost of a source modeset
 * (~1 s of NO SIGNAL) at each stream start and no input telemetry while idle. */
#define HDMI_HPD_ALWAYS     0u
#define HDMI_HPD_ON_STREAM  1u
void    hdmirx_set_hpd(uint8_t high);
void    hdmirx_set_hpd_policy(uint8_t policy); /* non-zero = HDMI_HPD_ON_STREAM; applied by hdmirx_poll() */
uint8_t hdmirx_get_hpd_policy(void);
uint8_t hdmirx_get_hpd_level(void);            /* 1 = HPD driven high now */

/* Non-zero while the HPD low pulse of a live EDID change is in progress */
uint8_t hdmirx_hpd_pending(void);

/* Non-blocking periodic poll: detect TMDS lock and switch live HDMI vs pattern */
void hdmirx_poll(void);

/* Returns 1 if HDMI TMDS clock is locked and active, 0 otherwise */
uint8_t hdmirx_is_locked(void);

/* Read detected HDMI active width/height from 0xE150/0xE168 (returns 1 if valid). Widths,
 * htot and the pixel clock below are in pixels: the mode detector counts TMDS clocks, which
 * deep colour (10/12/16-bit) makes 1.25 / 1.5 / 2x the pixel count, so they are scaled back. */
uint8_t hdmirx_get_input_size(__xdata uint16_t *w, __xdata uint16_t *h);

/* Raw detected active size (any value, 0 when unknown) and input htot (0xE14E) */
void     hdmirx_get_raw_size(__xdata uint16_t *w, __xdata uint16_t *h);
void     hdmirx_get_link_errors(__xdata uint16_t *e); /* 3 channels, see hdmirx.c */
uint16_t hdmirx_get_input_htot(void);
/* Detected total lines per frame (0xE170), active + blanking */
uint16_t hdmirx_get_input_vtot(void);
/* Not 0 = the input's frames are fields, half as high as the picture */
uint8_t  hdmirx_is_interlaced(void);
/* 1 = the source sends DVI: no InfoFrames, no sound */
uint8_t  hdmirx_is_dvi(void);
/* 1 when locked with a size hdmirx_get_input_size() rejects for ~0.5 s, or without frames (OUT OF RANGE) */
uint8_t  hdmirx_input_unsupported(void);
#ifdef BOARD_MS2130S
#define hdmi_dbg_no_frames 0u   /* it takes HDMI 2.0 */
#else
extern __xdata uint8_t hdmi_dbg_no_frames; /* 1 = a TMDS clock but no frames (e.g. a source above 340 MHz) */
#endif

/* Returns last detected CEA-861 AVI color space (HDMI_CS_RGB / YCBCR422 / YCBCR444 / YCBCR420) */
uint8_t hdmirx_get_colorspace(void);
/* 1 when the RGB input is full range (0..255) and the CSC scales it to limited range */
uint8_t hdmirx_get_rgb_full_range(void);
extern __xdata uint8_t hdmi_dbg_avi_q;   /* raw AVI Q1:Q0, 0xFF = DVI */
extern __xdata uint8_t hdmi_dbg_avi_vic; /* AVI VIC */
extern __xdata uint8_t hdmi_avi_seen;    /* set by the genlock when it clears "AVI InfoFrame arrived" */
extern __xdata uint8_t hdmi_dbg_stalls;  /* relocks because the InfoFrames stopped */

/* Returns measured HDMI input frame period in 24 MHz ticks (0 if unavailable) */
uint32_t hdmirx_get_frame_ticks(void);
uint32_t hdmirx_get_frame_ticks_now(void);  /* the last frame, 24 MHz ticks (0 = none, or outside these limits) */
#define HDMI_FRAME_TICKS_MIN 100000uL    /* 240 Hz */
#define HDMI_FRAME_TICKS_MAX 1200000uL   /* 20 Hz */
#define HDMI_CLK_RAW_MIN     800u        /* a TMDS clock count (375 / 64 kHz each) has to be above this: 4.7 MHz */

/* Telemetry (values from the last ~10 Hz poll): +5V present, CKM clock stable, and the
 * raw CKM TMDS rate count (TMDS clock kHz = raw * 375 / 64) */
uint8_t  hdmirx_has_5v(void);
uint8_t  hdmirx_clk_is_stable(void);
uint16_t hdmirx_get_clk_raw(void);
/* Pixel clock in the same units (= TMDS rate at 8-bit, TMDS * 8 / bpc with deep colour) */
uint16_t hdmirx_get_pixclk_raw(void);
/* Input bits per component from the GCP deep-colour mode (8, 10, 12, 16) */
uint8_t  hdmirx_get_bpc(void);

/* Busy wait that keeps USB served (nominal steps, each ~4 ms) */
void delay_ms_approx(uint8_t ms);

#endif /* HDMIRX_H */
