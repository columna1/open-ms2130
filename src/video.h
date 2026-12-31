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
void video_input_resized(void);       /* the same, for an input that changed its size */

/* Recompute output htot/vtot/divider to match live HDMI input frame period */
void video_update_framerate(void);

/* Main loop, every pass: keeps the output phase-locked to the input */
#ifdef BOARD_MS2130S
#define video_genlock_poll() ((void)0)   /* its video driver has no genlock */
#else
void video_genlock_poll(void);
uint8_t gl_avi_event(void);                    /* 1 = an AVI InfoFrame arrived since the last call; sets hdmi_avi_seen */
extern __xdata uint8_t gl_leave_60;            /* 1 = call video_leave_60() every pass */
void video_leave_60(void);
#endif

/* Apply hardware BCSH (Brightness, Contrast, Saturation, Hue) registers */
void video_set_bcsh(int8_t brightness, uint8_t contrast, uint8_t saturation, int8_t hue);

/* Picture layout in the UVC frame (UVC Backlight Compensation, HID_CFG_PILLARBOX) */
#define VID_ASPECT_STRETCH 0u   /* fill the frame */
#define VID_ASPECT_FIT     1u   /* keep the shape: centred, black bars (pillarbox / letterbox) */
#define VID_ASPECT_NATIVE  2u   /* MS2130/MS2131: 1:1 in the top-left corner if the input fits, else as
                                 * FIT but in the top-left corner too; black to the right and below */
#ifdef BOARD_MS2130S
#define VID_ASPECT_MAX     VID_ASPECT_FIT
#else
#define VID_ASPECT_MAX     VID_ASPECT_NATIVE
#endif
void video_set_pillarbox(uint8_t mode);   /* VID_ASPECT_*, at most VID_ASPECT_MAX */
#ifdef BOARD_MS2130S
uint8_t video_aspect_changed(void);     /* 1 = needs a new stream start */
/* Set channel 3 of the clock generator to the rate that the HDMI receiver starts with. Returns its status, 7 = locked */
uint8_t video_receiver_clock(void);
#endif
void    video_blank(uint8_t on);        /* 1 = black instead of the picture until video_blank(0) (S boards: or the next start) */

/* 1 = single-buffer low-latency (can tear), 0 = double-buffer tear-free (default) */
uint8_t video_get_low_latency(void);
/* The latency setting: VID_LAT_*. Extreme = low, and the first-copy search, the 282 MHz SDRAM clock and the 320 MHz
 * USB bus clock are on whatever their own settings say. The clocks change at the next stream start */
#define VID_LAT_TEARFREE 0u
#define VID_LAT_LOW      1u
#define VID_LAT_EXTREME  2u
void    video_set_latency(uint8_t mode);
uint8_t video_is_full_rate(void);       /* 2560x1440 at 50 or 60 fps, which needs nearly all of USB 3.0 (not on the S boards) */
uint8_t video_is_fast_fill(void);       /* ... at 60 fps: the packetizer is faster than USB (handover.c) */
uint8_t video_get_latency(void);
/* First-copy search with the low-latency setting, for YUY2 at half the input rate (default on) */
void    video_set_first_copy(uint8_t enabled);
/* 282 MHz SDRAM clock for 2560x1440 with low latency, if the chip passed the boot test (HID_CFG_FAST_SDRAM).
 * Off by default; the test only runs with SETTING_FAST_SDRAM saved as 1 */
void video_set_fast_sdram(uint8_t enabled);
/* 320 MHz USB bus clock for 2560x1440 YUY2 with low latency (HID_CFG_FAST_USB), from the next stream start. Off by
 * default. Only while such a stream runs: the stick always boots at the normal clock, so a chip that can't take it
 * works again after a replug */
void video_set_fast_usb(uint8_t enabled);
uint8_t video_get_sdram_clock(void);   /* 0 = 180, 1 = 210, 2 = 282 MHz, 3 = unknown (not locked), 4 = 273, + 0x40 = tested for 282, + 0x80 = passed */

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
uint16_t video_get_htot(void);
uint16_t video_get_vtot(void);
uint16_t video_get_mem_w(void);
/* What its video driver doesn't have */
#define video_get_pclk_div()    0u
#define video_get_sdram_load()  0u
#define video_get_sdram_clock() 3u              /* unknown */
#define video_get_fit()         1u
#define video_get_low_latency() 0u
#define video_get_jpeg_last()   0uL
#define video_get_jpeg_avg()    0uL
#define video_get_jpeg_peak()   0uL
#define video_idle_power_down() ((void)0)
#define video_pkt_flush_end()   ((void)0)
#else
/*
 * Values the rest of the firmware only reads. Macros: a function for each costs more code than the access
 */
extern __xdata uint8_t  cur_f006, vid_dbg_fit, vid_dbg_pwr_gated, par_dbg_on, sdram_turbo, usb_turbo, lat_extreme;
extern __xdata uint16_t cur_htot, cur_vtot, vid_dbg_mem_w, vid_dbg_load;
extern __xdata uint8_t  usb_level;                  /* USB bus clock of the stream: 0 = 250, 1 = 320, 2 = 309 MHz */
extern __xdata uint8_t  big_60_off;                 /* 1 = the USB host can't take 2560x1440 at 60 fps: 30 until it opens the next stream */
#define video_allow_60()       (big_60_off = 0u)    /* that stream starts */
#define video_get_pclk_div()   (cur_f006)           /* live 0xF006 (pixel clock = 480 MHz / (div + 1)) */
#define video_get_htot()       (cur_htot)           /* live output timing totals: fps = pclk / (htot * vtot) */
#define video_get_vtot()       (cur_vtot)
#define video_get_mem_w()      (vid_dbg_mem_w)      /* stored SDRAM width of the last video_check_input() */
#define video_get_sdram_load() (vid_dbg_load)       /* its unfitted SDRAM load, Mpx/s (0 = unknown) */
/* The picture as the scaler last placed it: its size in the UVC frame, and VID_LAYOUT_* */
extern __xdata uint16_t vid_dbg_disp_w, vid_dbg_disp_h;
extern __xdata uint8_t  vid_dbg_layout;
#define VID_LAYOUT_TOP_LEFT 0x01u                   /* at (0, 0), else centred */
#define VID_LAYOUT_1TO1     0x02u                   /* every input pixel is one output pixel */
#define video_get_fit()        (vid_dbg_fit)
#define video_get_first_copy() (par_dbg_on)
#define video_get_fast_sdram() (sdram_turbo)
#define video_get_fast_usb()   (usb_turbo)
#define video_get_usb_clock()  (vid_dbg_pwr_gated ? 0u : usb_level)    /* now */

/* Rate of the clock in the UVC payload headers of a stream in this mode, Hz */
uint32_t video_header_clock(uint16_t width, uint32_t frame_interval_100ns, uint8_t is_mjpeg);

#define video_is_gated()       (vid_dbg_pwr_gated)  /* 1 while the idle power gating has the pipeline off */
#endif

/* Test pattern in the USB capture of a locked HDMI input (HDMI OUT keeps the live picture):
 * 0 = off, 1..VIDEO_PATTERNS = generator code + 1
 * (0xF6EA, MS2130S 0xFCBA: 0 black, 1 blue, 2 green, 3 red, 4 white, 5 grid, 6/7 gradients, 8 colour bars, 9/0xA grey
 * ramps, 0xB grey bars, 0xC RGBW ramps, 0xD stripes, 0xE..0x10 red/green/blue ramp). Live only. */
#define VIDEO_PATTERNS 17u
void    video_set_pattern(uint8_t v);
uint8_t video_get_pattern(void);
void    video_pattern_update(void);     /* apply it: a setting or the input's lock has changed */
/* Blank the USB capture: a solid colour in place of a locked input, before any test pattern.
 * 0 = off, 1 black, 2 white, 3 red, 4 green, 5 blue. Live only. HDMI OUT is hdmitx_set_blank(). */
void    video_set_blank(uint8_t colour);

#endif /* VIDEO_H */
