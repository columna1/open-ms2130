/* SPDX-License-Identifier: MIT */
/*
 * Output timing for an input and a UVC mode, input fit (SDRAM bandwidth) and scaler
 */
#include "video.h"
#include "handover.h"
#include "video_int.h"
#include "hw.h"
#include "ms2130_regs.h"
#include "hdmirx.h"
#include "uvc.h"
#include "usb_hid.h"

static __bit aspect_pillarbox = 1;
static __bit aspect_native;          /* VID_ASPECT_NATIVE (aspect_pillarbox is set too) */
static __bit g_top_left;             /* the last video_calc_geometry() puts the picture at (0, 0) */

/*
 * Scaler delay compensation (video_configure_scaler). Measured with a Pi 5 drawing a 1-px
 * border and fiducial squares: the pre-scaler's filtered modes (0xF601 0x4B/0x53, 0xF609
 * 0x00/0x24) put the image one output pixel right and one line down, and the post-scaler's
 * vertical upscale one line down (row 0 black, last line half cut). No phase register was
 * found (0xF608, 0xF610..0xF617, 0xF65A/0xF65F, 0xF582/0xF58A; 0xF65A bits 5/6 only select
 * nearest-neighbour); the unfiltered modes (0xF601 0x43, 0xF609 0x03) are exact but alias.
 *   sc_h_pre / sc_v_pre: the pre-scaler writes one extra pixel / line to SDRAM and the image
 *     window starts one pixel / line early, so the delayed first sample is outside the frame.
 *   sc_v_post: the window starts and ends one line early (a window taller than the
 *     post-scaler output corrupts its second line); only the last line is lost, as before.
 */
static __bit sc_h_pre, sc_v_pre, sc_v_post;      /* 1 = compensated */

/* Active image window: start and end column, then start and end line twice */
static __xdata uint16_t win_x0, win_x1, win_y0, win_y1;

static void write_window(uint16_t reg) {
    volatile __xdata uint16_t *w = (volatile __xdata uint16_t *)reg;
    *w++ = win_x0;
    *w++ = win_x1;
    *w++ = win_y0;
    *w++ = win_y1;
    *w++ = win_y0;
    *w = win_y1;
}

/*
 * Output timing for an input and a UVC mode (video_compute_matched_timing). What it depends on, and the
 * same from the last time: nothing to do if nothing changed.
 */
__xdata match_in_t match_in;
static __xdata match_in_t match_last;       /* what the last timing was computed for */

__xdata uint8_t  match_f006;
__xdata uint16_t match_htot;
__xdata uint16_t match_vtot;
static __xdata uint32_t match_target_px;
static __xdata uint32_t match_best_err;
static __xdata uint32_t match_prod;
__data uint32_t match_tmp;
__xdata uint32_t match_num;
static __xdata uint32_t match_den;
static __xdata uint16_t match_h_min;
static __xdata uint16_t match_v;
static __xdata uint16_t match_h;
static __xdata uint32_t match_tout;      /* chosen output frame period, 24 MHz ticks */

static __bit match_frc_drop;  /* input faster than output */
__xdata uint8_t  match_n;         /* output period = n input periods (0 = not locked) */
/* 0 = no genlock for outputs up to 1080p. HID-writable for A/B measurements, takes
 * effect at the next stream start */
__xdata uint8_t  gl_dbg_small = 1u;
__xdata uint8_t  match_cad;       /* m: m output frames in m + 1 input periods (60 Hz -> 50 fps: 5), see gl_cadence */
static __xdata uint8_t  match_k;         /* vtot holds k read-out periods: a slow output read at full speed */
__xdata uint8_t  match_gl;        /* 1 = the genlock may run with this timing (<= 1080p, 2560x1440 at 50/60) */
#define GL_ROOM      6u                  /* spare blank lines the genlock needs to shorten a frame */
/* > 1080p outputs: output pixel clock divider (3 = 120 MHz) and htot (>= width + 76). 2636
 * leaves 1.2 ms per frame for the read to start after the write (MS2131 tests: 2593 gave
 * wrong pixels, an odd htot shifted the image by a pixel). */
__xdata uint8_t  vid_dbg_big_div = 3u;
__xdata uint16_t vid_dbg_big_htot = 2636u;
/* Read 2560x1440 at 160 MHz all the time up to this input pixel clock (kHz x 64 / 375 = 202 MHz:
 * 1440p50 CVT-RB has 200). Input + output rate within a line must stay below ~380 Mpx/s: 217 + 160
 * was pixel-exact, 225 + 160 had 94 % wrong pixels. 0 = always vid_dbg_big_div */
__xdata uint16_t vid_dbg_big_fast_raw = 34475u;
/* With the SDRAM at 282 MHz: a 240 MHz read (YUY2; MJPEG 160) next to inputs up to this pixel clock
 * (252 MHz). 241.5 + 240 Mpx/s was pixel-exact from 268.5 MHz on, so the limit is about 1.79 per MHz */
__xdata uint16_t vid_dbg_big_turbo_raw = 43008u;
__xdata uint8_t vid_top;                  /* output lines from VSYNC to the picture */
static __xdata uint8_t applied_top;       /* what video_configure_scaler() last programmed */
__xdata uint8_t big_slow;         /* 1 = the USB host can't take the 240 MHz read of this stream */

__xdata uint32_t cur_ival = 166666uL;  /* committed UVC frame interval (100 ns) */

/*
 * Input fit / OUT OF RANGE.
 *
 * SDRAM bandwidth: the FRC writes mem_w pixels per input line and the post-scaler reads mem_w
 * per output line. Measured with a Pi 5 (geom pattern, 1080p in at 60..90 Hz into every
 * output size and rate): with the output not frame-locked to the input, the stored image is
 * corrupted (write data lost, whole blocks shifted sideways) once
 *     mem_w * (input line rate + output line rate)
 * exceeds ~260 Mpx/s (258 good, 261.6 bad; e.g. 1080p68 -> 1080p60 = 275, 1080p90 ->
 * 1600x900@60 = 280, 1080p72 -> 1080p50 = 262), while 1080p66 -> 66 fps frame-locked 1:1 at
 * 282 was clean. Input line rate = pixel clock / input htot (0xE14E; both scaled from TMDS
 * clocks for deep colour), output line rate =
 * 480 MHz / (0xF006 + 1) / htot. Over budget, with fitting on (default), mem_w is reduced
 * (softer horizontally, like the 1440p/4K path); off, or if it would need < 320 px, the input
 * is OUT OF RANGE. A locked input whose size is outside 320..4096 x 240..2160 for ~0.5 s is
 * OUT OF RANGE too.
 */
__xdata uint8_t  vid_dbg_fit = 1u;           /* 1 = narrow mem_w to fit, 0 = OUT OF RANGE */
__xdata uint16_t vid_dbg_bw_budget = 250u;   /* Mpx/s, output free-running / dropping frames */
__xdata uint16_t vid_dbg_bw_1to1 = 290u;     /* Mpx/s, output frame-locked 1:1 to the input */
__xdata uint16_t vid_dbg_wide_mhz = 250u;    /* fitting above this pixel clock (MHz) sets 0xF038 bit 5 */
__xdata uint16_t vid_dbg_bw_fast = 360u;     /* Mpx/s with the SDRAM at 210 MHz (output or input > 1920 wide) */
__xdata uint8_t  vid_dbg_in_state = VID_IN_NO_SIGNAL; /* last video_calc_geometry() result */
__xdata uint16_t vid_dbg_mem_w;         /* stored (SDRAM) width of that result */
__xdata uint16_t vid_dbg_load;          /* unfitted SDRAM load, Mpx/s (0 = unknown) */
__xdata uint16_t vid_dbg_disp_w, vid_dbg_disp_h;  /* picture size in the UVC frame (video_configure_scaler) */
__xdata uint8_t  vid_dbg_layout;        /* VID_LAYOUT_* of that picture */
static __xdata uint32_t g_lr;
static __xdata uint32_t g_tmp;
__xdata uint16_t g_disp_h;
static __xdata uint16_t g_in_w, g_in_h, g_disp_w, g_mem_w, g_mem_h;
static __bit g_fit_wide;
static __xdata uint8_t  applied_state = 0xFFu;   /* what video_configure_scaler() last programmed */
static __xdata uint16_t applied_mem_w;
/* Stored image over one FRC buffer (2^20 words = 2,097,152 px, e.g. 2560x1440): one buffer
 * 0x000000..0x1FFFFF that the output reads while the input writes it, kept tear-free by
 * the genlock (video_genlock_poll) */
__xdata uint8_t vid_dbg_frc_big;

/* a / b, rounded */
uint32_t div_round(uint32_t a, uint32_t b) {
    return (a + (b >> 1)) / b;
}

/* Size of the image along the axis that doesn't fill the output (black bars): num / den, even */
static uint16_t fit_axis(uint32_t num, uint16_t den, uint16_t out) {
    uint16_t size = (uint16_t)div_round(num, den) & (uint16_t)~1u;
    if (out - size <= 4u) size = out;
    if (size < 64u) size = 64u;
    return size;
}

/* The input's pixel clock is over vid_dbg_wide_mhz: the front end needs two pixels per clock */
static uint8_t in_too_fast(void) {
    return ((uint16_t)((uint32_t)hdmirx_get_pixclk_raw() * 3uL >> 9) > vid_dbg_wide_mhz) ? 1u : 0u;
}

/* 1 = this output needs the SDRAM at 210 MHz: over 1920 wide always, and a smaller one for an input like 2560x1440, which
 * it shows sharper then (video_calc_geometry), on a chip whose sweep at that clock found enough taps */
uint8_t video_wants_210(uint16_t out_w) {
    static __xdata uint16_t w, h;
    if (out_w > 1920u || vid_dbg_pll2_mode == 2u) return 1u;
    if ((uint8_t)(sdram_dbg_cal[SDRAM_210].win - SDRAM_WIN_MIN) > 32u - SDRAM_WIN_MIN) return 0u;     /* 0xFF: not tested */
    return (hdmirx_get_input_size(&w, &h) && w > 1920u && (w >> 1) < out_w && !in_too_fast()) ? 1u : 0u;
}

static uint8_t video_calc_geometry(uint16_t out_w, uint16_t out_h) {
    uint8_t st = VID_IN_LIVE;
    uint16_t in_htot, budget, pix_mhz, pic_w, pic_h;

    usb_hid_drain();                         /* ~2 ms of divisions */

    g_in_w = out_w;
    g_in_h = out_h;
    g_disp_w = out_w;
    g_disp_h = out_h;
    g_fit_wide = 0u;
    vid_dbg_load = 0u;

    if (!hdmirx_get_input_size(&g_in_w, &g_in_h)) {
        g_in_w = out_w;
        g_in_h = out_h;
        g_mem_w = out_w;
        g_mem_h = out_h;
        if (!hdmirx_is_locked())              st = VID_IN_NO_SIGNAL;
        else if (hdmirx_input_unsupported())  st = VID_IN_OOR_SIZE;
        goto done;
    }
    /* The shape of the picture. An interlaced input comes as fields (1080i: 1920x540), and each is shown as a frame of
     * the full height. 480i and 576i are too slow for HDMI and come with every pixel sent twice (1440x240, 1440x288),
     * or four times */
    pic_w = g_in_w;
    pic_h = g_in_h;
    if (hdmirx_is_interlaced()) {
        pic_h <<= 1;
        if (pic_w >= 1440u && pic_h <= 576u) pic_w = 720u;
    }
    g_top_left = aspect_native;
    if (aspect_native && pic_w <= out_w && pic_h <= out_h) {
        g_disp_w = pic_w;                    /* native: 1:1, no scaler; larger inputs are fitted below */
        g_disp_h = pic_h;
    } else if (aspect_pillarbox) {
        /* The input is narrower or wider than the output if pic_w / pic_h is less or more than out_w / out_h */
        g_lr  = (uint32_t)pic_w * out_h;
        g_tmp = (uint32_t)out_w * pic_h;
        if (g_lr < g_tmp)      g_disp_w = fit_axis(g_lr, pic_h, out_w);     /* pillarbox: 4:3 inside 16:9 */
        else if (g_lr > g_tmp) g_disp_h = fit_axis(g_tmp, pic_w, out_h);    /* letterbox: 16:9 inside 4:3 */
    }
    g_mem_w = (g_in_w < g_disp_w) ? g_in_w : g_disp_w;
    g_mem_h = (g_in_h < g_disp_h) ? g_in_h : g_disp_h;
    /* Wide-input (> 1920 px, 0xF038 bit 5): cap SDRAM line width to in_w / 2
     * (pre_h >= 2.0x) to stay within the MS2130 pre-scaler/SDRAM write rate
     * (e.g. 4K30 -> 1920x1080). With the SDRAM at 210 MHz (video_want_fast) and one pixel per clock (bit 5 clear) an
     * input up to vid_dbg_wide_mhz is stored at the full width: 2560x1440@60 -> 1920x1080 kept 89 % of the horizontal
     * detail of small text instead of 53. At 180 MHz that corrupted 87 % of the pixels.
     * Outputs wider than 1920 run the SDRAM at 210 MHz and store the full width
     * (2560x1440@60 -> 2560x1440, pixel-exact), limited only by the budget below. */
    if (g_in_w > 1920u && out_w <= 1920u && g_mem_w > (g_in_w >> 1)
        && (!sd_level || in_too_fast())) g_mem_w = g_in_w >> 1;

    /* SDRAM load (needs the output timing: video_compute_matched_timing() ran first) */
    in_htot = hdmirx_get_input_htot();
    if (in_htot <= g_in_w || match_htot == 0u) goto done;
    g_lr = (uint32_t)hdmirx_get_pixclk_raw() * 375uL / 64uL;        /* pixel clock, kHz */
    pix_mhz = (uint16_t)(g_lr / 1000uL);
    g_lr = g_lr * 1000uL / in_htot;                                 /* input line rate, Hz */
    g_tmp = ((uint32_t)match_f006 + 1uL) * (uint32_t)match_htot;
    g_lr += 480000000uL / g_tmp;                                    /* + output line rate */
    g_tmp = (uint32_t)g_mem_w * g_lr / 1000000uL;
    vid_dbg_load = (uint16_t)g_tmp;
    /* A fast read (match_k) is locked to the input as well, never in a random phase */
    budget = (match_in.tin != 0uL && ((match_tout == match_in.tin && !match_frc_drop) || match_k > 1u))
           ? vid_dbg_bw_1to1 : vid_dbg_bw_budget;
    /* Not for a smaller input that came after a wide one, in a stream that keeps the 210 MHz: what counts there is the
     * pixel rate within a line. 1080p100 (297 MHz) is 344 Mpx/s on average, and 89 % of the pixels were wrong */
    if (sd_level && (out_w > 1920u || g_in_w > 1920u)) budget = vid_dbg_bw_fast;
    /* A 240 MHz read is only used next to inputs up to vid_dbg_big_turbo_raw, and that is pixel-exact at any
     * htot: 252 MHz with htot 2640 and rd_dbg_htot_usb come to 473 */
    if (sd_level >= SDRAM_282) budget += (match_f006 == 1u) ? 120u : 90u;
    if (g_tmp <= budget) goto done;
    if (!vid_dbg_fit) {
        st = VID_IN_OOR_BW;
        goto done;
    }
    g_tmp = (uint32_t)budget * 1000000uL / g_lr;                    /* widest that fits */
    if (pix_mhz > vid_dbg_wide_mhz && g_in_w <= 1920u) {
        /* Very fast input: two pixels per clock in the front end, as for 4K30 */
        g_fit_wide = 1u;
        if (g_tmp > (uint32_t)(g_in_w >> 1)) g_tmp = g_in_w >> 1;
    }
    if (g_tmp < 320uL) {
        st = VID_IN_OOR_BW;
        goto done;
    }
    if (g_mem_w > (uint16_t)g_tmp) g_mem_w = (uint16_t)g_tmp & (uint16_t)~1u;
    st = VID_IN_FITTED;
done:
    usb_hid_drain();
    /* Shrinking horizontally, the pre-scaler writes at most 2048 px per line: 4K30 into
     * 2560x1440 stored 2560 wide lost everything right of x = 2048 (any 0xF601 filter);
     * stored 2048 wide and stretched by the post-scaler it is whole. 1:1 is not limited. */
    if (g_mem_w < g_in_w && g_mem_w > 2048u) g_mem_w = 2048u;
    vid_dbg_in_state = st;
    vid_dbg_mem_w = g_mem_w;
    return st;
}

/* Scaling ratio, 4.12 fixed point */
static uint16_t ratio(uint16_t from, uint16_t to) {
    if (from == to) return 0x1000u;
    return (uint16_t)(((uint32_t)from << 12) / to);
}

/* Pixels from the start of a line to the picture. > 1080p: short lines, see vid_dbg_big_htot */
#define HDE_START      96u
#define HDE_START_BIG  60u

static const __code regop_t scaler_table[] = {
    REG_WR(0xF610, 0x0F),
    REG_WR(0xF611, 0x5B),
    REG_WR(0xF612, 0x03),
    REG_WR(0xF613, 0x10),
    REG_WR(0xF614, 0x0C),
    REG_WR(0xF615, 0x03),
    REG_WR(0xF65A, 0x00),
    REG_END
};

/* Pre-scaler, post-scaler, image windows and SDRAM layout for the current output (cur_out_*) */
void video_configure_scaler(void) {
    static __xdata uint16_t pre_h, pre_v, post_h, post_v;
    uint16_t hde_start = (cur_out_w > 1920u) ? HDE_START_BIG : HDE_START;
    uint8_t v;

    applied_top = vid_top;
    applied_state = video_calc_geometry(cur_out_w, cur_out_h);
    applied_mem_w = g_mem_w;
    /* Stored <= input and <= displayed size: the pre-scaler only shrinks, the post-scaler only enlarges */
    pre_h  = ratio(g_in_w, g_mem_w);
    pre_v  = ratio(g_in_h, g_mem_h);
    post_h = ratio(g_mem_w, g_disp_w);
    post_v = ratio(g_mem_h, g_disp_h);

    /* Delay compensation (see above). The wide-input path (0xF038 bit 5) is exact horizontally
     * (4K -> 1080p measured), so only V is compensated there. */
    sc_v_pre  = (pre_v != 0x1000u);
    sc_v_post = (!sc_v_pre && post_v != 0x1000u);

    /* Wide-input (> 1920 px, e.g. 1440p/4K), a fitted very fast input, or YCbCr 4:2:0:
     * half-clock flag (0xF038 bit 5). Not for a wide input of which more than half is stored for a smaller output */
    v = (g_fit_wide || (g_in_w > 1920u && (cur_out_w > 1920u || g_mem_w <= (g_in_w >> 1))));
    sc_h_pre = (pre_h != 0x1000u && !v);
    if (v || hdmirx_get_colorspace() == HDMI_CS_YCBCR420) REG_VID_IN_FMT |= 0x20u;
    else REG_VID_IN_FMT &= (uint8_t)~0x20u;

    /* Pre-scaler H/V filters by downscale ratio (supports 480p..4K30 -> 1080p/720p) */
    v = 0x47u;
    if (pre_h != 0x1000u) {
        if (pre_h < 0x2000u)      v = 0x4Bu; /* 1x < r < 2x */
        else if (pre_h < 0x4000u) v = 0x53u; /* 2x <= r < 4x (4K) */
        else                      v = 0x63u; /* >= 4x */
    }
    XREG(REG_PRESCALE_H_FILT)    = v;
    XREG16(REG_PRESCALE_H_RATIO) = pre_h;
    XREG16(REG_PRESCALE_IN_W)    = g_in_w;
    XREG16(REG_PRESCALE_MEM_W)   = g_mem_w + sc_h_pre;
    XREG(0xF608) = 0x11;
    v = 0x03u;
    if (sc_v_pre) v = (pre_v < 0x4000u) ? 0x00u : 0x24u;   /* 1x < r < 4x (4K), >= 4x */
    XREG(REG_PRESCALE_V_FILT)    = v;
    XREG16(REG_PRESCALE_V_RATIO) = pre_v;
    XREG16(REG_PRESCALE_IN_H)    = g_in_h;
    XREG16(REG_PRESCALE_MEM_H)   = g_mem_h + sc_v_pre;
    run_table(scaler_table);

    /* Post-scaler (SDRAM -> centered disp_w x disp_h active window) */
    XREG16(REG_POSTSCALE_H_RATIO) = post_h;
    XREG16(REG_POSTSCALE_V_RATIO) = post_v;
    XREG(0xF65F) = 0x06;
    XREG16(REG_POSTSCALE_OUT_W)   = g_disp_w + sc_h_pre;
    XREG16(REG_POSTSCALE_OUT_H)   = g_disp_h + sc_v_pre;

    usb_hid_drain();

    /* Windows 0 and 2: the image, centered (native: top-left). Window 1: the full UVC output frame (black outside of it) */
    win_x0 = hde_start;
    win_y0 = vid_top;
    v = 0u;
    if (g_top_left) {
        v = VID_LAYOUT_TOP_LEFT;
    } else {
        win_x0 += ((cur_out_w - g_disp_w) >> 1) & (uint16_t)~1u;
        win_y0 += (cur_out_h - g_disp_h) >> 1;
    }
    if (applied_state == VID_IN_LIVE && g_in_w == g_disp_w && g_in_h == g_disp_h && g_mem_w == g_in_w
        && g_mem_h == g_in_h) {
        v |= VID_LAYOUT_1TO1;
    }
    vid_dbg_layout = v;
    vid_dbg_disp_w = g_disp_w;
    vid_dbg_disp_h = g_disp_h;
    win_x1 = win_x0 + g_disp_w;
    win_x0 -= sc_h_pre;
    win_y1 = win_y0 + g_disp_h - sc_v_post;
    win_y0 -= sc_v_pre + sc_v_post;
    write_window(REG_TG_WIN0);
    write_window(REG_TG_WIN0 + 24u);
    win_x0 = hde_start;
    win_x1 = hde_start + cur_out_w;
    win_y0 = vid_top;
    win_y1 = vid_top + cur_out_h;
    write_window(REG_TG_WIN0 + 12u);

    /* SDRAM FRC stride = stored width / 2 in 32-bit words (1921 x 1081 still fits a buffer) */
    pre_h = (g_mem_w >> 1) + sc_h_pre;
    XREG16(0xF597) = pre_h;
    XREG16(0xF599) = pre_h;
    /* One buffer for every > 1080p output, also if two would fit (1080p and smaller inputs): the genlock
     * then keeps the frames whole and the latency the same. With two it doesn't run there, and with the
     * low-latency setting the read drifted through the write */
    v = (cur_out_w > 1920u || (uint32_t)pre_h * (uint16_t)(g_mem_h + 1u) > 0x100000uL);
    if (v != vid_dbg_frc_big) {
        vid_dbg_frc_big = v;
        video_apply_frc_drop();
    }
}

/* The timing and scaler registers take effect */
void video_latch(void) {
    XREG(REG_TG_LATCH_ADDR) = 0x01;
    gl_latched = 1u;
    XREG(REG_VID_LATCH) = 0x01;
}

void video_update_scaler(void) {
    video_configure_scaler();
    video_latch();
    /* The input may have become (or stopped being) OUT OF RANGE for the committed mode */
    uvc_on_input_changed();
}

void video_set_pillarbox(uint8_t mode) {
    aspect_pillarbox = (mode != VID_ASPECT_STRETCH);
    aspect_native = (mode == VID_ASPECT_NATIVE);
    video_update_scaler();
}

/* 0xF006 of a faster read for this input, 0 = none. Low-latency setting, SuperSpeed, 2560x1440 in (with the
 * SDRAM at 282 MHz also smaller inputs, enlarged: fewer pixels per line to write and to read), and the output
 * at most every second input frame (1:1 the read has to wait for the write anyway, and so it does for an input
 * under 40 Hz: it takes over 24 ms to write the frame, a fast read 16..24) */
uint8_t video_big_fast_base(void) {
    uint16_t raw;
    if (!frc_low_latency || match_n < 2u || match_in.tin > 600000uL || !usb_hid_is_superspeed()) return 0u;
    raw = hdmirx_get_pixclk_raw();
    if (!raw || !hdmirx_get_input_size(&match_h, &match_v) || match_h > 2560u || match_v > 1440u) return 0u;
    if (sd_level >= SDRAM_282 && raw <= vid_dbg_big_turbo_raw) return (cur_is_mjpeg || big_slow) ? 2u : 1u;
    return (raw <= vid_dbg_big_fast_raw && match_h == 2560u && match_v == 1440u) ? 2u : 0u;
}

void video_timing_forget(void) {
    match_last.w = 0u;
}

/* Compare what the timing depends on with the last time, and keep it for the next */
static uint8_t match_changed(void) {
    uint8_t i, v, changed = 0u;
    for (i = 0u; i < sizeof(match_in); i++) {
        v = ((__xdata uint8_t *)&match_in)[i];
        if (((__xdata uint8_t *)&match_last)[i] != v) {
            ((__xdata uint8_t *)&match_last)[i] = v;
            changed = 1u;
        }
    }
    return changed;
}

static void match_clamp(uint16_t lo, uint16_t hi) {
    if (match_tmp < lo) match_tmp = lo;
    if (match_tmp > hi) match_tmp = hi;
}

/* Over 1080p: 120 MHz read (160 MHz corrupted the 2560-wide store of a 1440p60 input;
 * slower inputs: video_big_fast_base) and short lines, so a frame is read out in
 * ~31.6 ms: one 4M-px buffer is written while it is read, and the genlock keeps the
 * read just behind the write.
 * vtot sets the rate (up to VTOT_MAX: 15 fps at 2636). */
static void video_match_big(void) {
    uint8_t div;
    match_f006 = vid_dbg_big_div;
    match_htot = vid_dbg_big_htot;
    if (match_htot < match_in.w + 76u) match_htot = match_in.w + 76u;
    if (match_in.tin != 0uL) {
        /* Always n whole input periods (unlocked, 47 % of the frames tore: 30 fps from
         * 50 Hz), the nearest to the request but at least the read-out time: 30 fps
         * from 50 or 75 Hz runs at 25 */
        match_num = (uint32_t)(match_in.h + 24u) * match_htot * (uint8_t)(match_f006 + 1u) / 20uL;   /* read-out time */
        if (!match_n) {
            match_tmp = match_in.tin;           /* nearest whole number of periods */
            while (match_tmp + (match_in.tin >> 1) < match_in.treq) match_tmp += match_in.tin;
        }
        while (match_tmp < match_num) match_tmp += match_in.tin;
        match_n = (uint8_t)(match_tmp / match_in.tin);
        match_tout = match_tmp;
        match_frc_drop = (match_n > 1u);
        /* If the longer frame still fits vtot (not 12.5 fps) */
        div = (match_in.w == 2560u) ? video_big_fast_base() : 0u;
        if (div == 1u) {
            if (match_tmp / rd_htot * 10uL < VTOT_MAX) {
                match_htot = rd_htot;
                match_f006 = 1u;
            } else {
                div = 2u;
            }
        }
        if (div == 2u && match_f006 > 2u
            && match_tmp / match_htot * 20uL / 3uL < VTOT_MAX) match_f006 = 2u;
    }
    match_tmp = div_round(match_tmp * 20uL / (uint16_t)(match_f006 + 1u), match_htot);
    match_clamp(match_in.h + 24u, VTOT_MAX);
    match_vtot = (uint16_t)match_tmp;
}

/*
 * Output frame period, pixel clock divider (0xF006) and even htot x vtot.
 *
 * Period: the committed UVC frame interval is honoured, locked to the measured HDMI input
 * period (0xE160, 24 MHz ticks) wherever that is possible, so the cadence has no judder:
 *   - input not faster than requested (within 10 %): 1:1 with the input (59.94 Hz for a
 *     60 fps request; a 30 Hz source stays 30 fps rather than repeating frames);
 *   - input faster: the nearest integer divisor of the input rate if it is within 5 % of
 *     the request (60 Hz -> 30/20/10 fps, 120 Hz -> 60), else free-running at the requested
 *     rate; the FRC drops input frames (0xF58E bit 1) in both cases;
 *   - input less than 1.5 times as fast (60 Hz -> 50 fps, 75 -> 60) and one frame buffer: m of m + 1 input
 *     frames, locked (match_cad; not at High-Speed);
 *   - 720p YUY2 at 120 fps from a ~60 Hz source: 2:1 (every frame twice);
 *   - no input measurement: free-running at the requested rate.
 * Pixel clock: like stock, standard-looking blanking and a slower clock for lower rates
 * (stock 1080p10 = 2133 x 1125 at 24 MHz), which also spreads a frame over its period
 * (lower USB burst rate). 160 MHz (0xF006 = 2) at most, 240 for 2560x1440 at the input's rate (MATCH_60).
 * The (htot, vtot) search is a single-division incremental 2D scan (< 1 ms on the 8051),
 * cached. It takes the smallest vtot within ~30 ppm of the target (else the closest): the
 * data of one frame leaves during its active lines, so extra vertical blanking raises the
 * rate USB must sustain (720x480@60 needed 46.8 MB/s at vtot 542, 43.7 at 507; that
 * matters at High-Speed, where ~41.5 MB/s modes were already dropping frames).
 * For match_in.w, .h, .is_120hz and cur_ival.
 */
void video_compute_matched_timing(void) {
    uint8_t div, low;

    usb_hid_drain();                         /* a few ms */
    /* What the fast read below depends on */
    low = frc_low_latency;
    if (usb_hid_is_superspeed()) low |= MATCH_SS;
    if (cur_is_mjpeg)            low |= MATCH_MJPEG;
    if (gl_dbg_small)            low |= MATCH_SMALL;
    if (sd_level >= SDRAM_282 && video_is_60()) low |= MATCH_60;
    match_in.low  = low;
    match_in.tin  = hdmirx_get_frame_ticks();
    match_in.treq = (cur_ival * 12uL) / 5uL;         /* 100 ns -> 24 MHz ticks */
    /* Not for 2560 wide with low latency: video_big_fast_base() also depends on the input's pixel clock
     * and size and on the USB speed (a 225 MHz input after a 200 MHz one with the same frame period
     * was read at 160 MHz, 97 % wrong pixels; found by columna1). No search there, so it is short */
    if (!match_changed() && !(match_in.w == 2560u && frc_low_latency)) return;

    match_frc_drop = 0u;
    match_n = 0u;
    match_k = 1u;
    match_cad = 0u;
    match_gl = 0u;
    match_tmp = match_in.treq;
    if (match_in.tin != 0uL) {
        if (match_in.is_120hz && match_in.tin >= 350000uL) {     /* below ~69 Hz: every frame twice */
            match_tmp = match_in.tin >> 1;
        } else if (match_in.tin + match_in.tin / 10uL >= match_in.treq) {
            match_tmp = match_in.tin;
            match_n = 1u;
        } else {
            match_n = (uint8_t)div_round(match_in.treq, match_in.tin);   /* nearest n >= 1 */
            match_tmp = match_n * match_in.tin;
            match_frc_drop = 1u;
            if (u32_abs_diff(match_tmp, match_in.treq) > match_in.treq / 20uL) {
                match_tmp = match_in.treq;
                if (match_n == 1u && ((low & MATCH_60) || (match_in.w <= 1920u && (low & (MATCH_LOW | MATCH_SS)) == (MATCH_LOW | MATCH_SS)))) {
                    match_cad = (uint8_t)div_round(match_in.tin, match_in.treq - match_in.tin);
                    match_tmp = match_in.tin + match_in.tin / match_cad;
                    match_frc_drop = 0u;     /* the genlock picks the frame to leave out */
                } else {
                    match_n = 0u;
                }
            }
        }
    }
    vid_top = 20u;
    match_h_min = match_in.w + HDE_START + 16u;   /* 16 = front porch */
    if (low & MATCH_60) {
        match_h_min -= HDE_START - HDE_START_BIG;
        vid_top = 6u;
    }
    match_tout = match_tmp;

    if (match_in.w > 1920u && !(low & MATCH_60)) {
        video_match_big();
        return;
    }

    /* Low latency at a fraction of the input rate (1080p60 -> 30, 720p120 -> 60): read the frame as fast
     * as at 60 fps (720p YUY2: 120 fps) and wait in the blanking (vtot x k). Spread over the whole
     * output period, the frame was complete 16 ms later, and the next input frame overtook the read
     * in the one buffer: every frame was torn. Not on USB 2.0: detailed MJPEG frames that just fit it
     * at 30 fps (1 MB) took 104 ms instead of 32 when they came in half the time.
     * div = input periods the read takes. Locked just behind the write of its frame, the next one reaches it
     * after 1 / (div - 1) of the picture: 1 is safe, 2 with some more blanking (below), and from 3 on (120 Hz
     * -> 10 fps) it tears. That one still reads fast: the slow read tore just as often, dropping frames
     * didn't help in any phase, and it took 190 ms instead of 32.
     * With two buffers (tearfree) too, if the read takes one input period: whole after 33 ms instead of 49 */
    if ((low & (MATCH_SMALL | MATCH_SS)) == (MATCH_SMALL | MATCH_SS) && match_n > 1u) {
        for (div = 1u; div < match_n; div++) {
            if (div > 1u && !(low & MATCH_LOW)) break;
            if (match_n % div) continue;
            match_num = div * match_in.tin;
            if (match_num < 380000uL                             /* 63 Hz */
                && (match_num < 190000uL || match_in.w > 1280u || match_in.h > 720u || (low & MATCH_MJPEG))) continue;
            match_k = match_n / div;
            if ((match_in.h + 100u) * match_k <= VTOT_MAX) break;
            match_k = 1u;
        }
        match_tmp /= match_k;
    }

    /* Divider: the slowest clock that still fits ~standard blanking, then fit htot <= cap */
    match_num = match_tmp * 20uL;                    /* pixels per frame x divider */
    match_tmp = match_num / ((uint32_t)(match_in.w + 112u + (match_in.w >> 2)) * (uint16_t)(match_in.h + 45u));
    match_clamp((low & MATCH_60) ? 2u : 3u, 256u);
    div = (uint8_t)(match_tmp - 1uL);                /* 0xF006 value */
    match_h = (match_in.w << 1) + 112u;
    if (match_h > HTOT_MAX) match_h = HTOT_MAX;
    match_den = (uint32_t)match_h * (uint16_t)(match_in.h + 100u);
    while (div < 0xFFu && match_num / (uint16_t)(div + 1u) > match_den) div++;
    match_f006 = div;
    match_target_px = div_round(match_num, (uint16_t)(div + 1u));

    match_v        = match_in.h + 24u;          /* vde_start(20) + height + 4 front porch */
    /* At High-Speed only with low latency, which tears without the lock (720x480@60: all frames or none, by chance) */
    if (match_n && (low & MATCH_SMALL) && (low & (MATCH_SS | MATCH_LOW))) match_v += GL_ROOM;
    /* A read over two input periods has to end before the next frame is written: that takes one period and
     * its picture, so the blanking has to be longer than half the input's. 120 Hz -> 1080p30 tore at line
     * 1068 in 9 of 10 frames with 33 lines. 120 Hz -> 1080p60, and 60 Hz -> 30 fps on USB 2.0, in every frame.
     * Up to 320 lines the blanking above is as long */
    if (match_in.h > 320u && (match_k > 1u ? match_k != match_n : (match_n == 2u && (low & MATCH_LOW))))
        match_v = match_in.h + 10u + (match_in.h >> 4);
    if (low & MATCH_60) match_v = match_in.h + 45u;   /* lines as short as the write's */
    match_htot     = match_h_min;
    match_vtot     = match_v;
    match_best_err = 0xFFFFFFFFuL;
    usb_hid_drain();

    /* Initial even h rounded UP at v_min */
    match_tmp = ((match_target_px + (match_v << 1) - 1uL) / (uint16_t)(match_v << 1)) << 1;
    match_clamp(match_h_min, HTOT_MAX);
    match_h    = (uint16_t)match_tmp;
    match_prod = match_tmp * match_v;

    /* Incremental scan: as v increases, h only steps down by 2 (add/sub only!) */
    while (match_v <= match_in.h + 100u) {
        match_num = match_target_px + match_v;
        while (match_h > match_h_min && match_prod > match_num) {
            match_h -= 2u;
            match_prod -= match_v << 1;
        }
        match_tmp = u32_abs_diff(match_prod, match_target_px);
        if (match_tmp < match_best_err) {
            match_best_err = match_tmp;
            match_htot = match_h;
            match_vtot = match_v;
            if (match_tmp <= match_target_px >> 15) break;      /* ~30 ppm */
        }
        match_v++;
        match_prod += match_h;
        if (!(match_v & 15u)) usb_hid_drain();
    }
    if (match_k > 1u) match_vtot *= match_k;
    if (gl_dbg_small && match_n && match_vtot >= match_in.h + 24u + GL_ROOM) match_gl = 1u;
}

/*
 * 0xF58E bit 1: FRC drops input frames. Needed when the input runs faster than the output
 * (120 Hz -> 1080p60): without it the double-buffer writer laps the reader and, depending on
 * the phase at stream start, every output frame was torn between two input frames. It must
 * stay clear otherwise: with it set, 60 Hz -> 720p120 repeated one frame forever.
 * (Measured with a Pi 5 page-flipping a frame counter; bit 5 of stock's 0x22 had no effect.)
 * Not with one buffer: the frame the FRC drops there is the one the output is about to read,
 * so it shows the one before it, one input period older, and has only ~0.6 ms until the frame after
 * overtakes it. The genlock picks the frames itself (see rd_hold).
 *
 * Locked 1:1 with two buffers, the bit makes the output read the frame that is being written, right behind the
 * write, instead of the one before it: 16.6 ms instead of 33.3 at 1080p60. The next frame goes into the other buffer, so
 * the read may be a whole input period late: with audio and status reads 7 of 2340 frames were torn from one buffer, and
 * none like this. But an output that starts within ~0.1 ms of the input frame tears (65 of 90 frames), and only the
 * genlock keeps it 0.5 ms behind. So that is for low latency. Tearfree leaves the bit clear: whole in any phase, as long
 * as the host keeps up. If it doesn't, the bit is set there as well (gl_watch_host).
 */
static uint8_t match_locked(void) {
    return (match_n == 1u && match_gl && !match_cad) ? 1u : 0u;
}

/* The low-latency setting up to 1080p uses one buffer where that is faster than two: for a fraction of the input rate
 * and for match_cad, where the genlock picks the frames. In a free-running output (match_n = 0) it only tore: 30 fps
 * from 50 Hz in 73 of 110 frames, and 720p120 from 60 Hz, which reads twice as fast as the input writes, in every
 * second frame. So did a slow read over three or more input periods (60 Hz -> 20 fps on USB 2.0: every frame) */
uint8_t video_one_buffer(void) {
    if (!frc_low_latency || match_locked() || (match_n > 2u && match_k == 1u)) return 0u;
    return match_n ? 1u : 0u;
}

/*
 * How long a stream start holds the output back after the input has been set up, in ms. The output reads the SDRAM from
 * its first frame on, and until the input has filled the buffers that is the picture of an earlier stream: up to two
 * frames of it, whole or with the old line length, in 8 of 12 starts at 60 fps after 2560x1440. Two input periods, for a
 * frame that has begun already and a whole one: with one it still came with two buffers.
 * Never seen, and so not waited for: at a fraction of the input's rate, and with low latency where that reads the newest
 * frame (match_locked()), unless the SDRAM got a new clock.
 */
uint8_t video_fill_ms(uint8_t new_clock) {
    if (match_n > 1u || (frc_low_latency && match_locked() && !new_clock)) return 0u;
    if (!match_in.tin) return 34u;                       /* not known yet: as for 60 Hz */
    return (uint8_t)(match_in.tin / 12000uL) + 1u;       /* at most 101: inputs have 20 Hz or more */
}

void video_apply_frc_drop(void) {
    video_frc_apply_buffers();
    if (!vid_dbg_frc_big && !video_one_buffer() && (match_frc_drop || ((frc_low_latency || gl_behind) && match_locked()))) REG_FRC_SYNC |= FRC_SYNC_DROP;
    else REG_FRC_SYNC &= (uint8_t)~FRC_SYNC_DROP;
    /* Watchdog ticks (~10 Hz, but loop-count based: allow 2x) per output frame */
    wd_frame_ticks = (uint8_t)(match_tout / 1200000uL + 1uL);
}

/* The input of a running stream can now fill 2560x1440 at 50 or 60 fps, but the stream started without (a console's
 * 24 or 30 Hz film) or without the USB clock for 60. Or it is now a wide one that a smaller output shows sharper with
 * the SDRAM at 210 MHz. Only a start can set them: the watchdog starts it again.
 * Which of the faster clocks it is doesn't matter */
static void clocks_recheck(void) {
    static __xdata uint8_t sd, usb;
    sd = sd_level;
    usb = usb_level;
    video_want_fast(cur_out_w);
    if ((video_is_60() && sd_level >= SDRAM_282 && (sd < SDRAM_282 || (usb_level && !usb))) || (sd_level && !sd)) wd_dbg_force = 2u;
    sd_level = sd;
    usb_level = usb;
}

/* Up to the next output VSYNC, at most ~100 ms. The frame that follows starts ~0.4 ms later */
static void video_wait_vsync(void) {
    uint16_t t = 1500u + 300u * (CPU_X - 1u);    /* the USB poll in it gets shorter */
    XREG(REG_TG_LATCH_ADDR) = 0x01;
    while ((XREG(REG_TG_LATCH_ADDR) & 0x01u) && --t) {
        delay_10us(5u);
        usb_hid_poll();
    }
}

/*
 * The input came back in another size. With the frame buffers of up to 1080p the output then stands still in about
 * one of four hot-plugs (0xF620 bit 0 stays set, 0xF041 reads 0), whenever the scaler is written, until the bridge
 * is reset. The watchdog did that 0.25 to 0.7 s later. In reset from the output VSYNC until the new values are in, it
 * costs one or two frames and damages none (with the reset after them: one in two times)
 */
void video_input_resized(void) {
    if (video_streaming && !vid_dbg_frc_big) video_wait_vsync();     /* it serves USB: the stream may end here */
    if (!video_streaming || vid_dbg_frc_big) {
        video_update_scaler();
        return;
    }
    video_bridge_hold();
    video_update_scaler();
    video_bridge_restart();
}

void video_update_framerate(void) {
    uint8_t f006_changed;
    if (!video_streaming) return;
    match_in.w = cur_out_w;
    match_in.h = cur_out_h;
    match_in.is_120hz = cur_is_120hz;
    video_compute_matched_timing();
    usb_hid_poll();                          /* the DWC3 event buffer lasts ~5 ms at 2560x1440 */
    if (!video_streaming) return;
    clocks_recheck();
    if (match_f006 != cur_f006 || match_htot != cur_htot || match_vtot != cur_vtot) {
        /* In the blanking. A pixel counter already past a shorter htot runs on for 65536 pixels, and inside the
         * picture that damages the frame (1080p60 -> 50 fps, a switch to low latency: 3 in 40). A line counter past
         * a shorter vtot stops the picture for 0.2 s. Over 1080p video_leave_60() has picked the moment */
        if (!vid_dbg_frc_big) {
            video_wait_vsync();
            if (!video_streaming) return;
        }
        f006_changed = (match_f006 != cur_f006) ? 1u : 0u;
        cur_f006 = match_f006;
        cur_htot = match_htot;
        cur_vtot = match_vtot;
        handover_rate(video_is_fast_fill());                 /* a 60 Hz input that goes on with 50 or 30, or comes back */
        if (f006_changed) {
            video_apply_pixel_clock(cur_f006);
        }
        XREG16(REG_TG_HTOT) = cur_htot;
        gl_latched = 1u;                     /* this frame may end late, and the watchdog may look right after this */
        if (!gl_dbg_state) {                 /* else the genlock writes it after the next VSYNC */
            XREG16(REG_TG_VTOT) = cur_vtot;
            XREG(REG_TG_LATCH_ADDR) = 0x01;
        }
        if (f006_changed && cur_is_mjpeg) {
            /* VPLL relock paused JPEG clock; cleanly re-sync encoder */
            video_bridge_restart();
        }
    }
    /* Also with the same output timing: 30 and 60 Hz inputs give the same 30 fps output, but not the
     * same input period and frames to skip */
    video_apply_frc_drop();
    video_genlock_retime();
    /* The SDRAM load depends on both line rates: refit if the result changed (last:
     * video_update_scaler() may switch the stream to OUT OF RANGE) */
    if (video_calc_geometry(cur_out_w, cur_out_h) != applied_state || g_mem_w != applied_mem_w
        || vid_top != applied_top) {
        video_update_scaler();
    }
}

/* The mode for the next video_compute_matched_timing() */
void video_set_mode(uint16_t width, uint16_t height, uint32_t frame_interval_100ns, uint8_t is_mjpeg) {
    cur_ival = frame_interval_100ns ? frame_interval_100ns : 166666uL;
    match_in.w = width;
    match_in.h = height;
    match_in.is_120hz = (!is_mjpeg && width == 1280u && height == 720u && frame_interval_100ns <= 100000uL);
}

/* Input state for the committed output mode (VID_IN_*), without touching the hardware */
uint8_t video_check_input(uint16_t out_w, uint16_t out_h, uint32_t frame_interval_100ns, uint8_t is_mjpeg) {
    if (!hdmirx_is_locked()) {
        vid_dbg_in_state = VID_IN_NO_SIGNAL;
        return VID_IN_NO_SIGNAL;
    }
    /* cur_ival is the committed interval whenever video is live, so this doesn't disturb it */
    video_set_mode(out_w, out_h, frame_interval_100ns, is_mjpeg);
    if (!video_streaming) {
        cur_is_mjpeg = is_mjpeg;
        video_want_fast(out_w);
    }
    video_compute_matched_timing();
    return video_calc_geometry(out_w, out_h);
}

uint8_t  video_get_input_state(void) { return hdmirx_is_locked() ? vid_dbg_in_state : VID_IN_NO_SIGNAL; }

void video_set_fit(uint8_t enabled) {
    vid_dbg_fit = enabled ? 1u : 0u;
    if (video_streaming) video_update_scaler();   /* refits, then re-checks the UVC path */
    else                 uvc_on_input_changed();  /* e.g. leave OUT OF RANGE when fitting is on */
}
