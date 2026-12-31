/* SPDX-License-Identifier: MIT */
#ifndef VIDEO_INT_H
#define VIDEO_INT_H

#include <stdint.h>

/*
 * What the parts of the video pipeline share: video.c, video_clock.c, video_timing.c, genlock.c.
 * The rest of the firmware uses video.h, which also declares the variables behind its video_get_*() macros.
 */

/* --- video.c: the running stream ------------------------------------------------------- */
extern __bit video_streaming;
extern __xdata uint8_t  cur_is_mjpeg;
extern __xdata uint8_t  cur_is_120hz;
extern __xdata uint16_t cur_out_w, cur_out_h;
extern __xdata uint8_t  wd_frame_ticks;     /* watchdog ticks per output frame (>= 1) */
void video_bridge_restart(void);
void video_bridge_hold(void);      /* in reset until video_bridge_restart() */
extern __xdata uint8_t  wd_dbg_force;       /* 2 = start the stream again at the next watchdog tick */

/* --- video_clock.c: clocks and SDRAM --------------------------------------------------- */
/* SDRAM clock (PLL2), MHz */
#define SDRAM_180    0u
#define SDRAM_210    1u
#define SDRAM_282    2u
#define SDRAM_306    3u                   /* test only, also: PLL2 didn't lock */
#define SDRAM_273    4u                   /* 2560x1440 at the input's rate */

/* Result of the read tap sweep (video_sdram_calibrate): index SDRAM_*. 273 MHz: from the first stream that needs it */
typedef struct {
    uint8_t tap;                         /* chosen tap; 0xFF = not tested, or none is good enough */
    uint8_t win;                         /* length of the passing run it was centred in; 0xFF = not tested */
    uint8_t pass[4];                     /* tap n passed = bit (n & 7) of [n >> 3] */
} sdram_cal_t;
extern __xdata sdram_cal_t sdram_dbg_cal[5];
extern __xdata uint8_t vid_dbg_pll2_fast;   /* clock now, SDRAM_* */
extern __xdata uint8_t sd_level;            /* clock of the stream, SDRAM_* */
extern __xdata uint8_t frc_low_latency;     /* the latency setting */
extern __xdata uint8_t vid_dbg_pwr_save;
extern __xdata uint8_t vid_dbg_pll2_mode;
#define SDRAM_WIN_MIN   7u               /* fewer passing taps at 273 or 282 MHz: not fit for it */
void    video_clock_init(void);
uint8_t video_pll2_rate(uint8_t fast);
void    video_apply_pixel_clock(uint8_t f006_val);
void    video_power_down(void);
void    video_power_down_now(void);
void    video_power_up(uint8_t f006_val);
void    video_sdram_calibrate_fast(void);
uint8_t video_sdram_tap_for_clock(void);
void    video_frc_apply_buffers(void);

/* --- video_want.c: clocks for a mode -------------------------------------------------- */
void    video_want_fast(uint16_t out_w);    /* sets sd_level and usb_level */
uint8_t video_wants_210(uint16_t out_w);
uint8_t video_is_60(void);                  /* 2560x1440 at the input's rate */

/* --- video_timing.c: output timing, input fit, scaler ---------------------------------- */
/* match_in.low */
#define MATCH_LOW    0x01u   /* low-latency setting */
#define MATCH_SS     0x02u   /* USB SuperSpeed */
#define MATCH_MJPEG  0x04u
#define MATCH_SMALL  0x08u   /* gl_dbg_small */
#define MATCH_60     0x10u   /* video_is_60() */
typedef struct {
    uint16_t w, h;
    uint8_t  is_120hz;       /* 720p YUY2 at 120 fps */
    uint8_t  low;            /* MATCH_* */
    uint32_t tin, treq;      /* input and requested frame period, 24 MHz ticks */
} match_in_t;
extern __xdata match_in_t match_in;
uint8_t video_fill_ms(uint8_t new_clock);   /* time to wait in a stream start for a new picture in the SDRAM */
/* Most lines and pixels per line of an output frame */
#define VTOT_MAX     4095u
#define HTOT_MAX     4094u
/* The result: divider (0xF006), totals, input periods per output frame (0 = not locked) */
extern __xdata uint8_t  match_f006;
extern __xdata uint16_t match_htot, match_vtot;
extern __xdata uint8_t  match_n;
extern __xdata uint8_t  match_gl;           /* 1 = the genlock may run with this timing (<= 1080p, 2560x1440 at 50/60) */
extern __xdata uint8_t  match_cad;          /* m: m output frames in m + 1 input periods, 0 = whole periods */
extern __data  uint32_t match_tmp;          /* scratch */
extern __xdata uint32_t match_num;
extern __xdata uint8_t  vid_dbg_big_div;
extern __xdata uint16_t vid_dbg_big_htot;
extern __xdata uint8_t  big_slow;
extern __xdata uint32_t cur_ival;           /* committed UVC frame interval (100 ns) */
extern __xdata uint8_t  vid_top;            /* output lines from VSYNC to the picture */
extern __xdata uint8_t  vid_dbg_frc_big;    /* 1 = one SDRAM buffer (> 1080p outputs) */
extern __xdata uint16_t g_disp_h;           /* height of the image in the output frame */
uint32_t div_round(uint32_t a, uint32_t b);
void    video_set_mode(uint16_t width, uint16_t height, uint32_t frame_interval_100ns, uint8_t is_mjpeg);
void    video_compute_matched_timing(void);
void    video_timing_forget(void);          /* compute it the next time, even if nothing it depends on has changed */
uint8_t video_big_fast_base(void);
void    video_configure_scaler(void);
void    video_latch(void);
void    video_apply_frc_drop(void);           /* and where the buffers are, for the latency setting and the timing */
uint8_t video_one_buffer(void);

/* --- genlock.c ------------------------------------------------------------------------- */
extern __xdata uint8_t  gl_dbg_state;       /* 0 off, 1 waiting for an input event, 2 locked */
void video_genlock_retime(void);
void video_genlock_reset(void);
extern __bit gl_latched;
extern __bit low_retime;
extern __bit gl_behind;                 /* tearfree, and the host takes longer than an input period for a frame */
extern __xdata uint16_t rd_dbg_htot, rd_dbg_htot_usb, rd_htot;

#endif /* VIDEO_INT_H */
