/* SPDX-License-Identifier: MIT */
#include "video.h"
#include "hw.h"
#include "ms2130_regs.h"
#include "dwc3.h"
#include "hdmirx.h"
#include "uvc.h"
#include "audio.h"
#include "usb_hid.h"
#include "settings.h"

static void write_u16le(uint16_t addr, uint16_t val) {
    XREG16(addr) = val;
}

static void write_u16be(uint16_t addr, uint16_t val) {
    XREG(addr)      = (uint8_t)(val >> 8);
    XREG(addr + 1u) = (uint8_t)val;
}

/*
 * PLL #2 (0xD120..0xD12B): SDRAM / Video System PLL.
 */
static const __code uint8_t pll2_cfg[6] = { 0x03, 0x01, 0x4A, 0xF4, 0x02, 0x00 };

/*
 * PLL2 rate. Fout = 24 MHz / M * N / P with 0xD121 = M - 1 (M = 4), 0xD122 = (N - 1) & 1,
 * 0xD123 = (N - 1) >> 1, 0xD124 bits 2:0 = P - 1; lock = 0xD12B bit 0. Stock: N = 150, P = 5
 * = 180 MHz. Fast: N = 140, P = 4 = 210 MHz (VCO 840 MHz), as the MS2131 1440p patches use.
 * A 2560-wide store of a 1440p60 input needs it: 2560x1440@59.95 in, read 1:1 at 96 MHz,
 * corrupted 97 % of the pixels at 180 MHz and none at 210 MHz (Pi 5 hash pattern). Only
 * changed while the SDRAM is powered down (video_stream_start) or idle (video_sdram_calibrate_fast).
 * Turbo: N = 188, P = 4 = 282 MHz, for the 240 MHz read of the low-latency setting. Only on chips that
 * passed video_sdram_calibrate_fast() at that clock and at 306 MHz.
 */
#define SDRAM_180    0u
#define SDRAM_210    1u
#define SDRAM_282    2u
#define SDRAM_306    3u                   /* test only, also: PLL2 didn't lock */
static const __code uint8_t pll2_n[4] = { 0x4Au, 0x45u, 0x5Du, 0x65u };   /* 0xD123, N is even */
__xdata uint8_t vid_dbg_pll2_fast = 0u;   /* PLL2 (SDRAM clock) now, SDRAM_* */
__xdata uint8_t vid_dbg_pll2_mode = 0u;   /* 0 = fast only for outputs > 1920 wide, 1 = never, 2 = always */

/* 1 = locked at that rate. 0 = not: the clock is unknown, and the next stream start sets it again */
static uint8_t video_pll2_rate(uint8_t fast) {
    uint16_t t;
    XREG(0xD123) = pll2_n[fast];
    XREG(0xD124) = (uint8_t)((XREG(0xD124) & 0xF8u) | (fast ? 0x03u : 0x04u));
    vid_dbg_pll2_fast = fast;
    delay_loops(200);                        /* the lock bit may still be the one of the old rate */
    for (t = 50000u; t; t--) {
        if (XREG(0xD12B) & 0x01) return 1u;
    }
    vid_dbg_pll2_fast = SDRAM_306;
    return 0u;
}

__xdata uint8_t sdram_turbo = 0u;         /* setting: 1 = 282 MHz allowed, 0 (default) = never above 210 MHz */
__xdata uint8_t sdram_dbg_tap3 = 0xFFu;   /* read tap at 282 MHz; 0xFF = not tested, or this chip isn't fit for it */
__xdata uint8_t sdram_dbg_win3 = 0xFFu;   /* taps in a row that passed at 282 MHz; 0xFF = not tested */
static __xdata uint8_t frc_low_latency = 0u;   /* see video_frc_apply_buffers */
/* SDRAM clock of the stream (SDRAM_*). Fixed while it runs, also when the latency setting changes */
static __xdata uint8_t sd_level = SDRAM_180;

static void video_want_fast(uint16_t out_w) {
    sd_level = SDRAM_180;
    if (vid_dbg_pll2_mode == 1u) return;
    if (vid_dbg_pll2_mode == 2u || out_w > 1920u) sd_level = SDRAM_210;
    if (out_w > 1920u && frc_low_latency && sdram_turbo && sdram_dbg_tap3 != 0xFFu) sd_level = SDRAM_282;
}

/*
 * PLL #3 / VPLL (0xD140..0xD156): Fractional Video Clock PLL (24 MHz reference).
 */
static __xdata uint8_t current_vpll_div = 0xFF;

static void video_vpll_set(uint8_t post_div_idx) {
    if (post_div_idx == current_vpll_div) return;

    /* Power down / gate VPLL before reconfiguring */
    XREG(0xD141) &= (uint8_t)~0x40;
    XREG(0xD140)  = (XREG(0xD140) & (uint8_t)~0x07) | 0x07;
    REG_PLL_GATE &= (uint8_t)~0x01;
    XREG(0xD141) &= (uint8_t)~0x02;

    /* VCO = 24 MHz * (106 + 2/3) = 2560.000 MHz (0x0AAAAB / 2^20 = 2/3).
     * Post-dividers give exact 2.000x output pixel clock for all 0xF006 dividers:
     *   idx 2 (/8)  = 320.0 MHz (for 0xF006=0x02, 160 MHz pclk)
     *   idx 3 (/16) = 160.0 MHz (for 0xF006=0x05,  80 MHz pclk)
     *   idx 4 (/32) =  80.0 MHz (for 0xF006=0x0B,  40 MHz pclk) */
    XREG(0xD148)  = 0x6A;
    XREG(0xD149)  = 0xAB;
    XREG(0xD14A)  = 0xAA;
    XREG(0xD14B)  = 0x0A;
    XREG(0xD147) |= 0x01; /* frac_en = 1 */

    /* Loop filter / charge pump */
    XREG(0xD140)  = (XREG(0xD140) & 0x0F) | 0x20;
    XREG(0xD143)  = 0x02;

    /* Post divider & update */
    XREG(0xD145)  = post_div_idx;
    XREG(0xD14F)  = 0x00;

    /* Power up & ungate VPLL (~10 ms settle) */
    XREG(0xD140) &= (uint8_t)~0x07;
    for (uint8_t d = 0; d < 20u; d++) {
        delay_loops(2000);
    }
    REG_PLL_GATE |= 0x01;
    XREG(0xD141) |= 0x02;
    XREG(0xD150)  = 0x01; /* latch */

    /* Wait for VPLL lock (0xD156 bits 2:0 == 0x07) */
    for (uint16_t t = 0; t < 50000u; t++) {
        if ((XREG(0xD156) & 0x07) == 0x07) break;
    }
    current_vpll_div = post_div_idx;
}

/*
 * Program output pixel clock divider (0xF006, pclk = 480 MHz / (div + 1)) together with a
 * VPLL of at least 2 x pclk (the MJPEG encoder & output serializer need it). Stock uses the
 * same three VPLL settings and leaves VPLL at the slowest one for every slower pixel clock
 * (measured: 0xF006 up to 0x75 = 4 MHz for 640x480 MJPEG @ 10 fps, D145 = 4).
 */
static void video_apply_pixel_clock(uint8_t f006_val) {
    uint8_t vpll_idx = 2u;     /* 0x02..0x04 (160..96 MHz) -> VPLL 320 MHz */
    if (f006_val >= 0x0Bu) {
        vpll_idx = 4u;         /* <= 40 MHz -> VPLL  80 MHz */
    } else if (f006_val >= 0x05u) {
        vpll_idx = 3u;         /* <= 80 MHz -> VPLL 160 MHz */
    }
    if (vpll_idx != current_vpll_div) {
        XREG(0xF006) = 0xF0u; /* hold output clock slow while VPLL relocks */
        video_vpll_set(vpll_idx);
    }
    XREG(0xF006) = f006_val;
}

/*
 * Idle power gating. While no live stream runs (host idle or suspended, or the CPU-drawn
 * NO SIGNAL screen), the scaler/FRC/output pipeline has nothing to do, but it kept running
 * at full rate: 132 mA from VBUS idle vs 180 mA streaming 1080p60, with HDMI locked.
 * Measured on a KM003C with a locked 1080p60 source, one block at a time:
 *   SDRAM clock idle (0xF014 = 0x32, 0xF015 bit 0)  -22 mA   (+ power-down/reset, see video_power_up)
 *   output pixel clock 0xF006 = 0 + VPLL power-down  -8 mA
 *   0xF003 = 0x00 (video/SDRAM clock enables)         -2 mA   (0xF004 bit 0: ~0)
 * -> ~100 mA idle. Left on: PLL2 (-1 mA, its init blocks), 0xF00D (audio clocks: UAC
 * capture must keep working without video), HDMI RX (input detection, telemetry and
 * instant stream start; the ~60 mA it costs is mostly the source's TMDS current into our
 * termination, which no 0xE2C0 / 0xFC0x / 0xF06x bit changed; only HPD low stops it).
 * The input measurement (E160; 0xF618 only once a stream has run since boot, it reads
 * 0x0001 when gated from boot, see hdmirx_poll) and audio keep working while gated. SDRAM content
 * is lost (no refresh), which is fine: every stream start rewrites the FRC buffers.
 * Writing vid_dbg_pwr_save = 0 over HID disables gating (for A/B measurements).
 */
__xdata uint8_t vid_dbg_pwr_save = 1u;    /* 1 = gate the pipeline while idle */
__xdata uint8_t vid_dbg_pwr_gated = 0u;   /* 1 = pipeline currently gated */
__xdata uint8_t vid_dbg_pwr_downs = 0u;   /* gate events (wrap-around) */
static __xdata uint8_t pwr_saved_f003 = 0xFFu;
static __xdata uint8_t pkt_flush_ticks = 0u;   /* post-stop packetizer flush, see video_pkt_flush_begin */

static void video_power_down_now(void) {
    vid_dbg_pwr_gated = 1u;
    vid_dbg_pwr_downs++;
#ifndef BOARD_MS2131 /* HDMI OUT needs the VPLL: stock leaves it and 0xF006 on while idle there (~8 mA) */
    XREG(0xF006) = 0x00u;                     /* output pixel clock off */
    XREG(0xD141) &= (uint8_t)~0x40;           /* VPLL power-down & gate (as video_vpll_set) */
    XREG(0xD140) |= 0x07u;
    REG_PLL_GATE &= (uint8_t)~0x01;
    XREG(0xD141) &= (uint8_t)~0x02;
    current_vpll_div = 0xFFu;                 /* next video_apply_pixel_clock() relocks it */
#endif
    XREG(0xF004) &= (uint8_t)~0x01;
    XREG(0xF014)  = 0x32u;                    /* SDRAM clock idle */
    XREG(0xF015) |= 0x01u;
    /* Full SDRAM power-down + controller reset, as stock does (see video_power_up) */
    XREG(0xF5CF) |= 0x20u;                    /* refresh/write inhibit */
    XREG(0xF5ED) &= (uint8_t)~0x01;           /* SDRAM power down */
    XREG(0xF00B) &= (uint8_t)~0x40;           /* SDRAM controller reset */
    pwr_saved_f003 = XREG(0xF003);
    XREG(0xF003)  = 0x00u;
}

static void video_power_down(void) {
    if (vid_dbg_pwr_gated || !vid_dbg_pwr_save) return;
    video_power_down_now();
}

uint8_t video_is_gated(void) {
    return vid_dbg_pwr_gated;
}

/*
 * Un-gating must bring the SDRAM back the way boot does: VPLL and output clock already
 * running, then power up, controller out of reset, init trigger (as stock's stream start
 * does). Otherwise the read capture comes up in a different timing state and the map of
 * working 0xF5C1 taps changes completely (UltraSemi stick: boot fails taps 12-20; restarting
 * only the clock (0xF014/0xF015, what this did before), or the full cycle with the VPLL off,
 * fails 4-6, 14-17 and 26-28), so the tap calibrated at boot can be a bad one for every
 * stream (~1.5% corrupted pixels). The VPLL rate doesn't matter, and relocking it later (a
 * different output mode) keeps the map; the FRC/timing registers and 0xF5C1 survive the
 * controller reset. f006_val = the new stream's 0xF006. Blocks ~40 ms (+ ~50 ms VPLL lock).
 */
static void video_power_up(uint8_t f006_val) {
    if (!vid_dbg_pwr_gated) return;
    vid_dbg_pwr_gated = 0u;
    XREG(0xF003)  = pwr_saved_f003;           /* includes bit 6, SDRAM clock enable */
    XREG(0xF004) |= 0x01u;
    video_apply_pixel_clock(f006_val);        /* VPLL + output clock before the SDRAM */
    XREG(0xF00B) |= 0x40u;                    /* SDRAM controller out of reset */
    XREG(0xF5ED) |= 0x01u;                    /* SDRAM power up */
    for (uint8_t d = 0; d < 20u; d++) {
        delay_loops(2000);
    }
    XREG(0xF5CF) &= (uint8_t)~0x20u;          /* release refresh/write inhibit */
    XREG(0xF014)  = 0x23u;                    /* SDRAM clock active */
    XREG(0xF015) &= (uint8_t)~0x01;
    XREG(0xF500) |= 0x01u;                    /* SDRAM init trigger */
}

static __xdata uint16_t cur_out_w = 1920u;
static __xdata uint16_t cur_out_h = 1080u;
static __xdata uint8_t  cur_is_120hz = 0u;
static __xdata uint8_t  cur_is_mjpeg = 0u;
static __xdata uint8_t  cur_f006 = 0x02u;
static __xdata uint16_t cur_htot = 2370u;
static __xdata uint16_t cur_vtot = 1125u;
static __xdata uint32_t cur_ival = 166666uL;  /* committed UVC frame interval (100 ns) */
static __xdata uint8_t  wd_frame_ticks = 1u;  /* watchdog ticks per output frame (>= 1) */
static __bit video_streaming = 0u;
static __bit video_aborted = 0u;
static __xdata int8_t   bcsh_brightness = 0;
static __xdata uint8_t  bcsh_contrast = 0x80u;
static __xdata uint8_t  bcsh_saturation = 0x80u;
static __xdata int8_t   bcsh_hue = 0;

static void video_apply_bcsh(void) {
    uint8_t luma_bypass   = 0u;
    uint8_t chroma_bypass = 0u;

    /* Preserve bit-exact full-range passthrough for any control at neutral default */
    if (bcsh_brightness == 0)     luma_bypass   |= 0x01u; /* bit 0 = brightness bypass */
    if (bcsh_contrast   == 0x80u) luma_bypass   |= 0x10u; /* bit 4 = contrast bypass */
    if (bcsh_saturation == 0x80u) chroma_bypass |= 0x01u; /* bit 0 = saturation bypass */
    if (bcsh_hue        == 0)     chroma_bypass |= 0x10u; /* bit 4 = hue bypass */

    REG_LUMA_PROC             = luma_bypass;
    REG_CHROMA_PROC           = chroma_bypass;
    XREG(REG_BCSH_BRIGHTNESS) = (uint8_t)bcsh_brightness;
    XREG(REG_BCSH_CONTRAST)   = bcsh_contrast;
    XREG(REG_BCSH_SATURATION) = bcsh_saturation;
    XREG(REG_BCSH_HUE)        = (uint8_t)bcsh_hue;
}

void video_set_bcsh(int8_t brightness, uint8_t contrast, uint8_t saturation, int8_t hue) {
    bcsh_brightness = brightness;
    bcsh_contrast   = contrast;
    bcsh_saturation = saturation;
    bcsh_hue        = hue;
    video_apply_bcsh();
    XREG(REG_VID_LATCH) = 0x01;
}

/*
 * Input CSC (0xF039). Bits 3:0 = 0x04 | mode select the RGB -> YCbCr matrix or a YCbCr
 * passthrough. Measured on silicon with a Raspberry Pi 5 source (exact RGB patches):
 *   bit 4 (0x10): RGB input is full range (0..255): scale to limited-range output
 *                 (RGB 0 -> Y 16, 255 -> Y 234/235, chroma 16..240). Clear = the input is
 *                 already limited (16..235) and only the matrix is applied, so full-range
 *                 RGB came out as Y 0..255 with chroma clipped at 255.
 *   bit 5 (0x20): BT.709 coefficients instead of BT.601 (kept clear: the output is BT.601,
 *                 the JFIF convention every MJPEG decoder assumes, and what VS_COLORFORMAT says).
 */
void video_set_input_colorspace(uint8_t cs, uint8_t rgb_full_range) {
    uint8_t mode;
    if (cs == HDMI_CS_YCBCR444) {
        mode = 0x01u;
    } else if (cs == HDMI_CS_YCBCR422) {
        mode = 0x02u;
    } else if (cs == HDMI_CS_YCBCR420) {
        mode = 0x03u;
    } else {
        mode = 0x00u; /* RGB -> YUY2 CSC active */
        if (rgb_full_range) mode = 0x10u;
    }

    if ((mode & 0x0Fu) == 0x00u) {
        REG_VID_IN_FMT &= (uint8_t)~0x02u;
    } else {
        REG_VID_IN_FMT |= 0x02u;
    }
    REG_VID_ROUTE9 = (uint8_t)((REG_VID_ROUTE9 & (uint8_t)~0x3Fu) | 0x04u | mode);
}

static __bit aspect_pillarbox = 1;
static __xdata uint32_t sc_lhs;
static __xdata uint32_t sc_rhs;

/*
 * Scaler delay compensation (video_configure_scaler). Measured with a Pi 5 drawing a 1-px
 * border and fiducial squares: the pre-scaler's filtered modes (0xF601 0x4B/0x53, 0xF609
 * 0x00/0x24) put the image one output pixel right and one line down, and the post-scaler's
 * vertical upscale one line down (row 0 black, last line half cut). No phase register was
 * found (0xF608, 0xF610..0xF617, 0xF65A/0xF65F, 0xF582/0xF58A; 0xF65A bits 5/6 only select
 * nearest-neighbour); the unfiltered modes (0xF601 0x43, 0xF609 0x03) are exact but alias.
 *   SC_H_PRE / SC_V_PRE: the pre-scaler writes one extra pixel / line to SDRAM and the image
 *     window starts one pixel / line early, so the delayed first sample is outside the frame.
 *   SC_V_POST: the window starts and ends one line early (a window taller than the
 *     post-scaler output corrupts its second line); only the last line is lost, as before.
 */
#define SC_H_PRE  0x01u
#define SC_V_PRE  0x02u
#define SC_V_POST 0x04u

/* Start and end column, then start and end line twice */
static void write_window(uint16_t reg, uint16_t x0, uint16_t x1, uint16_t y0, uint16_t y1) {
    write_u16le(reg, x0);
    write_u16le(reg + 2u, x1);
    write_u16le(reg + 4u, y0);
    write_u16le(reg + 6u, y1);
    write_u16le(reg + 8u, y0);
    write_u16le(reg + 10u, y1);
}

#pragma save
#pragma nogcse /* needs too much internal RAM with it, see Makefile */
static void video_write_active_windows(uint16_t out_w, uint16_t out_h,
                                       uint16_t disp_w, uint16_t disp_h, uint8_t comp) {
    uint16_t hde_start = (out_w > 1920u) ? 60u : 96u;  /* > 1080p: short lines, see vid_dbg_big_htot */
    uint16_t vde_start = 20u;
    uint16_t pad_x = ((out_w - disp_w) >> 1) & (uint16_t)~1u;
    uint16_t pad_y = (out_h - disp_h) >> 1;
    uint16_t x0 = hde_start + pad_x;
    uint16_t x1 = x0 + disp_w;
    uint16_t y0 = vde_start + pad_y;
    uint16_t y1 = y0 + disp_h;

    if (comp & SC_H_PRE) x0--;
    if (comp & (SC_V_PRE | SC_V_POST)) y0--;
    if (comp & SC_V_POST) y1--;

    /* Windows 0 (0xF62E) and 2 (0xF646): centered active image window. Window 1 (0xF63A): full UVC
     * output frame window (black outside Win 0/2) */
    write_window(REG_TG_WIN0, x0, x1, y0, y1);
    write_window(REG_TG_WIN0 + 24u, x0, x1, y0, y1);
    write_window(REG_TG_WIN0 + 12u, hde_start, hde_start + out_w, vde_start, vde_start + out_h);
}
#pragma restore

/* Working XDATA temporaries & cache for 1-division incremental frame-rate search */
static __xdata uint8_t  match_f006;
static __xdata uint16_t match_htot;
static __xdata uint16_t match_vtot;
static __xdata uint32_t match_target_px;
static __xdata uint32_t match_best_err;
static __xdata uint32_t match_tol;
static __xdata uint32_t match_prod;
static __data uint32_t match_tmp;
static __xdata uint32_t match_num;
static __xdata uint32_t match_den;
static __xdata uint16_t match_h_min;
static __xdata uint16_t match_v_max;
static __xdata uint16_t match_v;
static __xdata uint16_t match_h;
static __xdata uint32_t match_tin;
static __xdata uint32_t match_treq;
static __xdata uint32_t match_tout;      /* chosen output frame period, 24 MHz ticks */

static __bit match_frc_drop;  /* input faster than output */
static __xdata uint8_t  match_n;         /* output period = n input periods (0 = not locked) */
/* Outputs up to 1080p: genlock too (gl_on_output_small). HID-writable for A/B measurements, takes
 * effect at the next stream start */
__xdata uint8_t  gl_dbg_small = 1u;
static __xdata uint8_t  match_k;         /* vtot holds k read-out periods: a slow output read at full speed */
static __xdata uint8_t  match_gl;        /* 1 = the genlock may run with this timing (<= 1080p) */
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
static __xdata uint8_t big_slow;         /* 1 = the USB host can't take the 240 MHz read of this stream */

extern __xdata uint16_t rd_dbg_htot;
static __xdata uint16_t match_cache_w = 0;
static __xdata uint16_t match_cache_h = 0;
static __xdata uint8_t  match_cache_120 = 0xFF;
static __xdata uint8_t  match_cache_low = 0xFF;
static __xdata uint32_t match_cache_tin = 0;
static __xdata uint32_t match_cache_treq = 0;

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
__xdata uint16_t vid_dbg_bw_fast = 360u;     /* Mpx/s with the SDRAM at 210 MHz (> 1920-wide outputs) */
__xdata uint8_t  vid_dbg_in_state = VID_IN_NO_SIGNAL; /* last video_calc_geometry() result */
__xdata uint16_t vid_dbg_mem_w = 0u;         /* stored (SDRAM) width of that result */
__xdata uint16_t vid_dbg_load = 0u;          /* unfitted SDRAM load, Mpx/s (0 = unknown) */
static __xdata uint32_t g_lr;
static __xdata uint32_t g_tmp;
static __xdata uint16_t g_in_w, g_in_h, g_disp_w, g_disp_h, g_mem_w, g_mem_h;
static __bit g_fit_wide;
static __xdata uint8_t  applied_state = 0xFFu;   /* what video_configure_scaler() last programmed */
static __xdata uint16_t applied_mem_w = 0u;
/* Stored image over one FRC buffer (2^20 words = 2,097,152 px, e.g. 2560x1440): one buffer
 * 0x000000..0x1FFFFF that the output reads while the input writes it, kept tear-free by
 * the genlock (video_genlock_poll) */
__xdata uint8_t vid_dbg_frc_big = 0u;
static __xdata uint32_t frc_words;
static void video_frc_apply_buffers(void);
static void video_apply_frc_drop(void);
static __xdata uint8_t low_next = 0u;          /* 0x80 | setting that waits for the next output VSYNC */
static void video_low_apply(uint8_t enabled);
static void video_big_calc(void);
static __bit low_retime = 0u;  /* the latency setting changed the timing of a running <= 1080p stream */

#pragma save
#pragma nogcse /* needs too much internal RAM with it, see Makefile */
static uint8_t video_calc_geometry(uint16_t out_w, uint16_t out_h) {
    uint8_t st = VID_IN_LIVE;
    uint16_t in_htot, budget, pix_mhz;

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
    if (aspect_pillarbox) {
        sc_lhs = (uint32_t)g_in_w * (uint32_t)out_h;
        sc_rhs = (uint32_t)out_w * (uint32_t)g_in_h;
        if (sc_lhs < sc_rhs) {
            /* Pillarbox (e.g. 4:3 / 5:4 / 16:10 inside 16:9) */
            g_disp_w = (uint16_t)((sc_lhs + (uint32_t)(g_in_h >> 1)) / (uint32_t)g_in_h);
            g_disp_w &= (uint16_t)~1u;
            if (g_disp_w > out_w || (out_w - g_disp_w) <= 4u) g_disp_w = out_w;
            if (g_disp_w < 64u) g_disp_w = 64u;
        } else if (sc_lhs > sc_rhs) {
            /* Letterbox (e.g. 16:9 inside 4:3) */
            g_disp_h = (uint16_t)((sc_rhs + (uint32_t)(g_in_w >> 1)) / (uint32_t)g_in_w);
            g_disp_h &= (uint16_t)~1u;
            if (g_disp_h > out_h || (out_h - g_disp_h) <= 4u) g_disp_h = out_h;
            if (g_disp_h < 64u) g_disp_h = 64u;
        }
    }
    g_mem_w = (g_in_w < g_disp_w) ? g_in_w : g_disp_w;
    g_mem_h = (g_in_h < g_disp_h) ? g_in_h : g_disp_h;
    /* Wide-input (> 1920 px, 0xF038 bit 5): cap SDRAM line width to in_w / 2
     * (pre_h >= 2.0x) to stay within the MS2130 pre-scaler/SDRAM write rate
     * (e.g. 2560x1440@60 -> 1280x1080 in SDRAM -> 1920x1080 out; 4K30 -> 1920x1080).
     * Outputs wider than 1920 run the SDRAM at 210 MHz and store the full width
     * (2560x1440@60 -> 2560x1440, pixel-exact), limited only by the budget below. */
    if (g_in_w > 1920u && out_w <= 1920u && g_mem_w > (g_in_w >> 1)) g_mem_w = g_in_w >> 1;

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
    budget = (match_tin != 0uL && ((match_tout == match_tin && !match_frc_drop) || match_k > 1u))
           ? vid_dbg_bw_1to1 : vid_dbg_bw_budget;
    if (sd_level) budget = vid_dbg_bw_fast;
    if (sd_level == SDRAM_282) budget += 90u;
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
#pragma restore

#pragma save
#pragma nogcse /* needs too much internal RAM with it, see Makefile */
static void video_configure_scaler(uint16_t out_w, uint16_t out_h) {
    uint16_t in_w, in_h, disp_w, disp_h, mem_w, mem_h;
    uint16_t pre_h = 0x1000u, pre_v = 0x1000u;
    uint16_t post_h = 0x1000u, post_v = 0x1000u;
    uint8_t comp = 0u;

    applied_state = video_calc_geometry(out_w, out_h);
    applied_mem_w = g_mem_w;
    in_w = g_in_w;
    in_h = g_in_h;
    disp_w = g_disp_w;
    disp_h = g_disp_h;
    mem_w = g_mem_w;
    mem_h = g_mem_h;
    if (in_w > mem_w) pre_h = (uint16_t)(((uint32_t)in_w << 12) / mem_w);
    if (in_h > mem_h) pre_v = (uint16_t)(((uint32_t)in_h << 12) / mem_h);
    if (mem_w < disp_w) post_h = (uint16_t)(((uint32_t)mem_w << 12) / disp_w);
    if (mem_h < disp_h) post_v = (uint16_t)(((uint32_t)mem_h << 12) / disp_h);

    /* Delay compensation (see video_write_active_windows). The wide-input path (0xF038
     * bit 5) is exact horizontally (4K -> 1080p measured), so only V is compensated there. */
    if (pre_v != 0x1000u)       comp |= SC_V_PRE;
    else if (post_v != 0x1000u) comp |= SC_V_POST;
    if (pre_h != 0x1000u && in_w <= 1920u && !g_fit_wide) comp |= SC_H_PRE;

    /* Wide-input (> 1920 px, e.g. 1440p/4K), a fitted very fast input, or YCbCr 4:2:0:
     * half-clock flag (0xF038 bit 5) */
    if (in_w > 1920u || g_fit_wide || hdmirx_get_colorspace() == HDMI_CS_YCBCR420) {
        REG_VID_IN_FMT |= 0x20u;
    } else {
        REG_VID_IN_FMT &= (uint8_t)~0x20u;
    }

    /* Pre-scaler H/V filters by downscale ratio (supports 480p..4K30 -> 1080p/720p) */
    {
        uint8_t h_filt = 0x47u;
        uint8_t v_filt = 0x03u;
        if (in_w > mem_w) {
            if (in_w < (uint16_t)(mem_w << 1))      h_filt = 0x4Bu; /* 1x < r < 2x */
            else if (in_w < (uint16_t)(mem_w << 2)) h_filt = 0x53u; /* 2x <= r < 4x (4K) */
            else                                    h_filt = 0x63u; /* >= 4x */
        }
        if (in_h > mem_h) {
            if (in_h < (uint16_t)(mem_h << 2))      v_filt = 0x00u; /* 1x < r < 4x (4K) */
            else                                    v_filt = 0x24u; /* >= 4x */
        }
        XREG(REG_PRESCALE_H_FILT) = h_filt;
        write_u16le(REG_PRESCALE_H_RATIO, pre_h);
        write_u16le(REG_PRESCALE_IN_W, in_w);
        write_u16le(REG_PRESCALE_MEM_W, mem_w + ((comp & SC_H_PRE) ? 1u : 0u));
        XREG(0xF608) = 0x11;
        XREG(REG_PRESCALE_V_FILT) = v_filt;
    }
    write_u16le(REG_PRESCALE_V_RATIO, pre_v);
    write_u16le(REG_PRESCALE_IN_H, in_h);
    write_u16le(REG_PRESCALE_MEM_H, mem_h + ((comp & SC_V_PRE) ? 1u : 0u));
    XREG(0xF610) = 0x0F;
    XREG(0xF611) = 0x5B;
    XREG(0xF612) = 0x03;
    XREG(0xF613) = 0x10;
    XREG(0xF614) = 0x0C;
    XREG(0xF615) = 0x03;

    /* Post-scaler (SDRAM -> centered disp_w x disp_h active window) */
    XREG(0xF65A) = 0x00;
    write_u16le(REG_POSTSCALE_H_RATIO, post_h);
    write_u16le(REG_POSTSCALE_V_RATIO, post_v);
    XREG(0xF65F) = 0x06;
    write_u16le(REG_POSTSCALE_OUT_W, disp_w + ((comp & SC_H_PRE) ? 1u : 0u));
    write_u16le(REG_POSTSCALE_OUT_H, disp_h + ((comp & SC_V_PRE) ? 1u : 0u));

    usb_hid_drain();

    /* Active display windows (Win 0/2 = centered image, Win 1 = full UVC frame) */
    video_write_active_windows(out_w, out_h, disp_w, disp_h, comp);

    /* SDRAM FRC stride = stored width / 2 in 32-bit words (1921 x 1081 still fits a buffer) */
    if (comp & SC_H_PRE) mem_w += 2u;
    write_u16le(0xF597, mem_w >> 1);
    write_u16le(0xF599, mem_w >> 1);
    frc_words = (uint32_t)(mem_w >> 1) * (uint32_t)(mem_h + 1u);
    comp = (frc_words > 0x100000uL) ? 1u : 0u;
    if (comp != vid_dbg_frc_big) {
        vid_dbg_frc_big = comp;
        video_frc_apply_buffers();
        video_apply_frc_drop();
    }
}
#pragma restore

void video_update_scaler(void) {
    if (cur_out_w == 0u || cur_out_h == 0u) return;
    video_configure_scaler(cur_out_w, cur_out_h);
    XREG(REG_TG_LATCH_ADDR) = 0x01;
    XREG(REG_VID_LATCH) = 0x01;
    /* The input may have become (or stopped being) OUT OF RANGE for the committed mode */
    uvc_on_input_changed();
}

void video_set_pillarbox(uint8_t enabled) {
    aspect_pillarbox = enabled ? 1u : 0u;
    video_update_scaler();
}


/* 0xF006 of a faster read for this input, 0 = none. Low-latency setting, SuperSpeed, 1440 lines in,
 * and the output at most every second input frame (1:1 the read has to wait for the write anyway) */
static uint8_t video_big_fast_base(void) {
    uint16_t raw;
    if (!frc_low_latency || match_n < 2u || !usb_hid_is_superspeed()) return 0u;
    raw = hdmirx_get_pixclk_raw();
    if (!raw || !hdmirx_get_input_size(&match_h, &match_v) || match_h != 2560u || match_v != 1440u) return 0u;
    if (sd_level == SDRAM_282 && raw <= vid_dbg_big_turbo_raw) return (cur_is_mjpeg || big_slow) ? 2u : 1u;
    return (raw <= vid_dbg_big_fast_raw) ? 2u : 0u;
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
 *     rate (60 Hz -> 50 fps); the FRC drops input frames (0xF58E bit 1) in both cases;
 *   - 720p YUY2 at 120 fps from a ~60 Hz source: 2:1 (every frame twice);
 *   - no input measurement: free-running at the requested rate.
 * Pixel clock: like stock, standard-looking blanking and a slower clock for lower rates
 * (stock 1080p10 = 2133 x 1125 at 24 MHz), which also spreads a frame over its period
 * (lower USB burst rate). Never above 160 MHz (0xF006 = 2), at most 256 (0xF006 = 0xFF).
 * The (htot, vtot) search is a single-division incremental 2D scan (< 1 ms on the 8051),
 * cached. It takes the smallest vtot within ~30 ppm of the target (else the closest): the
 * data of one frame leaves during its active lines, so extra vertical blanking raises the
 * rate USB must sustain (720x480@60 needed 46.8 MB/s at vtot 542, 43.7 at 507; that
 * matters at High-Speed, where ~41.5 MB/s modes were already dropping frames).
 */
#pragma save
#pragma nogcse /* needs too much internal RAM with it, see Makefile */
static void video_compute_matched_timing(uint16_t width, uint16_t height, uint8_t is_120hz) {
    uint8_t div, low;

    usb_hid_drain();                         /* a few ms */
    /* What the fast read below depends on */
    low = frc_low_latency;
    if (usb_hid_is_superspeed()) low |= 0x02u;
    if (cur_is_mjpeg)            low |= 0x04u;
    if (gl_dbg_small)            low |= 0x08u;
    match_tin  = hdmirx_get_frame_ticks();
    match_treq = (cur_ival * 12uL) / 5uL;            /* 100 ns -> 24 MHz ticks */
    /* Not for 2560 wide with low latency: video_big_fast_base() also depends on the input's pixel clock
     * and size and on the USB speed (a 225 MHz input after a 200 MHz one with the same frame period
     * was read at 160 MHz, 97 % wrong pixels; found by columna1). No search there, so it is short */
    if (!(width == 2560u && frc_low_latency)
        && width == match_cache_w && height == match_cache_h && is_120hz == match_cache_120
        && low == match_cache_low
        && match_tin == match_cache_tin && match_treq == match_cache_treq) {
        return;
    }
    match_cache_w    = width;
    match_cache_h    = height;
    match_cache_120  = is_120hz;
    match_cache_low  = low;
    match_cache_tin  = match_tin;
    match_cache_treq = match_treq;

    match_frc_drop = 0u;
    match_n = 0u;
    match_k = 1u;
    match_gl = 0u;
    if (match_tin == 0uL) {
        match_tmp = match_treq;
    } else if (is_120hz) {
        match_tmp = match_tin;
        if (match_tin >= 350000uL) match_tmp >>= 1;
        else match_n = 1u;
    } else if (match_tin + match_tin / 10uL >= match_treq) {
        match_tmp = match_tin;
        match_n = 1u;
    } else {
        match_num = (match_treq + (match_tin >> 1)) / match_tin;   /* nearest n >= 1 */
        match_tmp = match_num * match_tin;
        match_n = (uint8_t)match_num;
        match_num = (match_tmp > match_treq) ? match_tmp - match_treq : match_treq - match_tmp;
        if (match_num > match_treq / 20uL) {
            match_tmp = match_treq;
            match_n = 0u;
        }
        match_frc_drop = 1u;
    }
    match_tout = match_tmp;

    if (width > 1920u) {
        /* Over 1080p: 120 MHz read (160 MHz corrupted the 2560-wide store of a 1440p60 input;
         * slower inputs: video_big_fast_base) and short lines, so a frame is read out in
         * ~31.6 ms: one 4M-px buffer is written while it is read, and the genlock keeps the
         * read just behind the write.
         * vtot sets the rate (up to 4095: 15 fps at 2636). */
        match_f006 = vid_dbg_big_div;
        match_htot = vid_dbg_big_htot;
        if (match_htot < width + 76u) match_htot = width + 76u;
        if (match_tin != 0uL) {
            /* Always n whole input periods (unlocked, 47 % of the frames tore: 30 fps from
             * 50 Hz), the nearest to the request but at least the read-out time: 30 fps
             * from 50 or 75 Hz runs at 25 */
            match_num = (uint32_t)(height + 24u) * match_htot;
            match_num = match_num * ((uint32_t)match_f006 + 1uL) / 20uL;     /* read-out time */
            if (!match_n) {
                match_tmp = match_tin;                  /* nearest whole number of periods */
                while (match_tmp + (match_tin >> 1) < match_treq) match_tmp += match_tin;
            }
            while (match_tmp < match_num) match_tmp += match_tin;
            match_n = (uint8_t)(match_tmp / match_tin);
            match_tout = match_tmp;
            match_frc_drop = (match_n > 1u) ? 1u : 0u;
            /* If the longer frame still fits vtot (not 12.5 fps) */
            div = (width == 2560u) ? video_big_fast_base() : 0u;
            if (div == 1u) {
                if (match_tmp / rd_dbg_htot * 10uL < 4095uL) {
                    match_htot = rd_dbg_htot;
                    match_f006 = 1u;
                } else {
                    div = 2u;
                }
            }
            if (div == 2u && match_f006 > 2u
                && match_tmp / match_htot * 20uL / 3uL < 4095uL) match_f006 = 2u;
        }
        match_num = match_tmp * 20uL / ((uint32_t)match_f006 + 1uL);    /* pixels per frame */
        match_tmp = (match_num + (match_htot >> 1)) / match_htot;
        if (match_tmp < (uint32_t)height + 24uL) match_tmp = (uint32_t)height + 24uL;
        if (match_tmp > 4095uL) match_tmp = 4095uL;
        match_vtot = (uint16_t)match_tmp;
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
     * didn't help in any phase, and it took 190 ms instead of 32 */
    if ((low & 0x0Bu) == 0x0Bu && match_n > 1u) {
        for (div = 1u; div < match_n; div++) {
            if (match_n % div) continue;
            match_num = div * match_tin;
            if (match_num < 380000uL                             /* 63 Hz */
                && (match_num < 190000uL || width > 1280u || height > 720u || (low & 0x04u))) continue;
            match_k = match_n / div;
            if ((height + 100u) * match_k <= 4095u) break;
            match_k = 1u;
        }
        match_tmp /= match_k;
    }

    /* Divider: the slowest clock that still fits ~standard blanking, then fit htot <= cap */
    match_num = match_tmp * 20uL;                    /* pixels per frame x divider */
    match_den = (uint32_t)(width + 112u + (width >> 2)) * (uint32_t)(height + 45u);
    match_den = match_num / match_den;
    if (match_den < 3uL) match_den = 3uL;
    if (match_den > 256uL) match_den = 256uL;
    div = (uint8_t)(match_den - 1uL);                /* 0xF006 value */
    match_den = (uint32_t)(((width << 1) + 112u > 4094u) ? 4094u : (width << 1) + 112u)
              * (uint32_t)(height + 100u);
    while (div < 0xFFu && match_num / ((uint32_t)div + 1uL) > match_den) div++;
    match_f006 = div;
    match_den = (uint32_t)div + 1uL;
    match_target_px = (match_num + (match_den >> 1)) / match_den;

    match_h_min    = (uint16_t)(width + 112u);  /* hde_start(96) + width + 16 front porch */
    match_v        = (uint16_t)(height + 24u);  /* vde_start(20) + height + 4 front porch */
    if (match_n && (low & 0x0Au) == 0x0Au) match_v += GL_ROOM;   /* not at High-Speed: see above */
    /* A read over two input periods has to end before the next frame is written: that takes one period and
     * its picture, so the blanking has to be longer than half the input's. 120 Hz -> 1080p30 tore at line
     * 1068 in 9 of 10 frames with 33 lines */
    if (match_k > 1u && match_k != match_n) match_v = height + 10u + (height >> 4);
    match_v_max    = (uint16_t)(height + 100u);
    match_htot     = match_h_min;
    match_vtot     = match_v;
    match_best_err = 0xFFFFFFFFuL;
    match_tol      = match_target_px >> 15;     /* ~30 ppm */
    usb_hid_drain();

    /* Initial even h rounded UP at v_min (single 32-bit div + single 32-bit mul) */
    match_den = (uint32_t)match_v << 1;
    match_num = match_target_px + match_den - 1uL;
    match_tmp = (match_num / match_den) << 1;
    if (match_tmp > 4094uL) match_tmp = 4094uL;
    if (match_tmp < (uint32_t)match_h_min) match_tmp = (uint32_t)match_h_min;
    match_h    = (uint16_t)match_tmp;
    match_num  = (uint32_t)match_h;
    match_den  = (uint32_t)match_v;
    match_prod = match_num * match_den;

    /* Incremental scan: as v increases, h only steps down by 2 (add/sub only!) */
    while (match_v <= match_v_max) {
        match_den = (uint32_t)match_v << 1;
        match_num = match_target_px + (uint32_t)match_v;
        while (match_h > match_h_min && match_prod > match_num) {
            match_h -= 2u;
            match_prod -= match_den;
        }
        if (match_prod >= match_target_px) {
            match_tmp = match_prod - match_target_px;
        } else {
            match_tmp = match_target_px - match_prod;
        }
        if (match_tmp < match_best_err) {
            match_best_err = match_tmp;
            match_htot = match_h;
            match_vtot = match_v;
            if (match_tmp <= match_tol) break;
        }
        match_v++;
        match_prod += (uint32_t)match_h;
        if (!(match_v & 15u)) usb_hid_drain();
    }
    if (match_k > 1u) match_vtot *= match_k;
    /* One buffer and a slow read of every n-th frame: the next one overtakes the read in any phase */
    if (gl_dbg_small && match_n && match_vtot >= height + 24u + GL_ROOM
        && (match_n == 1u || match_k > 1u || !frc_low_latency)) match_gl = 1u;
}
#pragma restore

static void video_bridge_restart(void);
static void video_mjpeg_configure(uint16_t width, uint16_t height);

/*
 * 0xF58E bit 1: FRC drops input frames. Needed when the input runs faster than the output
 * (120 Hz -> 1080p60): without it the double-buffer writer laps the reader and, depending on
 * the phase at stream start, every output frame was torn between two input frames. It must
 * stay clear otherwise: with it set, 60 Hz -> 720p120 repeated one frame forever.
 * (Measured with a Pi 5 page-flipping a frame counter; bit 5 of stock's 0x22 had no effect.)
 * One buffer (> 1080p) doesn't need it, the genlock keeps the read behind the write. There the
 * frame the FRC drops is the one the output is about to read, so it shows the one before it:
 * 36 ms from the source's page flip to the UVC frame instead of 19 without dropping (1440p60 ->
 * 30). Dropping does hide the ~2.5 ms output stalls that happen every few seconds on some hosts
 * (without: 2..4 frames torn near the bottom each time; 0 of 3000 frames against 31), so the
 * latency setting decides: low = no dropping. The same goes for a fast read up to 1080p (match_k).
 */
static void video_apply_frc_drop(void) {
    if (match_frc_drop && !(frc_low_latency && (vid_dbg_frc_big || match_k > 1u))) XREG(0xF58E) |= 0x02u;
    else XREG(0xF58E) &= (uint8_t)~0x02u;
    /* Watchdog ticks (~10 Hz, but loop-count based: allow 2x) per output frame */
    wd_frame_ticks = (uint8_t)(match_tout / 1200000uL + 1uL);
}

extern __xdata uint8_t gl_dbg_state;
static __xdata uint8_t gl_cnt;           /* output frames; the genlock redoes its slow math at 0, 64, ... */

void video_update_framerate(void) {
    uint8_t f006_changed;
    if (!video_streaming) return;
    video_compute_matched_timing(cur_out_w, cur_out_h, cur_is_120hz);
    usb_hid_poll();                          /* the DWC3 event buffer lasts ~5 ms at 2560x1440 */
    if (!video_streaming) return;
    if (match_f006 != cur_f006 || match_htot != cur_htot || match_vtot != cur_vtot) {
        f006_changed = (match_f006 != cur_f006) ? 1u : 0u;
        cur_f006 = match_f006;
        cur_htot = match_htot;
        cur_vtot = match_vtot;
        video_apply_frc_drop();
        gl_cnt = 0u;
        if (f006_changed) {
            video_apply_pixel_clock(cur_f006);
        }
        write_u16le(REG_TG_HTOT, cur_htot);
        if (!gl_dbg_state) {                 /* else the genlock writes it after the next VSYNC */
            write_u16le(REG_TG_VTOT, cur_vtot);
            XREG(REG_TG_LATCH_ADDR) = 0x01;
        }
        if (f006_changed && cur_is_mjpeg) {
            /* VPLL relock paused JPEG clock; cleanly re-sync encoder */
            video_bridge_restart();
        }
    }
    /* The SDRAM load depends on both line rates: refit if the result changed (last:
     * video_update_scaler() may switch the stream to OUT OF RANGE) */
    if (video_calc_geometry(cur_out_w, cur_out_h) != applied_state || g_mem_w != applied_mem_w) {
        video_update_scaler();
    }
}

/*
 * Genlock for the one-buffer (> 1080p) modes. The input writes the buffer at the input rate
 * (2560 px in 16.2 ms at 1440p60) while the output reads it 1:1 at 120 MHz (31.6 ms). A
 * frame is whole only if the read of line 0 starts after the write of line 0 and less than
 * ~1.2 ms later (then the next input frame never overtakes the read). The output timing is
 * locked to n input periods (video_compute_matched_timing), and this keeps the phase:
 *   - input event: an AVI InfoFrame arrives (0xEF80 bit 18), once per input frame at VSYNC
 *     (checked with an Xbox Series S: 600 in 600 frames). Without one for 100 ms (DVI):
 *     0xE160..0xE161 (input period in 24 MHz ticks, rewritten at every input VSYNC) changes
 *     value. That marks a VSYNC too, but only when the period moves by a tick (every 1..3
 *     frames with a Pi 5, 8..17 times a second with the Xbox);
 *   - output event: 0xF620 bit 0 (timing latch) clears at the output VSYNC; it is re-armed
 *     at every event. (0xF1AC, the MS2131 patches' output event, is USB-side: it moves
 *     once per USB frame, not at the output VSYNC. Timed over HID it
 *     looked 24..54 ms apart, but HID polling itself delays frames here, see below.)
 *   - time: DSTS.SOFFN, 125 us USB microframes, kept as 1/64 uframe (1.95 us) units.
 * Per output VSYNC, d = time since the last input event modulo the input period P is
 * compared with gl_dbg_target / 256 * P. vtot is written with the re-arm right after VSYNC
 * (a vtot below the current line count would run the counter to 65535: ~1.5 s frozen frame):
 *   - error within gl_dbg_big lines: changed by error / (2 lines), at most gl_dbg_max;
 *   - larger (lock-in, a source hiccup): one frame changed by the whole error, shorter if
 *     the blanking allows (vtot >= height + 24), up to three such frames in a row for an
 *     output that is a bit late, else longer up to the next input frame;
 *     then gl_dbg_settle frames without corrections while it takes effect. With only the
 *     proportional step the tear swept the picture for ~20 frames after every start.
 * Measured with the Pi 5 (1440p59.95 -> 1440p29.97, tools/check_counter.py): targets
 * 252..20 are tear-free once locked, 248 tears at the top, 24 at the bottom. An input that
 * writes the frame slower than the output reads it (1440p30 1:1) adds twice the difference to the
 * target (gl_dbg_slow), so the read still ends behind the write. Input events
 * older than 32 periods are not used (nominal vtot until the next one).
 */
__xdata uint8_t  gl_dbg_on = 1u;          /* 0 = off: the output free-runs at nominal vtot */
__xdata uint8_t  gl_dbg_target = 8u;      /* output VSYNC phase target, 1/256 input period */
__xdata uint8_t  gl_dbg_max = 16u;        /* largest proportional vtot correction (lines) */
__xdata uint8_t  gl_dbg_big = 8u;         /* larger errors (lines) are corrected in one frame */
__xdata uint8_t  gl_dbg_settle = 2u;      /* frames without corrections after that */
__xdata uint8_t  gl_dbg_jumps = 0u;       /* one-frame corrections (wrap-around) */
__xdata uint8_t  gl_dbg_outliers = 0u;    /* big errors ignored as single readings (wrap-around) */
__xdata uint16_t gl_dbg_slow = 0u;        /* extra target: 2 x (input write - output read time), 1/64 uframe */
__xdata uint8_t  gl_dbg_state = 0u;       /* 0 off, 1 waiting for an input event, 2 locked */
__xdata int16_t  gl_dbg_err = 0;          /* last phase error, 1/64 uframe (+ = output late) */
__xdata int8_t   gl_dbg_corr = 0;         /* last vtot correction (lines, + = shorter frame) */
__xdata uint8_t  gl_dbg_in_ev = 0u;       /* input events (wrap-around) */
__xdata uint8_t  gl_dbg_out_ev = 0u;      /* output events (wrap-around) */
__xdata uint8_t  gl_dbg_log_i = 0u;       /* next slot of gl_dbg_log */
__xdata int8_t   gl_dbg_log[32];          /* phase errors, 1/8 uframe (15.6 us) units, clamped */
__xdata uint8_t  gl_dbg_late = 2u;        /* events after a longer pass gap (uframes) don't correct */
__xdata uint8_t  gl_dbg_late_in = 0u;     /* input events seen late (wrap-around) */
__xdata uint8_t  gl_dbg_late_out = 0u;    /* output events seen late (wrap-around) */
__xdata uint8_t  gl_dbg_gap_max = 0u;     /* longest pass gap while the genlock ran (uframes, write 0) */
/* The genlock armed 0xF620 since the watchdog did: a set bit at the next watchdog check is
 * then that arm waiting for VSYNC, not a stall (it reset the bridge: short frame, phase jump) */
static __bit gl_latched = 0u;
static __data uint32_t gl_now;           /* time, 1/64 uframe */
static __xdata uint32_t gl_prev;          /* time of the previous pass */
static __xdata uint32_t gl_t_in;          /* time of the last input event */
static __xdata uint32_t gl_p;             /* input period, 1/64 uframe */
static __data int32_t  gl_e;
static __xdata uint16_t gl_uf;            /* last DSTS.SOFFN */
static __xdata uint16_t gl_line;          /* output line time, 1/64 uframe */
static __xdata uint16_t gl_raw;           /* input pixel clock, hdmirx_get_pixclk_raw() */
static __xdata uint8_t  gl_e0, gl_e1, gl_settle, gl_big;
static __xdata uint16_t gl_goal;          /* output VSYNC after the input VSYNC (> 1080p), 1/64 uframe */
static __bit gl_due;  /* gl_big_setup() has to run */
static __bit gl_big_ok;
static __xdata uint32_t gl_t_avi;         /* time of the last AVI InfoFrame */
#define GL_AVI_TIMEOUT  (800uL << 6)      /* 100 ms, 1/64 uframe */
static __bit gl_first;  /* no big correction yet since the start */
static __bit gl_new_in;  /* an input event since the last big error was noted */

static void gl_time(void) {
    uint16_t uf = (uint16_t)(dwc3_reg_read(DWC3_DSTS) >> 3) & 0x3FFFu;
    gl_now += (uint32_t)((uf - gl_uf) & 0x3FFFu) << 6;
    gl_uf = uf;
}

/* 1 = an AVI InfoFrame arrived since the last call (0xEF80 bit 18, cleared through 0xEF88) */
static uint8_t gl_avi_event(void) {
    (void)XREG(0xEF80);                      /* byte 0 latches the word */
    if (!(XREG(0xEF82) & 0x04u)) return 0u;
    XREG(0xEF88) = 0u;
    XREG(0xEF89) = 0u;
    XREG(0xEF8A) = 0x04u;
    XREG(0xEF8B) = 0u;                       /* the last byte writes the word */
    return 1u;
}

static void gl_arm(uint16_t vtot) {
    write_u16le(REG_TG_VTOT, vtot);
    XREG(REG_TG_LATCH_ADDR) = 0x01;
    gl_latched = 1u;
}

/*
 * First copy of a 30 fps game. A console sends a 30 fps game at 60 Hz, every picture twice
 * (A A B B), and the 60 -> 30 fps mode takes every second input frame. The genlock above
 * works modulo one input period, so which copy it took was random per stream start; with the
 * second one every frame is 16.7 ms older than it has to be.
 *
 * Nothing on the input side depends on the picture (all registers 0xD000..0xFFFF compared
 * between still pictures), but the output passes through the USB SRAM, and the last ~6 lines of each
 * frame stay there until the next one overwrites them, ~0.6 ms after the output VSYNC. What
 * they show depends on when they are read: normally they belong to input frame N, but read as late as
 * the end of the output period the input has already overwritten them with N + 1 (PROBE). So:
 *   - probe: the last part of one output frame is read at half the pixel clock, so that it ends
 *     PAR_LATE after its period. Works at any read clock. The next frame starts late by that much
 *     and the genlock catches up in its blanking;
 *   - compare line PAR_LINE: PROBE (frame N + 1) with the next frame (N + 2), which are
 *     consecutive input frames. Equal although the picture moves (previous frame against next
 *     frame, N - 2 and N + 2) = N + 1 and N + 2 are a pair, so we take second copies;
 *   - after par_dbg_need of those in a row (film, A A A B B, gives at most three), slide the read one input period earlier, all
 *     the blanking per frame (~14 frames). The frame being overtaken is the same picture, so
 *     this shows no tear and loses no frame (one longer frame would drop a game frame).
 * On the first copy N + 1 is the same picture as N, so probing can't be seen. With 60 fps
 * content the bottom ~70 lines of a probe frame are one input frame newer.
 * Only YUY2 (a JPEG's last bytes can't be compared like this), only n = 2, and only with the
 * low-latency setting: tear-free lets the FRC drop the frames a probe has to see.
 */
#define PAR_N      64u                        /* samples: luma every 40 px of one line */
#define PAR_LINE   1437u
/* Where that line is: payloads carry 30720 - 12 bytes and every frame starts in half 0, so
 * payload 239 in half 1 has lines 1433..1439 (seen there in 5 of 5 stream starts) */
#define PAR_OFFS   ((uint16_t)(12uL + PAR_LINE * 5120uL - 239uL * 30708uL))
#define PAR_NONE   0u                         /* phase unknown or not sampled */
#define PAR_BASE   1u
#define PAR_PROBE  2u
__xdata uint8_t  par_dbg_on = 1u;             /* 0 = keep whichever copy the lock-in found (HID_CFG_FIRST_COPY) */
__xdata uint8_t  par_dbg_need = 5u;           /* second-copy results in a row before a slide */
__xdata uint8_t  par_dbg_hneed = 4u;          /* the same after a first hint (below). With 3, film slid in 6
                                               * of 40 stream starts, with 4 in 2 */
/*
 * When to probe. A probe frame is late, and unless we are on the first copy its bottom lines are
 * newer than the rest, so it only pays if the copy can have changed:
 *   - soon (par_dbg_fast frames after the last one): after a start, a slide, a second-copy result or
 *     a genlock jump, and if an output frame repeats the one before although the picture was moving.
 *     On the first copies that means a picture was held for 3 refreshes instead of 2, and from then
 *     on we take second copies. It costs nothing to see: every frame's last line is sampled anyway.
 *     Film repeats all the time, so after a hint that led to nothing the next has to wait, up to 8 s;
 *   - else after par_dbg_ival frames, doubled with every result that is no second copy, up to par_cap. A
 *     picture held for one refresh gives no hint. If that is how a second copy was found, par_cap
 *     is halved, and doubled again after PAR_CAP_OK results;
 *   - never while the picture stands still: that can't give a result.
 * Not a multiple of 5 frames apart: film repeats every 5 output frames, so every probe would see the
 * same place of the A A A B B cycle.
 */
__xdata uint8_t  par_dbg_fast = 4u;           /* at least 4 (probe, return, settle) */
__xdata uint8_t  par_dbg_max = 128u;          /* most frames between probes: 16, 32, 64 or 128 */
#define PAR_IVAL_MIN    16u
#define PAR_CAP_OK      16u
#define PAR_HOLD_MIN    16u                   /* frames until the next hint counts, doubled up to ... */
#define PAR_HOLD_MAX    240u
__xdata uint16_t par_dbg_min = 96u;           /* least SAD that counts as motion */
__xdata uint16_t par_dbg_adj = 0u;            /* last SAD, N + 1 against N + 2 */
__xdata uint16_t par_dbg_mot = 0u;            /* last SAD, N - 2 against N + 2 */
__xdata uint8_t  par_dbg_wrong = 0u;          /* second-copy results in a row */
__xdata uint8_t  par_dbg_probes = 0u;         /* probes started (wrap-around) */
__xdata uint8_t  par_dbg_second = 0u;         /* results: second copy (wrap-around) */
__xdata uint8_t  par_dbg_other = 0u;          /* results: first copy or 60 fps content */
__xdata uint8_t  par_dbg_still = 0u;          /* results: no motion in the line */
__xdata uint8_t  par_dbg_slides = 0u;         /* slides to the first copy (wrap-around) */
__xdata uint8_t  par_dbg_missed = 0u;         /* frames whose end was seen too late to read the line */
__xdata uint8_t  par_dbg_ok = 0u;             /* 1 = the input timing allows probing */
static __xdata uint8_t  par_buf[3][PAR_N];
static __xdata uint8_t  par_cls[3];           /* PAR_* of the frame in each slot */
static __xdata uint8_t  par_i;                /* slot of the frame being output */
static __xdata uint8_t  par_cmp = PAR_N;      /* next sample to compare; PAR_N = idle */
#define PAR_LATE     307u                     /* 0.6 ms, 1/64 uframe */
static __xdata uint16_t par_sw;               /* line at which a probe slows down */
static __xdata uint32_t par_t;                /* that time after the output VSYNC, 1/64 uframe */
static __xdata uint8_t  par_due;              /* the last line of this frame: 1 = to be read, 2 = when 0xF1AC changes */
static __xdata uint8_t  par_frm;              /* 0xF1AC before that */
static __xdata uint8_t  par_gap;              /* output frames since the last probe started */
__xdata uint8_t  par_dbg_hints = 0u;          /* repeated frames that led to a probe (wrap-around) */
__xdata uint8_t  par_dbg_ival = 0u;           /* frames between probes now */
static __bit par_soon;  /* 1 = probe as soon as possible */
static __xdata uint8_t  par_cap;              /* see above */
static __xdata uint8_t  par_cap_ok;           /* results at par_cap */
static __bit par_found;  /* the second copy was found without a hint */
static __xdata uint8_t  par_rep;              /* 1 = a frame was repeated */
static __xdata uint8_t  par_hold;             /* frames until a hint counts again */
static __xdata uint8_t  par_hold_len;         /* the last par_hold */
static __xdata uint8_t  par_need;             /* par_dbg_need or par_dbg_hneed */
static __xdata uint8_t  rd_state = 0u;        /* 1 = N running, 2 = N + 1 will be kept out, 3 = fast;
                                               * probe frame: 4 = not slowed down yet, 5 = slow */
static __xdata uint32_t gl_t_out;             /* time of the last output VSYNC */
static __bit par_trip;  /* the comparison is a probe result, not just two frames */
static __xdata uint16_t par_last;             /* last SAD of two output frames in a row (motion) */
static __xdata uint16_t par_slide;            /* lines left to slide */
static __xdata uint16_t par_room;             /* most lines a frame can lose */
static __xdata uint16_t par_src, par_dst;
static __xdata uint8_t * __xdata par_p0;
static __xdata uint8_t * __xdata par_p1;
static __xdata uint8_t * __xdata par_p2;

static void par_reset(void) {
    par_cls[0] = PAR_NONE; par_cls[1] = PAR_NONE; par_cls[2] = PAR_NONE;
    par_i = 0u;
    par_cmp = PAR_N;
    par_due = 0u;
    par_gap = 0u;
    par_soon = 1u;
    par_dbg_ival = PAR_IVAL_MIN >> 1;
    par_cap = par_dbg_max;
    par_cap_ok = 0u;
    par_found = 0u;
    par_need = par_dbg_need;
    par_rep = 0u;
    par_hold = 0u;
    par_hold_len = PAR_HOLD_MIN;
    par_last = 0u;
    par_slide = 0u;
    par_dbg_wrong = 0u;
    par_dbg_ok = 0u;
}

/* PAR_N bytes from USB SRAM, every 80th from par_src, to XDATA par_dst (~0.2 ms; C would take
 * several times that, and the line is only there for ~0.6 ms) */
static void par_sample(void) __naked {
    __asm
        mov     dptr,#_par_src
        movx    a,@dptr
        mov     r6,a
        inc     dptr
        movx    a,@dptr
        mov     r7,a
        mov     dptr,#_par_dst
        movx    a,@dptr
        mov     r4,a
        inc     dptr
        movx    a,@dptr
        mov     dph,a
        mov     dpl,r4
        mov     r3,#64
        mov     c,_EA
        clr     a
        rlc     a
        mov     r2,a
        clr     _EA
00001$:
        mov     _DWC3_MEM_ADDR_L,r6
        mov     _DWC3_MEM_ADDR_H,r7
        mov     a,_DWC3_MEM_D0
        movx    @dptr,a
        inc     dptr
        mov     a,r6
        add     a,#80
        mov     r6,a
        clr     a
        addc    a,r7
        mov     r7,a
        djnz    r3,00001$
        mov     a,r2
        jz      00002$
        setb    _EA
00002$:
        ret
    __endasm;
}

/* A comparison is complete */
static void par_eval(void) {
    if (!par_trip) {
        /* Two output frames in a row: the same picture again, after motion? */
        if (par_last >= par_dbg_min && par_dbg_mot <= (par_last >> 4)) par_rep = 1u;
        par_last = par_dbg_mot;
        return;
    }
    par_last = par_dbg_mot >> 1;                 /* over two output frames */
    if (par_dbg_mot < par_dbg_min) {
        par_dbg_still++;
        if (!par_dbg_wrong) par_soon = 0u;
    } else if (par_dbg_adj <= (par_dbg_mot >> 4)) {
        /* 60 fps motion gives at least about a quarter: one frame step against four */
        par_dbg_second++;
        if (!par_soon) par_found = 1u;
        par_soon = 1u;
        if (++par_dbg_wrong >= par_need) {
            par_dbg_wrong = 0u;
            par_need = par_dbg_need;
            par_dbg_slides++;
            par_slide = (cur_vtot + 1u) >> 1;        /* one input period (n = 2) */
            if (par_found && par_cap > PAR_IVAL_MIN) par_cap >>= 1;
            par_found = 0u;
            par_cap_ok = 0u;
            par_dbg_ival = PAR_IVAL_MIN >> 1;
        }
    } else {
        par_dbg_other++;
        par_dbg_wrong = 0u;
        par_need = par_dbg_need;
        par_soon = 0u;
        par_found = 0u;
        if (par_dbg_ival < par_cap) {
            par_dbg_ival <<= 1;
        } else {
            par_dbg_ival = par_cap;
            if (par_cap < par_dbg_max && ++par_cap_ok >= PAR_CAP_OK) {
                par_cap_ok = 0u;
                par_cap <<= 1;
            }
        }
    }
}

/* Every pass: compare a few samples */
static void par_poll(void) {
    uint8_t i, v, a;
    if (par_cmp >= PAR_N) return;
    for (i = 0u; i < 4u; i++) {
        v = *par_p0++;
        a = *par_p1++;
        par_dbg_adj += (a > v) ? (uint8_t)(a - v) : (uint8_t)(v - a);
        a = *par_p2++;
        par_dbg_mot += (a > v) ? (uint8_t)(a - v) : (uint8_t)(v - a);
    }
    par_cmp += 4u;
    if (par_cmp >= PAR_N) par_eval();
}

/* Read the line of the frame in the current slot. It stays there from the end of the read until ~0.4 ms
 * (at 240 MHz) after the next output VSYNC: 20 blank lines, the other half, then up to this line */
static void par_grab(void) {
    uint8_t a, b;
    par_due = 0u;
    par_src = DWC3_DMA_VID_BUF1 + PAR_OFFS;
    par_dst = (uint16_t)&par_buf[par_i][0];
    par_sample();
    a = (par_i == 0u) ? 2u : par_i - 1u;         /* the frame before */
    b = (a == 0u) ? 2u : a - 1u;                 /* and the one before that */
    par_trip = (par_cls[a] == PAR_PROBE && par_cls[b] == PAR_BASE) ? 1u : 0u;
    if (par_cls[par_i] == PAR_BASE && (par_trip || par_cls[a] == PAR_BASE)) {
        par_p0 = par_buf[par_i];
        par_p1 = par_buf[a];
        par_p2 = par_buf[par_trip ? b : a];
        par_dbg_adj = 0u;
        par_dbg_mot = 0u;
        par_cmp = 0u;
    }
}

/* Every pass until then. 0xF1AC steps at the end of a USB frame, maybe after the VSYNC of a
 * probe: look at it again in the middle of the frame, no read takes less */
static void par_wait(void) {
    uint8_t f = XREG(0xF1AC);
    if (par_due == 1u) {
        if (gl_now - gl_t_out < (8uL << 9)) return;          /* 8 ms */
        par_frm = f;
        par_due = 2u;
    } else if (f != par_frm) {
        par_grab();
    }
}

/* Output event: take the next slot. The line of a probe, which ends 8 lines before VSYNC, may still
 * have to be read; the clock is still the slow one then, so there is time */
static void par_next_frame(uint8_t late) {
    if (par_due) {
        if (!late && par_cls[par_i] == PAR_PROBE) {
            par_grab();
        } else {
            par_cls[par_i] = PAR_NONE;
            par_due = 0u;
            par_dbg_missed++;
        }
    }
    par_i = (par_i >= 2u) ? 0u : par_i + 1u;
    par_cls[par_i] = PAR_NONE;

    if (par_hold) {
        par_hold--;
    } else if (par_rep) {
        par_rep = 0u;
        par_soon = 1u;
        par_dbg_hints++;
        if (par_hold_len == PAR_HOLD_MIN) par_need = par_dbg_hneed;
        par_hold = par_hold_len;
        par_hold_len = (par_hold_len >= PAR_HOLD_MAX >> 1) ? PAR_HOLD_MAX : par_hold_len << 1;
    } else {
        par_hold_len = PAR_HOLD_MIN;
    }
}

/* Lines to take off the next frame for a slide. start: a new probe may begin. Also runs for late
 * output events: the steps don't depend on the measured phase */
static int16_t par_step(uint8_t start) {
    uint16_t n;
    if (par_slide) {
        n = (par_slide > par_room) ? par_room : par_slide;
        par_slide -= n;
        if (!par_slide) {
            gl_settle = gl_dbg_settle;
            par_gap = 0u;
            par_last = 0u;
        }
        return (int16_t)n;
    }
    /* Up to 254, not 255: it stays there while the picture is still or black, and a multiple of 5
     * (below) would keep every later probe from starting */
    if (par_gap < 254u) par_gap++;
    if (!start || par_last < (par_dbg_min >> 1)) return 0;   /* no motion */
    if (par_gap < (par_soon ? par_dbg_fast : par_dbg_ival) || par_gap % 5u == 0u) return 0;
    par_gap = 0u;
    par_dbg_probes++;
    par_cls[par_i] = PAR_PROBE;
    rd_state = 4u;                           /* N + 1 has to be written: no freeze */
    return 0;
}

/*
 * Two-speed read (2560x1440 from a 1440p50/60 input, low-latency setting). A UVC frame is complete
 * right after its last line, so the read-out time is latency: 31.6 ms at 120 MHz. A faster
 * read corrupts the store while a 1440p60 input writes: the limit is the pixel rate within a line
 * (~380 Mpx/s: 241.5 in + 120 out works, + 160 doesn't, at any htot), and once the writer has lost
 * data the rest of the frame is misplaced. Without a writer 240 MHz is pixel-exact. Input frame
 * N + 1 is never shown (n >= 2), so once N is complete (the next input VSYNC, about half the read):
 *   - 0xF582 bit 3 keeps N + 1 out of the buffer (it also can't overtake a stalled read). The
 *     bit takes effect at the start of an input frame, so it is set while N still runs (set
 *     after that start, N + 1 was written next to the fast read and N + 2 was garbled);
 *   - the rest is read at 240 MHz with longer lines (YUY2, 362 MB/s on USB) or at 160 MHz (MJPEG:
 *     the encoder needs twice the pixel clock, and the VPLL runs at 320 MHz);
 *   - N + 2 is let in again, and after the last line (the end of the USB frame) the clock goes back.
 *     vtot gets the lines the faster clock counted on top, so the frame period stays the same.
 * A host that can't take the data that fast stalls the output (383 MB/s was the most here). No
 * data is lost, but every VSYNC comes late: after a run of those the stream goes on one step slower.
 * Probe and slide frames (par_*) need N + 1 in the buffer: they are read at the base clock.
 *
 * With the SDRAM at 282 MHz (video_sdram_calibrate_fast) a 240 MHz read next to the write is
 * pixel-exact, so the base clock is 240 MHz already: 19.9 ms, about what USB can take. Then only the
 * freeze is left of the above: N + 1 can't overtake a stalled read.
 */
__xdata uint8_t  rd_dbg_mode = 3u;            /* bit 0 = freeze N + 1, bit 1 = fast read (needs bit 0) */
__xdata uint8_t  rd_dbg_div = 1u;             /* 0xF006 of the fast read: 1 = 240 MHz, 2 = 160 MHz */
__xdata uint16_t rd_dbg_htot = 3400u;         /* htot at 240 MHz (pixel-exact down to 2636) */
__xdata uint8_t  rd_dbg_long = 26u;           /* lines the long line of rd_long_line takes on top of its
                                               * own, about 65536 / 2636 (measured: no phase error) */
__xdata uint8_t  rd_dbg_wait = 25u;           /* its wait, ~2.2 us units */
__xdata uint8_t  rd_dbg_now = 0u;             /* divider this stream uses; >= the base clock's = none */
__xdata uint8_t  rd_dbg_ok = 0u;              /* 1 = the mode and input timing allow it */
__xdata uint8_t  rd_dbg_frames = 0u;          /* frames read in two speeds (wrap-around) */
__xdata uint8_t  rd_dbg_late = 0u;            /* ... still fast at their end (wrap-around) */
__xdata uint8_t  rd_dbg_forced = 0u;          /* ... not finished when the clock had to go back */
__xdata uint8_t  rd_dbg_slow = 0u;            /* late VSYNCs after fast reads: +2 each, -1 if in time */
#define RD_SLOW_MAX  24u                      /* then one step slower */
#define RD_FREEZE_AT (4uL << 9)               /* 4 ms after the output VSYNC: well inside N */
#define RD_THAW_AT   (2uL << 9)               /* 2 ms after the switch: N + 1 has started */
#define RD_BACK_AT   (2uL << 9)               /* 2 ms before N + 2: the clock has to go back by then */
static __xdata uint32_t rd_t3;                /* that time */
static __bit rd_long;  /* scratch: going back with a long line */
static __xdata uint8_t  rd_frm;               /* 0xF1AC at the switch: changes when the USB frame ends */
#define RD_LATCH     512L                     /* 1 ms: least time from the freeze to N + 1 */
#define RD_SPARE     700u                     /* lines (see rd_vt_fast) */
static __xdata uint8_t  rd_near;              /* N has just started at this VSYNC, as in lock */
static __bit rd_fast;  /* this frame was read fast */
static __xdata uint32_t rd_t0;                /* output VSYNC, then (state 2) end of the read */
static __xdata uint32_t rd_t1;                /* states 1, 2: when N is complete, 3: switched at */
static __xdata uint32_t rd_t2;                /* state 3: when to switch back */
static __xdata uint32_t rd_t;                 /* scratch: XDATA, internal RAM is full */
static __xdata uint32_t rd_l;                 /* base line length, 1/480 us */
static __xdata uint32_t rd_f;                 /* fast line length, 1/480 us, then / rd_l, x 256 */
static __xdata uint16_t rd_k;                 /* extra lines per 1/64 uframe at the fast clock, x 65536 */
static __xdata uint16_t rd_vt;                /* vtot of this frame at the base clock */

/* Output VSYNC, gl_e = time since the last input VSYNC. (A function: internal RAM) */
static void rd_mark(void) {
    rd_near = ((uint32_t)gl_e < (gl_p >> 2)) ? 1u : 0u;
    rd_t0 = gl_now;
    rd_t1 = gl_now;
    rd_t1 += gl_p;
    rd_t1 -= (uint32_t)gl_e;                 /* the next input VSYNC: N is complete */
}

static void rd_base_clock(void) {
    XREG(0xF006) = cur_f006;
    write_u16le(REG_TG_HTOT, cur_htot);
}

/* Back to the shorter htot. The pixel counter only stops where it equals htot: written while it is
 * past the new one (22 % of the time, and it can't be read), that line is 65536 pixels long and the
 * VSYNC 0.5 ms late. So make it one every time, here in the blanking: with a large htot the
 * counter runs on, and once it is past the new one that is safe to write. (Not with htot 0:
 * every line then ends at once.) */
static void rd_long_line(void) {
    write_u16le(REG_TG_HTOT, 0xFFFFu);
    delay_loops(rd_dbg_wait);                /* > 1 line (22 us), < 0.4 ms */
    write_u16le(REG_TG_HTOT, cur_htot);
}

static void rd_restore(void) {
    if (rd_state == 3u) rd_base_clock();     /* before the writer may run again */
    if (rd_state == 5u) XREG(0xF006) = cur_f006;
    if (rd_state >= 2u) REG_FRC_MODE &= (uint8_t)~0x08u;
    rd_state = 0u;
}

#pragma save
#pragma nogcse /* needs too much internal RAM with it, see Makefile */
/* (A function: internal RAM) */
static void rd_inv(void) {
    rd_t = 61440000uL;
    rd_t /= rd_l;
}

/* The slow math for the fast part, done well before the switch: what it takes there is read at the
 * base clock. 1/480 us = 2/1875 x 1/64 uframe */
static void rd_setup(void) {
    rd_t3 = rd_t1;
    rd_t3 += gl_p;
    rd_t3 -= RD_BACK_AT;
    /* End of the read: 20 blank lines and the picture */
    rd_l = cur_f006 + 1u;
    rd_l *= cur_htot;
    rd_t = cur_out_h + 20u;
    rd_t *= rd_l;
    rd_t /= 1875uL;
    rd_t <<= 1;
    rd_t0 += rd_t;
    rd_f = rd_dbg_now + 1u;
    rd_f *= (rd_dbg_now == 1u) ? rd_dbg_htot : cur_htot;
    rd_k = 0u;
    rd_inv();
    rd_k -= (uint16_t)rd_t;
    rd_t2 = rd_l;                            /* (rd_t2: not in use yet) */
    rd_l = rd_f;
    rd_inv();
    rd_k += (uint16_t)rd_t;
    rd_l = rd_t2;
    rd_f <<= 8;
    rd_f /= rd_l;
}

/* vtot for the fast part: the lines it gains, and RD_SPARE more. If a long main loop pass delays the
 * switch back, the output VSYNC then waits (~10 ms) instead of starting the next frame at the
 * fast clock, next to the write of N + 2 */
static void rd_vt_fast(uint16_t gain) {
    gain += rd_vt + RD_SPARE;
    gl_arm((gain > 4095u) ? 4095u : gain);
}

/* Every pass while rd_state is set */
static void rd_poll(void) {
    rd_t = gl_now;
    if (rd_state >= 4u) {
        if (rd_state == 5u) return;
        rd_t -= gl_t_out;
        rd_t -= par_t;
        if (rd_t & 0x80000000uL) return;
        rd_state = 0u;
        if (rd_t > 128uL) {                  /* > 0.25 ms late (a long main loop pass): no probe */
            par_cls[par_i] = PAR_NONE;
            par_due = 0u;
            return;
        }
        XREG(0xF006) = (uint8_t)(cur_f006 << 1) | 1u;        /* half the clock */
        gl_arm(cur_out_h + 28u);
        rd_state = 5u;
        return;
    }
    if (rd_state == 1u) {
        rd_t -= rd_t0;
        if (rd_t < RD_FREEZE_AT) return;
        /* After a long main loop pass it can be too late for N + 1, and then the fast read would run
         * next to its write. Read this frame at the base clock instead (1 ms: the bit takes effect
         * at an input VSYNC, and rd_t1 is only known to ~0.25 ms) */
        if ((int32_t)(rd_t1 - gl_now) <= RD_LATCH) {
            rd_restore();
            par_cls[par_i] = PAR_NONE;       /* may end with N + 1 */
            return;
        }
        REG_FRC_MODE |= 0x08u;
        rd_state = 2u;
        rd_setup();
        return;
    }
    if (rd_state == 2u) rd_t -= rd_t1;
    else                rd_t -= rd_t2;
    if (rd_t & 0x80000000uL) {               /* not yet */
        /* N + 1 is being skipped: let the next one in again. Takes effect at its start */
        if (rd_state == 3u && gl_now - rd_t1 > RD_THAW_AT) REG_FRC_MODE &= (uint8_t)~0x08u;
        return;
    }
    if (rd_state == 2u) {
        rd_t = rd_t0;                        /* time left at the base clock */
        rd_t -= gl_now;
        if (rd_t & 0x80000000uL) {           /* already read */
            rd_restore();
            return;
        }
        rd_state = 3u;
        rd_dbg_frames++;
        if ((rd_dbg_mode & 0x02u) && rd_dbg_now < cur_f006) {
            rd_fast = 1u;
            rd_vt_fast(rd_k >> 3);           /* more than it can gain in 8192/65536 x rd_k */
            if (rd_dbg_now == 1u) write_u16le(REG_TG_HTOT, rd_dbg_htot);
            XREG(0xF006) = rd_dbg_now;
            rd_t *= rd_f;
            rd_t >>= 8;
        }
        rd_t2 = gl_now;                      /* the read should end then, + 0.25 ms */
        rd_t2 += rd_t;
        rd_t2 += 128uL;
        rd_t1 = gl_now;
        rd_frm = XREG(0xF1AC);
        return;
    }
    if (rd_fast) {
        /* A host stall delays the end by a few ms, and a long line (rd_long_line) inside the picture
         * added data to the frame (2 in 1000 marked bad): wait for the end of the USB frame */
        rd_long = (rd_dbg_now == 1u) ? 1u : 0u;
        if (rd_long && XREG(0xF1AC) == rd_frm) {
            if ((gl_now - rd_t3) & 0x80000000uL) return;
            rd_dbg_forced++;                 /* N + 2 is about to start */
            rd_long = 0u;
        }
        gl_time();
        XREG(0xF006) = cur_f006;
        if (rd_long) rd_long_line();
        else write_u16le(REG_TG_HTOT, cur_htot);
        rd_t = gl_now;
        rd_t -= rd_t1;
        rd_t *= rd_k;
        rd_t >>= 16;
        rd_t += rd_vt;
        if (rd_long) rd_t -= rd_dbg_long;
        /* A very long main loop pass: a vtot below the current line would freeze the output for 180 ms */
        rd_t3 += 512uL;
        if (!((gl_now - rd_t3) & 0x80000000uL)) rd_t += 150u;
        gl_arm((uint16_t)rd_t);
    }
    REG_FRC_MODE &= (uint8_t)~0x08u;
    rd_state = 0u;
}

/* After each measured output VSYNC, late by l lines: see the host that can't keep up above */
static void rd_check(int16_t l) {
    if (cur_f006 == 1u) l >>= 1;             /* shorter lines */
    else if (!rd_fast) return;
    if (l <= 12) {                           /* 0.26 ms; one time step is 6 lines */
        if (rd_dbg_slow) rd_dbg_slow--;
        return;
    }
    rd_dbg_slow += 2u;
    if (rd_dbg_slow < RD_SLOW_MAX) return;
    rd_dbg_slow = 0u;
    if (cur_f006 == 1u) {
        big_slow = 1u;
        rd_dbg_now = 2u;                     /* nor a faster second part */
        video_big_calc();
        low_next = 0x80u | frc_low_latency;  /* new timing at the next VSYNC */
        return;
    }
    rd_dbg_now++;
}
#pragma restore

#pragma save
#pragma nogcse /* needs too much internal RAM with it, see Makefile */
/* A late output event (nominal vtot): the measured phase is useless for the genlock, but good
 * enough to place the switch, which only needs the input VSYNC. Not if this is a probe or
 * slide frame, or so late that it could be one */
static void rd_start_late(void) {
    if (!rd_dbg_ok || par_slide || gl_dbg_state != 2u) return;
    gl_e = (int32_t)gl_now;
    gl_e -= (int32_t)gl_t_in;
    if ((uint32_t)gl_e > (gl_p << 5)) return;
    while ((uint32_t)gl_e >= gl_p) gl_e -= (int32_t)gl_p;
    rd_mark();
    rd_vt = cur_vtot;
    rd_fast = 0u;
    rd_state = rd_near;
}
#pragma restore

/* P: 24 MHz ticks / 3000 = uframes, x 64. Line: htot x (div + 1) / 480 MHz, same units */
static uint32_t gl_out_lines(uint16_t n) {
    return (uint32_t)n * cur_htot * (uint16_t)((cur_f006 + 1u) << 1) / 1875uL;
}

static void gl_period(void) {
    gl_p = (match_tin << 3) / 375uL;
    gl_line = (uint16_t)gl_out_lines(1u);
    if (gl_line == 0u) gl_line = 1u;
}

#pragma save
#pragma nogcse /* needs too much internal RAM with it, see Makefile */
/* One input line x n, 1/64 uframe: pixel clock = gl_raw x 375/64 kHz; 32768/375 ~ 437/5. (/ 4 and x 4:
 * 2160 lines of 5500 pixels (4K24) x 437 is more than 32 bits) */
static uint32_t gl_in_lines(uint16_t n) {
    return ((((uint32_t)n * hdmirx_get_input_htot()) >> 2) * 437uL / gl_raw << 2) / 5uL;
}

/* What gl_on_output() needs of the input and output timing. ~10 slow divisions (~2 ms), so not at the output
 * VSYNC but late in a frame, every 64 frames and after a change (gl_due): the DWC3 event buffer overflows after
 * ~5 ms without usb_hid_poll() in a fast read */
static void gl_big_setup(void) {
    uint16_t iw, ih;
    usb_hid_drain();
    gl_period();
    /* An input slower to write the frame than the output reads it (1440p30: 32.6 vs 31.6 ms)
     * needs the read to start later, else it overtakes the write. Twice the difference: with
     * 1x (0.81 ms at 1440p30 CVT-RB) the tear edge was only ~0.5 ms below the target, while
     * targets up to half a period later were all clean (300 frames each). */
    gl_dbg_slow = 0u;
    par_dbg_ok = 0u;
    rd_dbg_ok = 0u;
    par_room = cur_vtot - cur_out_h - 24u;
    gl_goal = (uint16_t)((gl_p * gl_dbg_target) >> 8);
    gl_raw = hdmirx_get_pixclk_raw();
    if (!gl_raw || !hdmirx_get_input_size(&iw, &ih)) return;
    gl_e = (int32_t)gl_in_lines(ih);
    gl_e -= (int32_t)gl_out_lines(cur_out_h);
    if (gl_e > 0 && gl_e < (int32_t)(gl_p >> 2)) gl_dbg_slow = (uint16_t)(gl_e << 1);
    /* Output phase (from the target) from which the last line shows input frame N + 1:
     * P + (write time - read time). Positive = N is complete before the read ends */
    gl_e += (int32_t)gl_p - (int32_t)gl_goal;
    gl_goal += gl_dbg_slow;
    if (frc_low_latency && match_n >= 2u && usb_hid_is_superspeed()
        && ih == cur_out_h && cur_out_w == 2560u && gl_e > (int32_t)(gl_p >> 6)) {
        rd_dbg_ok = rd_dbg_mode;
        /* Lines x at the base clock and the others at half of it give the output period
         * + PAR_LATE. ~60 Hz inputs only (gl_p: 17.6 ms) */
        par_sw = (cur_out_h + 28u) * 2u - cur_vtot - PAR_LATE / gl_line;
        if (par_dbg_on && match_n == 2u && !cur_is_mjpeg && gl_p < 9000uL
            && par_sw < cur_out_h) par_dbg_ok = 1u;
        par_t = gl_out_lines(par_sw);
    }
}

static void gl_on_output(void) {
    int16_t corr = 0;
    uint8_t big = gl_dbg_big;
    if (cur_f006 == 1u) big <<= 1;           /* shorter lines */
    if (gl_dbg_state == 2u) {
        gl_e = (int32_t)(gl_now - gl_t_in);
        if (gl_p == 0uL || (uint32_t)gl_e > (gl_p << 5)) {
            gl_dbg_state = 1u;               /* input event too old: wait for a new one */
        } else {
            while ((uint32_t)gl_e >= gl_p) gl_e -= (int32_t)gl_p;
            rd_mark();
            gl_e -= (int32_t)gl_goal;
            if (gl_e > (int32_t)(gl_p >> 1)) gl_e -= (int32_t)gl_p;
            else if (gl_e < -(int32_t)(gl_p >> 1)) gl_e += (int32_t)gl_p;
            gl_dbg_err = (int16_t)gl_e;
            /* Not a slide. One that starts late after a stall or a probe counts too: N + 1 can't
             * overtake it then, so it ends with N */
            if (rd_dbg_ok && !par_slide) {
                rd_state = rd_near;
                if (par_dbg_ok && rd_near) {
                    par_cls[par_i] = PAR_BASE;
                    par_due = 1u;
                }
            }
            corr = (int16_t)(gl_e / (int32_t)gl_line);              /* error in lines */
            rd_check(corr);
            if (par_slide) {
                corr = 0;                    /* open loop: the steps are exact */
            } else if (gl_settle) {
                gl_settle--;
                corr = 0;
            } else if (corr > (int16_t)big || corr < -(int16_t)big) {
                if (!gl_big_ok && !(gl_big && gl_new_in)) {
                    /* Only act on a second big error in a row (but on the first reading after
                     * a start): one late reading (a long main loop pass) made a whole-error
                     * jump and 2 torn frames in 1800. The second one has to come from another
                     * input event: without AVI InfoFrames one event can serve several outputs. */
                    if (!gl_big) gl_new_in = 0u;
                    gl_big = 1u;
                    gl_dbg_outliers++;
                    corr = 0;
                } else {
                    int16_t room = (int16_t)(cur_vtot - cur_out_h - 24u);  /* most lines a frame can lose */
                    gl_big = 0u;
                    gl_big_ok = 0u;
                    gl_settle = gl_dbg_settle;
                    gl_dbg_jumps++;
                    if (corr > room) {
                        if (!gl_first && corr <= room * (rd_dbg_ok ? 6 : 3)) {
                            /* A bit late: long main loop passes (HID traffic, the 10 Hz polls) can
                             * delay the output VSYNC itself by 1..3 ms. Catch up over up to three
                             * short frames; waiting for the next input frame made one ~15 ms longer.
                             * A host stall during the fast read (rd_*) can make it ~6 ms late: up
                             * to six frames, or it would end on the second copy of a 30 fps game. */
                            corr = room;
                            gl_settle = 0u;
                            gl_big_ok = 1u;
                        } else {
                            /* later than that, or just started: wait for the next input frame */
                            corr = (int16_t)(((int32_t)gl_e - (int32_t)gl_p) / (int32_t)gl_line);
                            par_soon = 1u;                  /* may be the other copy now */
                        }
                    }
                    gl_first = 0u;
                }
            } else {
                gl_big = 0u;
                gl_big_ok = 0u;
                corr >>= 1;
                if (corr > (int16_t)gl_dbg_max) corr = (int16_t)gl_dbg_max;
                if (corr < -(int16_t)gl_dbg_max) corr = -(int16_t)gl_dbg_max;
            }
            gl_e >>= 3;
            gl_dbg_log[gl_dbg_log_i] = (gl_e > 127) ? 127 : (gl_e < -127) ? -127 : (int8_t)gl_e;
            gl_dbg_log_i = (gl_dbg_log_i + 1u) & 31u;
        }
    }
    if (par_slide)
        corr = par_step(0u);
    else if (par_dbg_ok && gl_dbg_state == 2u)
        corr += par_step((!gl_settle && !gl_big && par_cls[par_i] == PAR_BASE) ? 1u : 0u);
    gl_dbg_corr = (int8_t)corr;
    rd_vt = (uint16_t)((int16_t)cur_vtot - corr);
    rd_fast = 0u;
    gl_arm(rd_vt);
}
#pragma restore

/*
 * Genlock up to 1080p. The output runs at exactly the input rate there (or a fraction of it), but in
 * the phase it happened to start in, and a frame waits in the SDRAM for up to one input period:
 * 1080p60 took 16.5..32.9 ms (low) or 32.7..48.9 ms (tearfree) from the source's scanout to the
 * complete UVC frame, different at every stream start, and with one buffer the tear could stand anywhere.
 * Locked just behind the input it is always the shortest of these. One target serves both settings:
 *   - low: the read of a line follows its write;
 *   - tearfree: the last input frame has just been completed, and the FRC switched to it.
 * Output VSYNC after the input VSYNC (gl_dbg_tgt) = input blanking (all of it: how much is before VSYNC
 * isn't known, so a few lines are lost) - output blanking in front of the picture + a margin, and if
 * the picture is read faster than it is written (letterbox, reduced blanking), later by the difference.
 * Every phase from there to one input period later is free of tears, so unlike above nothing needs
 * a jump: only the first correction after a start lengthens one frame by up to a period, later ones are
 * a few lines per frame.
 */
__xdata uint8_t  gl_dbg_margin = 50u;     /* 1/64 uframe (0.1 ms), + 4 input lines */
__xdata int16_t  gl_dbg_tgt = 0;          /* target, 1/64 uframe */
static __xdata uint16_t gl_iw, gl_ih;
static __xdata uint32_t gl_t;

#pragma save
#pragma nogcse /* needs too much internal RAM with it, see Makefile */
static void gl_small_setup(void) {
    usb_hid_drain();                         /* ~2 ms */
    gl_period();
    gl_dbg_tgt = (int16_t)(gl_p >> 4);                      /* no input timing: 1 ms at 60 Hz */
    gl_raw = hdmirx_get_pixclk_raw();
    if (!gl_raw || !hdmirx_get_input_size(&gl_iw, &gl_ih)) return;
    gl_iw = hdmirx_get_input_vtot();
    if (gl_iw <= gl_ih || gl_iw - gl_ih > 255u) return;
    /* (Small steps: internal RAM) */
    gl_t = gl_in_lines(gl_iw - gl_ih + 4u);
    gl_e = (int32_t)gl_t;
    gl_e += gl_dbg_margin;
    gl_iw = ((cur_out_h - g_disp_h) >> 1) + 20u;            /* output lines before the picture */
    gl_t = gl_iw;
    gl_t *= gl_line;
    gl_e -= (int32_t)gl_t;
    /* The picture at the output. Not gl_line: it is rounded down (1 in ~30) */
    match_tmp = gl_out_lines(g_disp_h);
    gl_t = gl_in_lines(gl_ih);
    if (gl_t > match_tmp) {
        gl_t -= match_tmp;
        gl_e += (int32_t)gl_t;
    }
    gl_dbg_tgt = (int16_t)gl_e;
}

static void gl_on_output_small(void) {
    static __xdata int16_t err, corr, p;     /* 16 bits: periods up to 64 ms */
    if (!(gl_cnt & 63u)) gl_small_setup();
    gl_cnt++;
    corr = 0;
    if (gl_dbg_state == 2u) {
        gl_e = (int32_t)(gl_now - gl_t_in);
        if ((uint32_t)gl_e > (gl_p << 5)) {
            gl_dbg_state = 1u;               /* input event too old: wait for a new one */
            gl_first = 1u;
            gl_cnt = 0u;
        } else {
            while ((uint32_t)gl_e >= gl_p) gl_e -= (int32_t)gl_p;
            p = (int16_t)gl_p;
            err = (int16_t)gl_e - gl_dbg_tgt;
            if (err > (p >> 1)) err -= p;
            else if (err < -(p >> 1)) err += p;
            gl_dbg_err = err;
            if (gl_settle) {
                gl_settle--;
            } else {
                corr = err / (int16_t)gl_line;                      /* error in lines */
                p = (int16_t)(cur_vtot - cur_out_h - 24u);          /* most lines a frame can lose */
                if (gl_first) {
                    gl_first = 0u;
                    gl_settle = gl_dbg_settle;
                    gl_dbg_jumps++;
                    if (corr > p) corr = (err - (int16_t)gl_p) / (int16_t)gl_line;
                } else {
                    corr >>= 1;
                    if (corr > p) corr = p;
                    if (corr < -(int16_t)gl_dbg_max) corr = -(int16_t)gl_dbg_max;
                }
            }
        }
    }
    gl_dbg_corr = (int8_t)corr;
    corr = (int16_t)cur_vtot - corr;
    gl_arm((corr > 4095) ? 4095u : (uint16_t)corr);
}
#pragma restore

/* Main loop, every pass */
void video_genlock_poll(void) {
    uint8_t a, b, in, late;
    uint16_t gap;
    if (!video_streaming || !gl_dbg_on || !match_n || !(vid_dbg_frc_big || match_gl)) {
        rd_restore();
        if (low_next) video_low_apply(low_next & 1u);
        if (gl_dbg_state) {
            gl_dbg_state = 0u;
            if (video_streaming) gl_arm(cur_vtot);   /* back to the nominal frame length */
        }
        return;
    }
    if (!gl_dbg_state) {
        gl_dbg_state = 1u;
        gl_settle = 0u;
        gl_big = 0u;
        gl_big_ok = 1u;
        gl_first = 1u;
        gl_cnt = 0u;
        par_reset();
        par_dbg_ok = 0u;                     /* may be left from a 2560x1440 stream */
        rd_dbg_ok = 0u;
        if (vid_dbg_frc_big) gl_big_setup();
        rd_restore();
        rd_fast = 0u;
        rd_dbg_slow = 0u;
        rd_dbg_now = (cur_is_mjpeg || big_slow) ? 2u : rd_dbg_div;
        (void)gl_avi_event();                /* forget the ones from before the stream */
        gl_t_avi = gl_now - GL_AVI_TIMEOUT - 1uL;
        gl_e0 = XREG(0xE160); gl_e1 = XREG(0xE161);
        gl_uf = (uint16_t)(dwc3_reg_read(DWC3_DSTS) >> 3) & 0x3FFFu;
        gl_arm(cur_vtot);
        return;
    }
    /* Both events are seen only when this pass runs, so each one happened somewhere between
     * the previous pass and now. A long gap (an EP0/HID request, a 10 Hz HDMI poll) makes its
     * time unknown: a host polling HID registers at 1440p30 gave readings late by ms, which
     * the genlock took as phase errors and "corrected" with one-frame jumps (45 frames of
     * 50 ms in 300). Such events only re-arm; they don't move the phase. */
    gl_prev = gl_now;
    gl_time();
    gap = (uint16_t)((gl_now - gl_prev) >> 6);              /* uframes */
    if (gap > gl_dbg_gap_max) gl_dbg_gap_max = (gap > 255u) ? 255u : (uint8_t)gap;
    late = (gap > gl_dbg_late);
    /* 0xE160 only counts when no InfoFrame came for GL_AVI_TIMEOUT */
    in = gl_avi_event();
    if (in) gl_t_avi = gl_now;
    a = XREG(0xE160);
    b = XREG(0xE161);
    if (a != gl_e0 || b != gl_e1) {
        gl_e0 = a; gl_e1 = b;
        if (gl_now - gl_t_avi > GL_AVI_TIMEOUT) in = 1u;
    }
    if (in) {
        gl_dbg_in_ev++;
        if (late) {
            gl_dbg_late_in++;                /* keep the older event: the phase is mod P */
        } else {
            gl_t_in = gl_now;
            gl_new_in = 1u;
            gl_dbg_state = 2u;
        }
    }
    if (rd_state) rd_poll();
    if (gl_due && gl_now - gl_t_out > (25uL << 9)) {         /* 25 ms: a fast read is over */
        gl_due = 0u;
        gl_big_setup();
    }
    if (par_due) par_wait();
    if (par_dbg_ok) par_poll();
    if (!(XREG(REG_TG_LATCH_ADDR) & 0x01u)) {
        gl_dbg_out_ev++;
        if (!vid_dbg_frc_big) {
            if (late) {
                gl_dbg_late_out++;
                gl_dbg_corr = 0;
                gl_arm(cur_vtot);
            } else {
                gl_on_output_small();
            }
            return;
        }
        if (rd_state == 3u) rd_dbg_late++;
        if (rd_state != 5u) rd_restore();
        if (low_next) {
            /* First, and enough for one pass: serve USB before the next one */
            rd_restore();
            par_cls[par_i] = PAR_NONE;
            par_due = 0u;
            gl_t_out = gl_now;
            video_low_apply(low_next & 1u);
            gl_dbg_corr = 0;
            gl_arm(cur_vtot);
            return;
        }
        gl_t_out = gl_now;
        if (!(gl_cnt & 63u)) gl_due = 1u;
        gl_cnt++;
        par_next_frame(late);
        if (rd_state == 5u) {
            rd_restore();
            gl_big_ok = 1u;                  /* PAR_LATE is no outlier: catch up at once */
        }
        if (late) {
            gl_dbg_late_out++;
            gl_dbg_corr = 0;
            rd_start_late();
            /* nominal frame, no correction from this one */
            gl_arm((uint16_t)((int16_t)cur_vtot - (par_slide ? par_step(0u) : 0)));
        } else {
            gl_on_output();
        }
    }
}

/*
 * Configure Output Timing Generator (0xF600..0xF6EF) and Pre/Post Scalers.
 */
static void video_timing_configure(uint16_t width, uint16_t height, uint8_t is_120hz) {
    cur_out_w = width;
    cur_out_h = height;
    cur_is_120hz = is_120hz;

    video_compute_matched_timing(width, height, is_120hz);
    cur_f006 = match_f006;
    cur_htot = match_htot;
    cur_vtot = match_vtot;
    video_apply_frc_drop();
    video_apply_pixel_clock(cur_f006);

    /* Pre/post scaler, active windows (pillarbox/letterbox), & FRC stride */
    video_configure_scaler(width, height);

    /* Timing generator totals & sync widths (0xF621..0xF629) */
    XREG(0xF621) = 0x0C;
    write_u16le(REG_TG_HTOT, cur_htot);
    write_u16le(REG_TG_VTOT, cur_vtot);
    write_u16le(REG_TG_HSYNC_W, 44u);
    write_u16le(REG_TG_VSYNC_W, 5u);

    /* Output formatter fill colour outside the image window (pillar/letterbox bars):
     * 0xF668 = Y, 0xF669/0xF66A = Cb/Cr. Y 16 = limited-range black (stock leaves 0) */
    XREG(0xF668) = 0x10;
    XREG(0xF669) = 0x80;
    XREG(0xF66A) = 0x80;
    XREG(0xF66B) = 0x02;

    /* Sharpening bypass & hardware BCSH (auto-bypassed when neutral for full-range passthrough) */
    REG_SHARPEN_CTRL = 0x00;
    XREG(0xF6B4)     = 0x7A;
    XREG(0xF6B5)     = 0x00; /* Clear bit 1 to disable range lift */
    video_apply_bcsh();

    /* Enable built-in hardware color-bar pattern only when HDMI is not locked */
    XREG(REG_PAT_SEL) = 0x01; /* pattern 1 (0 = black, 9 = gray ramp) */
    if (!hdmirx_is_locked()) {
        XREG(REG_PAT_EN) = 0x01;
    } else {
        XREG(REG_PAT_EN) = 0x00;
    }

    /* Latch timing & video processing registers */
    XREG(REG_TG_LATCH_ADDR) = 0x01;
    XREG(REG_VID_LATCH) = 0x01;
}

static void video_bridge_reset(void) {
    /* Flush & assert soft reset on video-to-USB bridge */
    XREG(0xF04D) &= (uint8_t)~0x60;
    XREG(0xF007) &= (uint8_t)~0x03;
    XREG(0xF04C) &= (uint8_t)~0x01;
    XREG(0xF050) |= 0x01;
    XREG(0xF00B) &= (uint8_t)~0x80;
    XREG(0xF00C) &= (uint8_t)~0x01;
}

/*
 * ITU-T T.81 Annex K.1/K.2 zig-zag quantization tables scaled to IJG Quality 75
 * (64 B luma + 64 B chroma = 128 bytes written to 0xF826/0xF827).
 */
static const __code uint8_t jpeg_qtab_q75[128] = {
    /* Luma (K.1 * 0.50, zig-zag order) */
    0x08, 0x06, 0x06, 0x07, 0x06, 0x05, 0x08, 0x07, 0x07, 0x07, 0x09, 0x09, 0x08, 0x0A, 0x0C, 0x14,
    0x0D, 0x0C, 0x0B, 0x0B, 0x0C, 0x19, 0x12, 0x13, 0x0F, 0x14, 0x1D, 0x1A, 0x1F, 0x1E, 0x1D, 0x1A,
    0x1C, 0x1C, 0x20, 0x24, 0x2E, 0x27, 0x20, 0x22, 0x2C, 0x23, 0x1C, 0x1C, 0x28, 0x37, 0x29, 0x2C,
    0x30, 0x31, 0x34, 0x34, 0x34, 0x1F, 0x27, 0x39, 0x3D, 0x38, 0x32, 0x3C, 0x2E, 0x33, 0x34, 0x32,
    /* Chroma (K.2 * 0.50, zig-zag order; hardware inserts DQT table ID 0x01 automatically) */
    0x09, 0x09, 0x09, 0x0C, 0x0B, 0x0C, 0x18, 0x0D, 0x0D, 0x18, 0x32, 0x21, 0x1C, 0x21, 0x32, 0x32,
    0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
    0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
    0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32
};

/* 0xF80E..0xF81F: YUV 4:2:2 component sampling factors (Y = 2x1, Cb = 1x1, Cr = 1x1) */
static const __code uint8_t jpeg_sampling[18] = {
    0x00, 0x01, 0x00, 0x00, 0x21, 0x10, 0x00, 0x00, 0x11, 0x07, 0x00, 0x00, 0x11, 0x07, 0x00, 0x00, 0x00, 0x01
};

static void video_mjpeg_load_qtables(void) {
    XREG(REG_JPEG_QTAB_ADDR) = 0x00u;
    for (uint8_t i = 0; i < 128u; i++) {
        XREG(REG_JPEG_QTAB_DATA) = jpeg_qtab_q75[i];
    }
}

/*
 * Program MS2130 hardware baseline YUV422 MJPEG encoder (0xF800..0xF827).
 * Width must be a multiple of 16 and height a multiple of 8 (16x8 YUV422 MCUs).
 * Not to be interrupted.
 */
static void video_mjpeg_configure(uint16_t width, uint16_t height) {
    uint8_t i, ea_save = EA;

    EA = 0;
    /* Soft-reset and release hardware JPEG encoder */
    XREG(REG_JPEG_RST) = 0x02u;
    delay_loops(1);
    XREG(REG_JPEG_RST) = 0x00u;
    XREG(REG_JPEG_RST) = 0x01u;

    /* Halt encoder & load Q-tables while stopped */
    XREG32(REG_JPEG_CTRL) = 0uL;
    video_mjpeg_load_qtables();

    /* Frame height (BE), encoder mode/flags, MCU count - 1 (BE), frame width (BE) */
    write_u16be(REG_JPEG_HEIGHT_BE, height);
    XREG32(0xF806) = 0x0000E201uL;
    write_u16be(REG_JPEG_MCU_M1_BE, (uint16_t)(((uint32_t)width * height) >> 7) - 1u);
    write_u16be(REG_JPEG_WIDTH_BE, width);
    for (i = 0u; i < sizeof(jpeg_sampling); i++) XREG(0xF80Eu + i) = jpeg_sampling[i];

    /* SOF0 frame dimensions (LE) */
    write_u16le(REG_JPEG_WIDTH_LE, width);
    write_u16le(REG_JPEG_HEIGHT_LE, height);

    /* Start hardware JPEG encoder */
    XREG32(REG_JPEG_CTRL) = 0x01000000uL;
    EA = ea_save;
}

/* Release the video-to-USB bridge from its reset and enable the YUY2 or MJPEG path */
static void video_bridge_enable(uint8_t is_mjpeg) {
    XREG(0xF050) &= (uint8_t)~0x01;
    XREG(0xF00B) |= 0x80;
    XREG(0xF00C) |= 0x01;
    if (is_mjpeg) {
        XREG(0xF04C) |= 0x02;
        video_mjpeg_configure(cur_out_w, cur_out_h);
    }
    XREG(0xF04C) |= 0x01;
    XREG(0xF007) |= 0x03;
    XREG(0xF04D) |= 0x60;
}

/* After a stall or a pixel clock change: the current stream goes on with a clean bridge and encoder */
static void video_bridge_restart(void) {
    video_bridge_reset();
    delay_loops(500);
    video_bridge_enable(cur_is_mjpeg);
}

/*
 * FRC buffer mode. Tear-free (default) = stock double-buffer layout, Buffer 1 at
 * 0x100000..0x1FFFFF: the FRC writes one buffer while the output reads the other, so
 * every UVC frame is one whole HDMI frame (+1 frame / ~17 ms at 60 Hz). Low-latency =
 * Buffer 1 aliased onto Buffer 0: the output chases the input write pointer in a single
 * buffer (~34 ms end-to-end, but a tear can show where the read crosses the write).
 *
 * With > 1080p outputs (vid_dbg_frc_big) there is only one buffer in both modes; low-latency
 * then stops the FRC from dropping input frames (video_apply_frc_drop) and allows the search
 * for the first copy of 30 fps games (par_*).
 *
 * Switched live while streaming (llmon's stock-firmware tune has always written
 * F596/F589 mid-stream). The two bytes are ordered so the transient state is always
 * Buffer 1 = 0x000000..0x1FFFFF, never end < start.
 */
static void video_frc_apply_buffers(void) {
    XREG(0xF594) = 0x00; XREG(0xF595) = 0x00;
    XREG(0xF587) = 0xFF; XREG(0xF588) = 0xFF;
    if (vid_dbg_frc_big) {
        /* Both buffers 0x000000..0x1FFFFF (4,194,304 px) */
        REG_SDRAM_BUF1_END_HI   = 0x1F;
        REG_SDRAM_BUF1_START_HI = 0x00;
        XREG(0xF586) = 0x1F;
        return;
    }
    XREG(0xF586) = 0x0F;                /* Buffer 0: 0x000000..0x0FFFFF */
    if (frc_low_latency) {
        REG_SDRAM_BUF1_START_HI = 0x00; /* start first: 0x000000..0x1FFFFF */
        REG_SDRAM_BUF1_END_HI   = 0x0F; /* then end:    0x000000..0x0FFFFF */
    } else {
        REG_SDRAM_BUF1_END_HI   = 0x1F; /* end first:   0x000000..0x1FFFFF */
        REG_SDRAM_BUF1_START_HI = 0x10; /* then start:  0x100000..0x1FFFFF */
    }
}

#pragma save
#pragma nogcse /* needs too much internal RAM with it, see Makefile */
/* The read clock of a > 1080p stream after a change of the latency setting or for a slow USB host. Runs at
 * the output VSYNC (video_low_apply). The frame period stays, so vtot follows from it. Not
 * video_compute_matched_timing() or video_update_framerate(): they take several ms, and during a fast read
 * that overflowed the DWC3 event buffer (64 events, ~12 per ms), which stopped USB until the next replug */
static __xdata uint8_t  big_div;         /* the values for that VSYNC */
static __xdata uint16_t big_htot, big_vtot;

/* vtot for the same frame period with 0xF006 = big_div, 0 = too many lines, as in
 * video_compute_matched_timing() (A function: internal RAM) */
static void video_big_vtot(void) {
    big_htot = (big_div == 1u) ? rd_dbg_htot : vid_dbg_big_htot;
    match_den = big_div + 1u;
    match_den *= big_htot;
    match_tmp = match_den;
    match_tmp >>= 1;
    match_tmp += match_num;
    match_tmp /= match_den;
    big_vtot = (match_tmp > 4095uL) ? 0u : (uint16_t)match_tmp;
}

/* Before that VSYNC: the divisions. big_div = 0: nothing to change */
static void video_big_calc(void) {
    big_div = video_big_fast_base();
    if (!big_div) big_div = vid_dbg_big_div;
    if (big_div != cur_f006) {
        match_num = cur_f006 + 1u;
        match_num *= cur_htot;
        match_num *= cur_vtot;
        video_big_vtot();
        if (!big_vtot && big_div == 1u) {
            big_div = 2u;
            video_big_vtot();
        }
        if (big_vtot && big_div != cur_f006) return;
    }
    big_div = 0u;
}

/* At the VSYNC, before anything else: the registers have to change in the blanking (0.28 ms at 240 MHz),
 * later in the frame the switch made it a bad one */
static void video_big_clock(void) {
    match_cache_w = 0u;  /* Invalidate cached timing after a live clock change */
    if (!video_streaming || !big_div) return;
    XREG(0xF006) = big_div;                  /* VPLL: 320 MHz for all of them */
    if (big_htot < cur_htot) {
        cur_htot = big_htot;
        rd_long_line();
    } else {
        cur_htot = big_htot;
        write_u16le(REG_TG_HTOT, cur_htot);
    }
    match_f006 = big_div;
    match_htot = big_htot;
    match_vtot = big_vtot;
    cur_f006 = big_div;
    cur_vtot = big_vtot;
    big_div = 0u;
}
#pragma restore

static void video_low_apply(uint8_t enabled) {
    low_next = 0u;
    if (vid_dbg_frc_big) video_big_clock();
    if (!enabled && frc_low_latency) par_reset();   /* no more steps of a running slide or probe */
    gl_cnt = 0u;
    if (!enabled) rd_dbg_ok = 0u;            /* no fast read after a late VSYNC (rd_start_late) */
    frc_low_latency = enabled;
    video_frc_apply_buffers();
    video_apply_frc_drop();
    if (!vid_dbg_frc_big && match_n > 1u) low_retime = 1u;  /* other read speed; done by the ~10 Hz poll */
}

/* With the genlock running (> 1080p) the setting changes at the next output VSYNC, between two
 * frames: in the middle of one, the FRC would start or stop dropping input frames under the read */
void video_set_low_latency(uint8_t enabled) {
    enabled = enabled ? 1u : 0u;
    if (video_streaming && vid_dbg_frc_big) {
        uint8_t old = frc_low_latency;
        frc_low_latency = enabled;           /* for this setting */
        video_big_calc();
        frc_low_latency = old;
        if (gl_dbg_state) {
            low_next = 0x80u | enabled;
            return;
        }
    }
    video_low_apply(enabled);
}

uint8_t video_get_low_latency(void) {
    return low_next ? (low_next & 1u) : frc_low_latency;
}

/* First-copy search (par_*): off = keep the copy of a 30 fps game the stream started with */
void video_set_first_copy(uint8_t enabled) {
    enabled = enabled ? 1u : 0u;
    if (enabled != par_dbg_on) par_reset();
    par_dbg_on = enabled;
    if (!enabled) par_dbg_ok = 0u;           /* on: within 64 frames */
}

uint8_t video_get_first_copy(void) {
    return par_dbg_on;
}

/* SDRAM clock setting: takes effect at the next stream start. On needs a chip that passed the test, and that
 * only runs at boot with the setting saved (video_sdram_calibrate_fast) */
void video_set_fast_sdram(uint8_t enabled) {
    sdram_turbo = enabled ? 1u : 0u;
}

uint8_t video_get_fast_sdram(void) {
    return sdram_turbo;
}

/* SDRAM clock now, + 0x40 = this boot tested the chip for 282 MHz, + 0x80 = and it passed */
uint8_t video_get_sdram_clock(void) {
    uint8_t v = vid_dbg_pll2_fast;
    if (sdram_dbg_win3 != 0xFFu) v |= 0x40u;
    if (sdram_dbg_tap3 != 0xFFu) v |= 0x80u;
    return v;
}

/*
 * SDRAM read-capture delay (0xF5C1 bits 4:0, 32 taps). Which taps work differs per chip:
 * on the UltraSemi stick taps 12-20 corrupt ~1.5% of the stored pixels (2-pixel words read
 * back with data from other lines: "noisy, fuzzy" video at any input rate), the others are
 * clean. The map only holds for the SDRAM state after a full power-up (see video_power_up).
 * Stock (both the MACROSILICON and UltraSemi builds, config byte 0x06) never runs the
 * 0xF5E0 BIST we used before; it does this sweep: per tap, load it (0xF5CF bit 7 pulse),
 * start the hardware test (0xF5C0 bit 0 = 1), wait, read bit 0 (1 = pass), then take the
 * centre of the longest passing run, wrapping from tap 31 to tap 0. If no tap passes it
 * restores the defaults below. The test agrees with the image errors tap for tap, but only
 * without FRC traffic (it is noise while streaming), so it runs at boot before the FRC
 * starts. Blocks ~0.4 s at boot.
 */
__xdata uint8_t sdram_dbg_tap = 0xFFu;   /* chosen tap; 0xFF = no tap passed (defaults) */
__xdata uint8_t sdram_dbg_win = 0u;      /* length of the passing run it was centred in */
__xdata uint8_t sdram_dbg_pass[4];       /* test result per tap: tap n = bit (n & 7) of [n >> 3] */
/* The same at the fast SDRAM clock (210 MHz), measured at boot after video_init */
__xdata uint8_t sdram_dbg_tap2 = 0xFFu;
__xdata uint8_t sdram_dbg_win2 = 0u;
__xdata uint8_t sdram_dbg_pass2[4];
static __bit sdram_cal_fast = 0u;  /* calibrating above 180 MHz: no stock fallback */
#define SDRAM_WIN3_MIN  7u               /* fewer passing taps there: not fit for it */

static void sdram_tap_load(uint8_t tap) {
    XREG(0xF5C1) = (XREG(0xF5C1) & 0xE0u) | (tap & 0x1Fu);
    XREG(0xF5CF) |= 0x80u;
    delay_loops(200);
    XREG(0xF5CF) &= (uint8_t)~0x80u;
}

/* Test one tap: 1 = pass. The result is there within 0.5 ms; stock waits ~12 ms, kept at its clock */
static uint8_t sdram_tap_test(uint8_t tap) {
    uint8_t d;
    sdram_tap_load(tap);
    XREG(0xF5C0) |= 0x01u;
    for (d = sdram_cal_fast ? 2u : 6u; d; d--) delay_loops(2000);
    return XREG(0xF5C0) & 0x01u;
}

static void video_sdram_calibrate(void) {
    uint8_t tap, pass, lead = 0u, cur_start = 0u, cur_len = 0u, best_start = 0u, best_len = 0u;

    for (tap = 0u; tap < 32u; tap++) {
        pass = sdram_tap_test(tap);
        if (pass) {
            sdram_dbg_pass[tap >> 3] |= (uint8_t)(1u << (tap & 7u));
            if (cur_start == 0u) lead++;           /* run that starts at tap 0 */
            cur_len++;
        } else {
            sdram_dbg_pass[tap >> 3] &= (uint8_t)~(1u << (tap & 7u));
            if (cur_len > best_len) { best_start = cur_start; best_len = cur_len; }
            cur_start = tap + 1u;
            cur_len = 0u;
        }
    }
    /* A run that reaches tap 31 continues at tap 0 */
    if (cur_len != 0u && (uint8_t)(cur_len + lead) > best_len) {
        best_start = cur_start;
        best_len = cur_len + lead;
    }
    if (best_len > 32u) best_len = 32u;            /* every tap passed */

    if (best_len == 0u && sdram_cal_fast) {
        sdram_dbg_tap = 0xFFu;
    } else if (best_len == 0u) {
        /* Stock's fallback: defaults, tap 0 */
        XREG(0xF5E0) &= (uint8_t)~0x70u;
        XREG(0xF5C2)  = 0x20u;
        XREG(0xF5C3) &= 0xF0u;
        XREG(0xF5D6)  = 0x03u;
        XREG(0xF5CF)  = (XREG(0xF5CF) & 0xF0u) | 0x02u;
        sdram_tap_load(0u);
        sdram_dbg_tap = 0xFFu;
    } else {
        tap = (best_start + (best_len >> 1)) & 0x1Fu;
        sdram_tap_load(tap);
        sdram_dbg_tap = tap;
    }
    sdram_dbg_win = best_len;
}

/*
 * Which tap at 210 MHz (tap2), and with the fast-sdram setting saved, is this chip fit for 282 MHz (tap3)?
 * Without the setting the SDRAM never runs above 210 MHz, not even for the test. (A later "on" can't make up
 * for it: with an HDMI input the test is noise.) Chips differ, so 282 MHz has to be earned: at least SDRAM_WIN3_MIN taps in a row pass there, and the middle one and two to each side of
 * it still do at 306 MHz. On the UltraSemi stick 20 of 32 taps pass at 210 MHz, 10 at 282, 9 at 306
 * and the last ones fail at ~335; the picture agreed with the test within one tap at 282 MHz.
 * Tap map at 210 MHz, in the state every stream runs in (gated pipeline brought back by
 * video_power_up, VPLL running, FRC set up but no HDMI input yet, so no FRC traffic). The
 * 180 MHz results stay in sdram_dbg_tap/win/pass. Changing PLL2 with the SDRAM up but idle gives the same
 * map as a new power-up. Blocks ~0.4 s at boot.
 */
static void video_sdram_calibrate_fast(void) {
    uint8_t i, tap = sdram_dbg_tap, win = sdram_dbg_win;
    uint8_t p0 = sdram_dbg_pass[0], p1 = sdram_dbg_pass[1], p2 = sdram_dbg_pass[2], p3 = sdram_dbg_pass[3];

    sdram_cal_fast = 1u;
    if (settings_get(SETTING_FAST_SDRAM) == 1u) {
        sdram_turbo = 1u;
        sdram_dbg_win3 = 0u;
        if (video_pll2_rate(SDRAM_282)) {
            video_power_up(0x02u);
            video_sdram_calibrate();
            sdram_dbg_win3 = sdram_dbg_win;
            if (sdram_dbg_win >= SDRAM_WIN3_MIN && video_pll2_rate(SDRAM_306)) {
                sdram_dbg_tap3 = sdram_dbg_tap;
                for (i = 0u; i < 15u; i++) { /* three times each */
                    if (!sdram_tap_test(sdram_dbg_tap - 2u + i % 5u)) sdram_dbg_tap3 = 0xFFu;
                }
            }
        }
    }
    if (video_pll2_rate(SDRAM_210)) {        /* else the sweep would say nothing: tap2 stays 0xFF */
        video_power_up(0x02u);               /* unless the test did */
        video_sdram_calibrate();
        sdram_dbg_tap2 = sdram_dbg_tap;
        sdram_dbg_win2 = sdram_dbg_win;
        for (i = 0u; i < 4u; i++) sdram_dbg_pass2[i] = sdram_dbg_pass[i];
    }
    sdram_cal_fast = 0u;
    sdram_dbg_tap = tap;
    sdram_dbg_win = win;
    sdram_dbg_pass[0] = p0; sdram_dbg_pass[1] = p1; sdram_dbg_pass[2] = p2; sdram_dbg_pass[3] = p3;
    if (!vid_dbg_pwr_gated) video_power_down_now();   /* gated already: it would save 0xF003 as 0 */
    video_pll2_rate(SDRAM_180);              /* not locked: the next stream start sees it and tries again */
}

/* After a PLL2 rate change: the read tap calibrated for that clock (the 180 MHz one if no
 * tap passed at 210 MHz) */
static void video_sdram_tap_for_clock(void) {
    uint8_t tap = (vid_dbg_pll2_fast && sdram_dbg_tap2 != 0xFFu) ? sdram_dbg_tap2 : sdram_dbg_tap;
    if (vid_dbg_pll2_fast == SDRAM_282) tap = sdram_dbg_tap3;
    sdram_tap_load((tap == 0xFFu) ? 0u : tap);   /* 0xFF: stock's fallback tap 0 */
}

/*
 * SDRAM & Frame Rate Converter (FRC) initialization. Buffer 1 placement (tear-free
 * double-buffer vs low-latency single-buffer) comes from frc_low_latency.
 */
static const __code regop_t frc_reset_table[] = {
    /* 1. Set SDRAM clock divider before releasing SDRAM reset */
    REG_CLR(0xF00B, 0x40),
    REG_WR (0xF014, 0x33),
#ifdef BOARD_MS2131
    REG_MOD(0xF015, 0x11, 0x06), /* bit 4 = 0: codec audio */
#else
    REG_MOD(0xF015, 0x01, 0x16),
#endif
    REG_SET(0xF003, 0x40),
    REG_END
};

static const __code regop_t frc_power_table[] = {
    REG_SET(0xF00B, 0x40),
    REG_WR (0xF014, 0x23),
    /* 2. SDRAM controller timing */
    REG_CLR(0xF5EA, 0x06),
    REG_WR (0xF5E5, 0x51),
    REG_CLR(0xF508, 0x70),
    REG_SET(0xF507, 0x04),
    REG_WR (0xF513, 0x30),
    REG_WR (0xF510, 0x19),
    REG_CLR(0xF514, 0x02),
    /* 3. Power up SDRAM */
    REG_SET(0xF5ED, 0x01),
    REG_END
};

static const __code regop_t frc_map_table[] = {
    /* 5. FRC memory map */
    REG_WR (0xF583, 0x10),
    REG_WR (0xF58C, 0x25),
    REG_SET(0xF056, 0x01),
    /* Stride = 1920/2 = 0x03C0 */
    REG_WR (0xF597, 0xC0), REG_WR(0xF598, 0x03),
    REG_WR (0xF599, 0xC0), REG_WR(0xF59A, 0x03),
    /* Buffer 0: 0x000000..0x0FFFFF */
    REG_WR (0xF591, 0x00), REG_WR(0xF592, 0x00), REG_WR(0xF593, 0x00),
    REG_WR (0xF584, 0xFF), REG_WR(0xF585, 0xFF), REG_WR(0xF586, 0x0F),
    REG_END
};

static const __code regop_t frc_start_table[] = {
    /* Aux/audio buffer: 0x180000..0x1FFFFF (overlaps Buffer 1 exactly as stock does) */
    REG_WR (0xF5A5, 0x00), REG_WR(0xF5A6, 0x00), REG_WR(0xF5A7, 0x18),
    REG_WR (0xF5A8, 0xFF), REG_WR(0xF5A9, 0xFF), REG_WR(0xF5AA, 0x1F),
    REG_SET(0xF581, 0x21),
    REG_SET(0xF58B, 0x80),
    REG_SET(0xF500, 0x01), /* Trigger SDRAM init once */
    REG_END
};

static void video_sdram_frc_init(void) {
    run_table(frc_reset_table);
    delay_loops(500);
    run_table(frc_power_table);
    delay_loops(40000u);
    XREG(0xF5CF) &= (uint8_t)~0x20;     /* release refresh/write inhibit */

    /* 4. Pick the SDRAM read-capture delay tap (stock's sweep, not the 0xF5E0 BIST) */
    video_sdram_calibrate();

    run_table(frc_map_table);
    /* Buffer 1: 0x100000..0x1FFFFF (tear-free) or aliased to Buffer 0 (low-latency) */
    video_frc_apply_buffers();
    run_table(frc_start_table);
}

static const __code regop_t video_init_table[] = {
    /* 2. Enable video pipeline clocks & release soft resets (keep F00B bit 6 for SDRAM init) */
    REG_WR (0xF003, 0xBF),
    REG_SET(0xF004, 0x01),
    REG_WR (0xF006, 0x02), /* Output clock divider (480/3 = 160 MHz -> 1080p60 / 720p120) */
    REG_MOD(0xF00B, 0x40, 0xBC),
    REG_SET(0xF00D, 0x04),

    REG_WR (0xF017, 0x22),
    REG_WR (0xF018, 0x22),
#ifdef BOARD_MS2131 /* as its stock firmware: more pads than the MS2130 */
    REG_WR (0xF019, 0x22),
    REG_WR (0xF01A, 0x22),
    REG_WR (0xF01B, 0x88),
    REG_WR (0xF01C, 0x88),
    REG_WR (0xF01D, 0x82),
#else
    REG_WR (0xF019, 0x88),
    REG_WR (0xF01A, 0x88),
    REG_WR (0xF01B, 0x82),
#endif

    REG_SET(0xF031, 0x01),
    REG_SET(0xF030, 0x10),
    REG_MOD(0xF039, 0x0E, 0x04),
    REG_SET(0xF03A, 0x0A),
    REG_WR (0xF03B, 0x01),
    REG_WR (0xF03E, 0x01),

    REG_WR (0xF010, 0x44),
    REG_WR (0xF011, 0x44),
#ifdef BOARD_MS2131
    REG_WR (0xF012, 0x44),
    REG_WR (0xF013, 0x04),
#else
    REG_WR (0xF012, 0x04),
#endif
    REG_SET(0xF056, 0x01),
    REG_END
};

void video_init(void) {
    current_vpll_div = 0xFF;
    video_streaming = 0u;
    bcsh_brightness = 0;
    bcsh_contrast   = 0x80u;
    bcsh_saturation = 0x80u;
    bcsh_hue        = 0;
    aspect_pillarbox = 1u;
    frc_low_latency = 0u;

    /* 1. Bring up PLL2 (video/SDRAM clock) and VPLL (320 MHz for default 1080p60) */
    pll_start(0xD120u, 0x02u, 0x02u, pll2_cfg);
    REG_PLL_PWR0 |= 0x04;
    REG_PLL_PWR1 |= 0x04;
    REG_PLL_RST  &= (uint8_t)~0x04;
    video_vpll_set(2u);

    run_table(video_init_table);

    /* 3. Initialize SDRAM & FRC (tear-free double-buffer until a host selects low-latency) */
    video_sdram_frc_init();

    /* 4. Pre-load JPEG Q-tables, enable video-to-USB bridge (YUY2 default) & pre-configure 1080p60 */
    XREG(0xF04C) &= (uint8_t)~0x02;
    video_bridge_enable(0u);
    video_mjpeg_load_qtables();
    video_timing_configure(1920u, 1080u, 0u);

    /* Nothing streams until a host starts it */
    vid_dbg_pwr_gated = 0u;
    video_power_down_now();

    /* Read tap for the 210 MHz SDRAM clock of the > 1080p modes (leaves the pipeline gated) */
    video_sdram_calibrate_fast();
    if (!vid_dbg_pwr_save) video_power_up(cur_f006);
}

/* NO SIGNAL / idle: gate the pipeline unless a post-stop packetizer flush still needs it */
void video_idle_power_down(void) {
    if (!video_streaming && !pkt_flush_ticks) video_power_down();
}

/*
 * Packetizer flush after a stop. A stop leaves part of the last frame inside 0xF120 (after
 * MJPEG typically BUF1 = 0x6xxx bytes, a JPEG fragment), and the next stream sent it ahead
 * of its first frame: an MJPEG frame with a stale SOI + partial scan in front (silently
 * corrupt), or a YUY2 frame flagged as an error / short (10/24 restarts across format and
 * size changes). Holding the USB-side reset (0xF12A = 0x80) with 0xF120 running and the
 * bridge in reset clears it (0/48). It is non-blocking: video_stream_stop() starts it, the
 * ~10 Hz watchdog tick or the next stream start (live or NO SIGNAL) ends it. Do not wait for
 * VSYNC here: 0xF620 never clears while the bridge is in reset, and a ~1 s busy wait in the
 * stop path starved EP0 (HID control transfers timed out).
 */
__xdata uint8_t vid_dbg_flush_ms = 20u;   /* minimum hold when a start ends the flush early */
__xdata uint8_t vid_dbg_flushes = 0u;     /* flushes started (wrap-around) */

static void video_pkt_flush_begin(void) {
    XREG(REG_VID_PKT_CTRL) = VID_PKT_RUN;
    XREG(REG_VID_PKT_MODE) = 0x80u;
    pkt_flush_ticks = 2u; /* 100..200 ms at the watchdog tick */
    vid_dbg_flushes++;
}

void video_pkt_flush_end(void) {
    uint8_t ms;
    if (!pkt_flush_ticks) return;
    /* A stream restarted right away: hold the reset a little longer (~1 ms per step) */
    for (ms = vid_dbg_flush_ms; ms; ms--) delay_loops(450);
    pkt_flush_ticks = 0u;
    XREG(REG_VID_PKT_MODE) = 0x00u;
    XREG(REG_VID_PKT_CTRL) = VID_PKT_STOP;
}

static __xdata uint32_t wd_last_sig = 0xFFFFFFFFuL;
static __xdata uint8_t  wd_stall_cnt = 0u;
static __xdata uint8_t  wd_good_cnt = 0u;
static __xdata uint8_t  wd_f12a_pulse = 0u;
static __xdata uint8_t  wd_recover_phase = 0u;
/* Debug counters & HID-triggered actions (readable/writable over HID 0xB5/0xB6,
 * see docs/DEVELOPMENT.md). Non-static so they appear in build/open_ms2130.map. */
__xdata uint8_t wd_dbg_pulse_cnt = 0u;  /* Phase-0 0xF12A pulses issued */
__xdata uint8_t wd_dbg_rearm_cnt = 0u;  /* Phase-1 full EP7/0xF120 re-arms issued */
__xdata uint8_t wd_dbg_vsync_cnt = 0u;  /* 0xF620 VSYNC-stall bridge resets issued */
__xdata uint8_t wd_dbg_force = 0u;      /* 1 = force phase 0, 2 = force phase 1 on next tick */
/* First VSYNC-stall since boot (or since wd_dbg_snap_n was written 0 over HID): watchdog
 * ticks since the stream started, then 0xF006, 0xD156, 0xF58E, 0xF04C, 0xF050, 0xF007,
 * 0xF04D, 0xF00B, 0xF00C and 0xF120..0xF137 as they were before the bridge reset. */
__xdata uint8_t wd_dbg_snap_n = 0u;
__xdata uint8_t wd_dbg_snap[34];
static __xdata uint8_t wd_ticks = 0u;   /* watchdog ticks since the stream started (saturates) */

static __xdata uint8_t  wd_grace = 0u;
static __xdata uint8_t  wd_vs_div = 0u;

static uint32_t video_pkt_progress(void) {
    /* BUF0's 12-byte UVC header (BFH/PTS/SCR) is re-stamped by 0xF120 every time
     * BUF0 is refilled, i.e. continuously while pixel data flows. Note: an 0xF12A
     * reset also re-stamps it ONCE without any data flowing, which is why the
     * escalation phase only resets after several consecutive changes.
     * (0xF134 is NOT usable: it parks at 0x000C / 0x7800 even while healthy.) */
    return dwc3_mem_read32(DWC3_DMA_VID_BUF0) ^ dwc3_mem_read32(DWC3_DMA_VID_BUF0 + 4u);
}

static void video_wd_escalate(void) {
    if (!wd_recover_phase) {
        /* Phase 0: hold 0xF12A=0x80 across one watchdog tick (>= 1 VSYNC while
         * 0xF120=0x89 runs), cleared next tick. Fixes a wedged USB-side packetizer
         * without disturbing EP7/EP5. */
        wd_recover_phase = 1u;
        wd_f12a_pulse = 1u;
        wd_dbg_pulse_cnt++;
        XREG(REG_VID_PKT_MODE) = 0x80u;
    } else {
        /* Phase 1: packetizer never sees a frame start from the bridge (0xF130=0,
         * 0xF134 stuck at 0x000C); only a full EP7 + 0xF120 + bridge restart helps. */
        wd_recover_phase = 0u;
        wd_dbg_rearm_cnt++;
        uvc_on_video_stall();
    }
}

void video_watchdog_poll(void) {
    uint32_t sig;
    uint8_t force;
    /* While streaming, 0xF620 bit 0 self-clears on each output VSYNC and 0xF120
     * re-stamps BUF0's UVC header continuously. Recover stalls in two
     * stages (see video_wd_escalate). The escalation phase is only reset after
     * sustained progress, so a phase-0 pulse that does not help escalates to phase 1. */
    if (!video_streaming) {
        if (pkt_flush_ticks && --pkt_flush_ticks == 0u) {
            XREG(REG_VID_PKT_MODE) = 0x00u;
            XREG(REG_VID_PKT_CTRL) = VID_PKT_STOP;
        }
        if (!pkt_flush_ticks) video_power_down(); /* idle (also re-gates after a HID toggle) */
        wd_stall_cnt = 0u;
        wd_good_cnt = 0u;
        wd_recover_phase = 0u;
        wd_dbg_force = 0u;
        if (wd_f12a_pulse) {
            wd_f12a_pulse = 0u;
            XREG(REG_VID_PKT_MODE) = 0x00u;
        }
        return;
    }
    if (wd_ticks != 0xFFu) wd_ticks++;
    if (low_retime) {
        low_retime = 0u;
        video_update_framerate();
        if (!video_streaming) return;
    }
    if (wd_f12a_pulse) {
        wd_f12a_pulse = 0u;
        wd_stall_cnt = 0u;
        XREG(REG_VID_PKT_MODE) = 0x00u;
        return;
    }
    force = wd_dbg_force;
    if (force) {
        wd_dbg_force = 0u;
        wd_stall_cnt = 0u;
        wd_good_cnt = 0u;
        wd_recover_phase = (force >= 2u) ? 1u : 0u;
        video_wd_escalate();
        return;
    }
    /* The latch is re-armed below and must have cleared by the next check: at low output
     * rates only check once per output frame period (wd_frame_ticks: 1 at >= 30 fps, 5 at 5) */
    if (++wd_vs_div < wd_frame_ticks) goto progress;
    wd_vs_div = 0u;
    if ((XREG(REG_TG_LATCH_ADDR) & 0x01u) && !gl_latched) {
        wd_dbg_vsync_cnt++;
        if (!wd_dbg_snap_n) {
            uint8_t i;
            wd_dbg_snap[0] = wd_ticks;
            wd_dbg_snap[1] = XREG(0xF006);
            wd_dbg_snap[2] = XREG(0xD156);
            wd_dbg_snap[3] = XREG(0xF58E);
            wd_dbg_snap[4] = XREG(0xF04C);
            wd_dbg_snap[5] = XREG(0xF050);
            wd_dbg_snap[6] = XREG(0xF007);
            wd_dbg_snap[7] = XREG(0xF04D);
            wd_dbg_snap[8] = XREG(0xF00B);
            wd_dbg_snap[9] = XREG(0xF00C);
            for (i = 0u; i < 24u; i++) wd_dbg_snap[10u + i] = XREG(0xF120u + i);
            wd_dbg_snap_n = 1u;
        }
        video_bridge_restart();
    }
    /* Clear while the genlock runs: a VSYNC it hasn't seen yet. Arming here would lose that
     * event, and the frame would repeat the last vtot (e.g. a shortened one) */
    if (!gl_dbg_state || (XREG(REG_TG_LATCH_ADDR) & 0x01u)) {
        gl_latched = 0u;
        XREG(REG_TG_LATCH_ADDR) = 0x01;
    }

progress:
    sig = video_pkt_progress();
    if (wd_grace) {
        /* A fresh 0xF120 start needs ~300 ms before BUF0 is first refilled; do not
         * mistake that for a stall (that caused a self-sustaining restart loop). */
        wd_grace--;
        wd_last_sig = sig;
        wd_stall_cnt = 0u;
        return;
    }
    if (sig == wd_last_sig) {
        wd_good_cnt = 0u;
        /* BUF0 is refilled at least every other frame (a small MJPEG frame fits one half) */
        if (++wd_stall_cnt >= (uint8_t)(wd_frame_ticks << 1)) {
            wd_stall_cnt = 0u;
            video_wd_escalate();
        }
    } else {
        wd_last_sig = sig;
        wd_stall_cnt = 0u;
        if (++wd_good_cnt >= 3u) {
            wd_good_cnt = 0u;
            wd_recover_phase = 0u;
        }
    }
}

static __xdata uint16_t pkt_fill0;
static __xdata uint16_t pkt_fill1;
__xdata uint8_t vid_dbg_start_trb = 0u;      /* DWC3 start TRB chosen by the last video_stream_start */
__xdata uint8_t vid_dbg_start_cnt[2] = {0u, 0u}; /* starts at TRB0 / TRB1 (wrap-around) */

uint8_t video_stream_start(uint16_t width, uint16_t height, uint32_t frame_interval_100ns, uint8_t is_mjpeg) {
    uint8_t is_120hz = (!is_mjpeg && width == 1280u && height == 720u
                        && frame_interval_100ns <= 100000uL) ? 1u : 0u;
    uint8_t gated;
    cur_ival = frame_interval_100ns ? frame_interval_100ns : 166666uL;
    video_pkt_flush_end();
    video_aborted = 0u;
    wd_stall_cnt = 0u;
    wd_f12a_pulse = 0u;
    wd_recover_phase = 0u;
    cur_is_mjpeg = is_mjpeg;

    /* 0. Pre-compute frame-rate matched timing (pure computation; gives cur_f006 for
     *    video_power_up, which also relocks the VPLL), halt packetizer & JPEG, hold bridge in reset */
    video_want_fast(width);
    big_slow = 0u;
    video_compute_matched_timing(width, height, is_120hz);
    gated = vid_dbg_pwr_gated;
    if (sd_level != vid_dbg_pll2_fast || !(XREG(0xD12B) & 0x01u)) {
        /* SDRAM clock change: only with the SDRAM powered down (as boot calibrated it) */
        if (!gated) video_power_down_now();
        if (!video_pll2_rate(sd_level) && sd_level == SDRAM_282) {
            sdram_dbg_tap3 = 0xFFu;          /* not fit after all: 210 MHz until the next boot */
            video_want_fast(width);
            video_pll2_rate(sd_level);
            video_compute_matched_timing(width, height, is_120hz);
        }
        if (vid_dbg_pll2_fast != sd_level) { /* not locked: leave the SDRAM off and start no DMA */
            video_streaming = 0u;            /* still set when a running stream is started again */
            video_stream_stop();
            return 0u;
        }
        gated = 1u;
    }
    video_power_up(match_f006);
    if (gated) video_sdram_tap_for_clock();
    XREG(REG_VID_PKT_CTRL)   = VID_PKT_STOP;
    XREG(REG_VID_PKT_MODE)   = 0x00u;
    XREG(REG_JPEG_CTRL + 3u) = 0x00u;
    XREG(REG_JPEG_RST)       = 0x02u;
    XREG(0xF04C) &= (uint8_t)~0x02u;
    video_bridge_reset();
    delay_loops(500);

    rd_state = 0u;
    REG_FRC_MODE &= (uint8_t)~0x08u;         /* a stop during the fast read leaves it frozen */

    /* 1. Apply frame-rate matched VPLL/pixel clock (0xF006) & Timing Gen */
    video_timing_configure(width, height, is_120hz);
    if (video_aborted) return 1u;

    /* 2. Release bridge reset, select MJPEG vs YUY2 mode (0xF04C bit 1), init JPEG if
     *    needed, and enable bridge output right at VBLANK BEFORE arming 0xF120 + DWC3
     *    (matches stock 0x4555 so DWC3 TRB0 and 0xF120 BUF0 always start in phase). */
    video_bridge_enable(is_mjpeg);

    /* 3. Configure Hardware Video Packetizer (0xF10C..0xF12F) while stopped (0xF120=0x80) */
    write_u16le(REG_PKT_EVT_BASE_L, DWC3_DMA_EVT_BUF);
    XREG(REG_VID_PKT_CTRL)    = VID_PKT_STOP;

    write_u16le(REG_VID_PKT_BASE_L, DWC3_DMA_VID_BUF0);
    /* Ping-pong halves = one UVC payload each: 2 x 30 KB at SuperSpeed, 2 x 15 KB at
     * High-Speed (as stock), so a payload fits one 512 B-packet uvcvideo URB (see uvc.h) */
    write_u16le(REG_VID_PKT_TOTAL_L, uvc_max_payload() << 1);
    write_u16le(REG_VID_PKT_HALF_L, uvc_max_payload());
    write_u16le(REG_VID_PKT_TRB_L, DWC3_DMA_BULK_TRB);
    XREG(REG_VID_PKT_MODE)    = 0x00;

    /* 4. Stamp 12-byte UVC headers & arm circular 3-TRB ring, then start 0xF120 + DWC3 */
    dwc3_mem_write32(DWC3_DMA_VID_BUF0, 0x00008C0CuL);
    dwc3_mem_write32(DWC3_DMA_VID_BUF1, 0x00008C0CuL);
    wd_last_sig = 0xFFFFFFFFuL;
    wd_good_cnt = 0u;
    wd_grace = (uint8_t)(10u + 2u * wd_frame_ticks); /* ~1 s at the ~10 Hz tick, + 2 frames */
    wd_vs_div = 0u;
    wd_ticks = 0u;
    dwc3_ep_bulk_in_prepare_hw_ring();

    /* 5. The 0xF120 packetizer keeps its BUF0/BUF1 ping-pong position across
     *    0xF120=0x80 stops (neither 0xF120=0x00 nor an idle 0xF12A pulse resets it),
     *    while DWC3 used to always restart at TRB0/BUF0. When the previous stream
     *    stopped with BUF1 holding only its freshly stamped 12-byte header
     *    (0xF136 == 0x000C) and BUF0 holding the previous frame's tail, the
     *    packetizer resumes in BUF1: starting DWC3 at TRB0 then sent stale data and
     *    wedged (0xF130 = 0, ~every other STREAMON) until a watchdog re-arm.
     *    Start DWC3 on the half the packetizer will fill next instead.
     *    BUF0 = 0x0000 (nothing stamped, e.g. after 1360x768 @15 or 640x480 @60) is not
     *    "holding a tail": the packetizer fills BUF0 next. Reading it as one started DWC3 on
     *    TRB1, and every following lower-rate stream began with a 4-byte error frame
     *    and a VSYNC-stall bridge reset (10/10 for @15 -> @8 at High-Speed). */
    pkt_fill0 = XREG16(0xF134);
    pkt_fill1 = XREG16(0xF136);
    vid_dbg_start_trb = (pkt_fill1 == 0x000Cu && pkt_fill0 > 0x000Cu) ? 1u : 0u;
    vid_dbg_start_cnt[vid_dbg_start_trb]++;

    video_streaming = 1u;
    XREG(REG_VID_PKT_CTRL) = VID_PKT_RUN;
    dwc3_ep_bulk_in_kick_hw_ring(vid_dbg_start_trb);
    return 1u;
}

void video_stream_stop(void) {
    uint8_t was_live = video_streaming;
    video_streaming = 0u;
    video_aborted = 1u;
    wd_stall_cnt = 0u;
    wd_f12a_pulse = 0u;
    wd_recover_phase = 0u;
    XREG(REG_VID_PKT_CTRL)   = VID_PKT_STOP;
    XREG(REG_VID_PKT_MODE)   = 0x00u;
    XREG(REG_JPEG_CTRL + 3u) = 0x00u;
    XREG(REG_JPEG_RST)       = 0x02u;
    XREG(0xF04C) &= (uint8_t)~0x02u;
    video_bridge_reset(); /* Flush video-to-USB bridge FIFO */
    dwc3_ep_bulk_in_stop();
    if (was_live) video_pkt_flush_begin(); /* EP 7 is ending: nothing reaches the host */
    else          video_idle_power_down(); /* the flush tick gates it after a live stop */
}

/* --- MJPEG bitrate telemetry (sampled at ~10 Hz from hdmirx_poll) --- */

#define JPEG_STATS_WINDOW 10u /* samples per average/peak window (~1 s) */

static __xdata uint32_t js_last;
static __xdata uint32_t js_sum;
static __xdata uint32_t js_win_max;
static __xdata uint32_t js_avg;
static __xdata uint32_t js_peak;
static __xdata uint8_t  js_n;

static uint32_t jpeg_read_frame_size(void) {
    static __xdata uint32_t a;
    static __xdata uint32_t b;
    uint8_t tries = 3u;
    /* The encoder updates the 3 bytes once per frame; re-read to avoid a torn value */
    do {
        a = XREG16(REG_JPEG_FRAME_SIZE);
        a |= (uint32_t)XREG(REG_JPEG_FRAME_SIZE + 2u) << 16;
        b = XREG16(REG_JPEG_FRAME_SIZE);
        b |= (uint32_t)XREG(REG_JPEG_FRAME_SIZE + 2u) << 16;
    } while (a != b && --tries);
    return b;
}

void video_stats_poll(void) {
    if (!video_streaming || !cur_is_mjpeg) {
        js_last = 0uL; js_sum = 0uL; js_win_max = 0uL; js_avg = 0uL; js_peak = 0uL; js_n = 0u;
        return;
    }
    js_last = jpeg_read_frame_size();
    js_sum += js_last;
    if (js_last > js_win_max) js_win_max = js_last;
    if (++js_n >= JPEG_STATS_WINDOW) {
        js_avg = js_sum / JPEG_STATS_WINDOW;
        js_peak = js_win_max;
        js_sum = 0uL;
        js_win_max = 0uL;
        js_n = 0u;
    }
    if (js_avg == 0uL) js_avg = js_last; /* first window not complete yet */
    if (js_peak < js_last) js_peak = js_last;
}

uint32_t video_get_jpeg_last(void) { return js_last; }
uint32_t video_get_jpeg_avg(void)  { return js_avg; }
uint32_t video_get_jpeg_peak(void) { return js_peak; }
uint8_t  video_get_pclk_div(void)  { return cur_f006; }
uint16_t video_get_htot(void)      { return cur_htot; }
uint16_t video_get_vtot(void)      { return cur_vtot; }
uint8_t  video_is_live(void)       { return video_streaming; }

/* Input state for the committed output mode (VID_IN_*), without touching the hardware */
uint8_t video_check_input(uint16_t out_w, uint16_t out_h, uint32_t frame_interval_100ns, uint8_t is_mjpeg) {
    uint8_t is_120hz = (!is_mjpeg && out_w == 1280u && out_h == 720u
                        && frame_interval_100ns <= 100000uL) ? 1u : 0u;
    if (!hdmirx_is_locked()) {
        vid_dbg_in_state = VID_IN_NO_SIGNAL;
        return VID_IN_NO_SIGNAL;
    }
    /* cur_ival is the committed interval whenever video is live, so this doesn't disturb it */
    cur_ival = frame_interval_100ns ? frame_interval_100ns : 166666uL;
    if (!video_streaming) video_want_fast(out_w);
    video_compute_matched_timing(out_w, out_h, is_120hz);
    return video_calc_geometry(out_w, out_h);
}

uint8_t  video_get_input_state(void) { return hdmirx_is_locked() ? vid_dbg_in_state : VID_IN_NO_SIGNAL; }
uint16_t video_get_mem_w(void)       { return vid_dbg_mem_w; }
uint16_t video_get_sdram_load(void)  { return vid_dbg_load; }
uint8_t  video_get_fit(void)         { return vid_dbg_fit; }

void video_set_fit(uint8_t enabled) {
    vid_dbg_fit = enabled ? 1u : 0u;
    if (video_streaming) video_update_scaler();   /* refits, then re-checks the UVC path */
    else                 uvc_on_input_changed();  /* e.g. leave OUT OF RANGE when fitting is on */
}
