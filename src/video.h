/* SPDX-License-Identifier: MIT */
#ifndef VIDEO_H
#define VIDEO_H

#include <stdint.h>

/*
 * MS2130 Hardware Video Pipeline (PLL2, VPLL/PLL3, Output Timing Gen 0xF6xx,
 * and Hardware Video-to-DWC3 Packetizer 0xF120..0xF12F).
 */

/* Stream formats, = bFormatIndex - 1. Only the MS2130S has the last two */
#define VID_FMT_YUY2   0u
#define VID_FMT_MJPEG  1u
#define VID_FMT_NV12   2u
#define VID_FMT_RGB24  3u

/* Initialize PLL2, video clocks/routing, and default 0xF6xx timing/pattern */
void video_init(void);

/* Configure output timing + VPLL (and optional MJPEG encoder) and start DMA streaming on EP 0x83.
 * 0 = the SDRAM clock (PLL2) didn't lock: nothing was started, show the CPU-drawn screen instead */
uint8_t video_stream_start(uint16_t width, uint16_t height, uint32_t frame_interval_100ns, uint8_t fmt);

/* Stop hardware video packetizer */
void video_stream_stop(void);
void video_idle_power_down(void);

/* End a pending post-stop packetizer flush (call before anything else uses DWC3 SRAM / 0xF120) */
void video_pkt_flush_end(void);

/* Recompute pre/post scaler ratios when HDMI input resolution changes */
void video_update_scaler(void);

/* Recompute output htot/vtot/divider to match live HDMI input frame period */
void video_update_framerate(void);

/* Main loop, every pass: keeps the one-buffer (> 1080p) modes phase-locked to the input */
#ifdef BOARD_MS2130S
#define video_genlock_poll() ((void)0)   /* its video driver has no genlock */
#else
void video_genlock_poll(void);
#endif

/* Apply hardware BCSH (Brightness, Contrast, Saturation, Hue) registers */
void video_set_bcsh(int8_t brightness, uint8_t contrast, uint8_t saturation, int8_t hue);

/* Toggle aspect-ratio-preserving pillarbox/letterbox (1) vs stretch-to-fill (0) */
void video_set_pillarbox(uint8_t enabled);
#ifdef BOARD_MS2130S
uint8_t video_aspect_changed(void);     /* 1 = needs a new stream start */
#endif

/* FRC buffer mode: 1 = single-buffer low-latency (can tear), 0 = double-buffer tear-free (default) */
void    video_set_low_latency(uint8_t enabled);
uint8_t video_get_low_latency(void);
/* First-copy search at > 1080p with the low-latency setting (default on) */
void    video_set_first_copy(uint8_t enabled);
/* 282 MHz SDRAM clock for 2560x1440 with low latency, if the chip passed the boot test (HID_CFG_FAST_SDRAM).
 * Off by default; the test only runs with SETTING_FAST_SDRAM saved as 1 */
void video_set_fast_sdram(uint8_t enabled);
uint8_t video_get_sdram_clock(void);   /* 0 = 180, 1 = 210, 2 = 282 MHz, 3 = unknown (not locked), + 0x40 = tested for 282, + 0x80 = passed */

/* Configure MS2130 input color-space converter (HDMI_CS_RGB / YCBCR422 / YCBCR444 / YCBCR420);
 * rgb_full_range = RGB input uses 0..255 (scaled to limited-range YCbCr output) */
void video_set_input_colorspace(uint8_t cs, uint8_t rgb_full_range);

/* Periodic watchdog: recover video-to-USB bridge if 0xF620 timing latch stalls */
void video_watchdog_poll(void);

/* ~10 Hz telemetry sampler for the hardware MJPEG frame size (0xF829) */
void     video_stats_poll(void);
uint32_t video_get_jpeg_last(void);  /* last sampled encoded frame size (bytes), 0 if not live MJPEG */
uint32_t video_get_jpeg_avg(void);   /* mean of the last ~1 s of samples */
uint32_t video_get_jpeg_peak(void);  /* largest sample in the last ~1 s window */
/* MS2130S: 1 = output black until the next start or video_blank(0) */
void     video_blank(uint8_t on);
uint8_t  video_is_live(void);        /* 1 while the hardware 0xF120 path is streaming */

/* Input state for an output mode (see video_calc_geometry in video_timing.c) */
#define VID_IN_NO_SIGNAL  0u  /* HDMI not locked */
#define VID_IN_LIVE       1u
#define VID_IN_FITTED     2u  /* live, stored narrower in SDRAM to fit the bandwidth budget */
#define VID_IN_OOR_SIZE   3u  /* OUT OF RANGE: input size outside 320..4096 x 240..2160 */
#define VID_IN_OOR_BW     4u  /* OUT OF RANGE: over the SDRAM budget (fitting off or impossible) */
uint8_t  video_check_input(uint16_t out_w, uint16_t out_h, uint32_t frame_interval_100ns, uint8_t fmt);
uint8_t  video_get_input_state(void); /* last computed VID_IN_* (NO_SIGNAL while unlocked) */
void     video_set_fit(uint8_t enabled); /* 1 = fit over-budget inputs (default), 0 = OUT OF RANGE */

#ifdef BOARD_MS2130S
uint8_t  video_get_pclk_div(void);
uint16_t video_get_htot(void);
uint16_t video_get_vtot(void);
uint16_t video_get_mem_w(void);
uint16_t video_get_sdram_load(void);
uint8_t  video_get_fit(void);
uint8_t  video_get_first_copy(void);
uint8_t  video_get_fast_sdram(void);
uint8_t  video_is_gated(void);
#else
/*
 * Values the rest of the firmware only reads. Macros: a function for each costs more code than the access
 */
extern __xdata uint8_t  cur_f006, vid_dbg_fit, vid_dbg_pwr_gated, par_dbg_on, sdram_turbo;
extern __xdata uint16_t cur_htot, cur_vtot, vid_dbg_mem_w, vid_dbg_load;
#define video_get_pclk_div()   (cur_f006)           /* live 0xF006 (pixel clock = 480 MHz / (div + 1)) */
#define video_get_htot()       (cur_htot)           /* live output timing totals: fps = pclk / (htot * vtot) */
#define video_get_vtot()       (cur_vtot)
#define video_get_mem_w()      (vid_dbg_mem_w)      /* stored SDRAM width of the last video_check_input() */
#define video_get_sdram_load() (vid_dbg_load)       /* its unfitted SDRAM load, Mpx/s (0 = unknown) */
#define video_get_fit()        (vid_dbg_fit)
#define video_get_first_copy() (par_dbg_on)
#define video_get_fast_sdram() (sdram_turbo)

#define video_is_gated()       (vid_dbg_pwr_gated)  /* 1 while the idle power gating has the pipeline off */
#endif

/* Test pattern in the USB capture of a locked HDMI input (HDMI OUT keeps the live picture):
 * 0 = off, 1..VIDEO_PATTERNS = generator code + 1
 * (0xF6EA, MS2130S 0xFCBA: 0 black, 1 blue, 2 green, 3 red, 4 white, 5 grid, 6/7 gradients, 8 colour bars, 9/0xA grey
 * ramps, 0xB grey bars, 0xC RGBW ramps, 0xD stripes, 0xE..0x10 red/green/blue ramp). Live only. */
#define VIDEO_PATTERNS 17u
void    video_set_pattern(uint8_t v);
uint8_t video_get_pattern(void);
#ifndef BOARD_MS2130S
void    video_pattern_apply(uint8_t locked);
#endif
/* Blank the USB capture: a solid colour in place of a locked input, before any test pattern.
 * 0 = off, 1 black, 2 white, 3 red, 4 green, 5 blue. Live only. HDMI OUT is hdmitx_set_blank(). */
void    video_set_blank(uint8_t colour);

#endif /* VIDEO_H */
