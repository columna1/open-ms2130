/* SPDX-License-Identifier: MIT */
/*
 * The video pipeline's streams: start, stop and watchdog, the video-to-USB bridge and MJPEG encoder,
 * picture controls
 */
#include "video.h"
#include "video_int.h"
#include "hw.h"
#include "ms2130_regs.h"
#include "dwc3.h"
#include "hdmirx.h"
#include "uvc.h"

static void write_u16be(uint16_t addr, uint16_t val) {
    XREG(addr)      = (uint8_t)(val >> 8);
    XREG(addr + 1u) = (uint8_t)val;
}

__xdata uint16_t cur_out_w = 1920u;
__xdata uint16_t cur_out_h = 1080u;
__xdata uint8_t  cur_is_120hz;
__xdata uint8_t  cur_is_mjpeg;
__xdata uint8_t  cur_f006 = 0x02u;
__xdata uint16_t cur_htot = 2370u;
__xdata uint16_t cur_vtot = 1125u;
__xdata uint8_t  wd_frame_ticks = 1u;  /* watchdog ticks per output frame (>= 1) */
__bit video_streaming;
static __bit video_aborted;
static __xdata int8_t   bcsh_brightness;
static __xdata uint8_t  bcsh_contrast = 0x80u;
static __xdata uint8_t  bcsh_saturation = 0x80u;
static __xdata int8_t   bcsh_hue;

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
    static const __code uint8_t csc_mode[4] = { 0x00u, 0x02u, 0x01u, 0x03u };   /* HDMI_CS_* */
    uint8_t mode = csc_mode[cs];
    if (cs == HDMI_CS_RGB) {
        REG_VID_IN_FMT &= (uint8_t)~0x02u;
        if (rgb_full_range) mode = 0x10u;
    } else {
        REG_VID_IN_FMT |= 0x02u;
    }
    REG_VID_ROUTE9 = (REG_VID_ROUTE9 & 0xC0u) | 0x04u | mode;
}

static const __code regop_t output_table[] = {
    REG_WR(REG_TG_HSYNC_W, 44), REG_WR(REG_TG_HSYNC_W + 1u, 0),
    REG_WR(REG_TG_VSYNC_W, 5),  REG_WR(REG_TG_VSYNC_W + 1u, 0),
    /* Output formatter fill colour outside the image window (pillar/letterbox bars):
     * 0xF668 = Y, 0xF669/0xF66A = Cb/Cr. Y 16 = limited-range black (stock leaves 0) */
    REG_WR(0xF668, 0x10),
    REG_WR(0xF669, 0x80),
    REG_WR(0xF66A, 0x80),
    REG_WR(0xF66B, 0x02),
    /* Sharpening bypass, no range lift (0xF6B5 bit 1): full-range passthrough */
    REG_WR(0xF6B0, 0x00),
    REG_WR(0xF6B4, 0x7A),
    REG_WR(0xF6B5, 0x00),
    REG_END
};

/*
 * Configure Output Timing Generator (0xF600..0xF6EF) and Pre/Post Scalers.
 */
static void video_timing_configure(void) {
    cur_out_w = match_in.w;
    cur_out_h = match_in.h;
    cur_is_120hz = match_in.is_120hz;

    video_compute_matched_timing();
    cur_f006 = match_f006;
    cur_htot = match_htot;
    cur_vtot = match_vtot;
    video_apply_frc_drop();
    video_apply_pixel_clock(cur_f006);

    /* Pre/post scaler, active windows (pillarbox/letterbox), & FRC stride */
    video_configure_scaler();

    /* Timing generator totals & sync widths (0xF621..0xF629) */
    XREG(0xF621) = 0x0C;
    XREG16(REG_TG_HTOT) = cur_htot;
    XREG16(REG_TG_VTOT) = cur_vtot;
    run_table(output_table);

    video_apply_bcsh();

    video_pattern_apply(hdmirx_is_locked());
    video_latch();
}

/* The chip's pattern generator in the capture path (HDMI OUT is tapped before it and stays live).
 * Unlocked it is always on (pattern 1), as before. Locked it shows the blank colour if the capture
 * is blanked, else the chosen test pattern, else it is off. The caller latches. */
static __xdata uint8_t video_pattern;       /* 0 = off, else pattern code + 1 (not saved) */
static __xdata uint8_t blank_colour;         /* 0 = off, 1 black, 2 white, 3 red, 4 green, 5 blue (not saved) */
static const __code uint8_t blank_pattern[5] = { 0x00, 0x04, 0x03, 0x02, 0x01 };

void video_pattern_apply(uint8_t locked) {
    if (!locked) {
        XREG(REG_PAT_SEL) = 0x01;
        XREG(REG_PAT_EN) = 0x01;
    } else if (blank_colour) {
        XREG(REG_PAT_SEL) = blank_pattern[blank_colour - 1u];
        XREG(REG_PAT_EN) = 0x01;
    } else if (video_pattern) {
        XREG(REG_PAT_SEL) = (uint8_t)(video_pattern - 1u);
        XREG(REG_PAT_EN) = 0x01;
    } else {
        XREG(REG_PAT_EN) = 0x00;
    }
}

void video_set_pattern(uint8_t v) {
    video_pattern = (v > VIDEO_PATTERNS) ? 0u : v;
    video_pattern_apply(hdmirx_is_locked());
    XREG(REG_VID_LATCH) = 0x01;         /* not video_latch(): 0xF620 is what the genlock and the watchdog watch */
}

void video_set_blank(uint8_t colour) {
    blank_colour = (colour > 5u) ? 1u : colour;
    video_pattern_apply(hdmirx_is_locked());
    XREG(REG_VID_LATCH) = 0x01;         /* not video_latch(): 0xF620 is what the genlock and the watchdog watch */
}

uint8_t video_get_pattern(void) {
    return video_pattern;
}

/* Stop the packetizer and the JPEG encoder and hold the video-to-USB bridge in reset */
static const __code regop_t bridge_stop_table[] = {
    REG_WR (REG_VID_PKT_CTRL, VID_PKT_STOP),
    REG_WR (REG_VID_PKT_MODE, 0x00),
    REG_WR (REG_JPEG_CTRL + 3u, 0x00),
    REG_WR (REG_JPEG_RST, 0x02),
    REG_CLR(0xF04C, 0x02),
#define BRIDGE_RESET 15u     /* from here on: only flush the bridge and assert its soft reset */
    REG_CLR(0xF04D, 0x60),
    REG_CLR(0xF007, 0x03),
    REG_CLR(0xF04C, 0x01),
    REG_SET(0xF050, 0x01),
    REG_CLR(0xF00B, 0x80),
    REG_CLR(0xF00C, 0x01),
    REG_END
};

/*
 * ITU-T T.81 Annex K.1/K.2 zig-zag quantization tables scaled to IJG Quality 75
 * (64 B luma + 64 B chroma = 128 bytes written to 0xF826/0xF827).
 */
static const __code uint8_t jpeg_qtab_q75[64 + 14] = {
    /* Luma (K.1 * 0.50, zig-zag order) */
    0x08, 0x06, 0x06, 0x07, 0x06, 0x05, 0x08, 0x07, 0x07, 0x07, 0x09, 0x09, 0x08, 0x0A, 0x0C, 0x14,
    0x0D, 0x0C, 0x0B, 0x0B, 0x0C, 0x19, 0x12, 0x13, 0x0F, 0x14, 0x1D, 0x1A, 0x1F, 0x1E, 0x1D, 0x1A,
    0x1C, 0x1C, 0x20, 0x24, 0x2E, 0x27, 0x20, 0x22, 0x2C, 0x23, 0x1C, 0x1C, 0x28, 0x37, 0x29, 0x2C,
    0x30, 0x31, 0x34, 0x34, 0x34, 0x1F, 0x27, 0x39, 0x3D, 0x38, 0x32, 0x3C, 0x2E, 0x33, 0x34, 0x32,
    /* Chroma (K.2 * 0.50, zig-zag order; hardware inserts DQT table ID 0x01 automatically) */
    0x09, 0x09, 0x09, 0x0C, 0x0B, 0x0C, 0x18, 0x0D, 0x0D, 0x18, 0x32, 0x21, 0x1C, 0x21      /* the rest is 0x32 */
};

/* 0xF80E..0xF81F: YUV 4:2:2 component sampling factors (Y = 2x1, Cb = 1x1, Cr = 1x1) */
static const __code uint8_t jpeg_sampling[18] = {
    0x00, 0x01, 0x00, 0x00, 0x21, 0x10, 0x00, 0x00, 0x11, 0x07, 0x00, 0x00, 0x11, 0x07, 0x00, 0x00, 0x00, 0x01
};

static void video_mjpeg_load_qtables(void) {
    XREG(REG_JPEG_QTAB_ADDR) = 0x00u;
    for (uint8_t i = 0; i < 128u; i++) {
        XREG(REG_JPEG_QTAB_DATA) = (i < sizeof(jpeg_qtab_q75)) ? jpeg_qtab_q75[i] : 0x32u;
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
    delay_10us(1u);
    XREG(REG_JPEG_RST) = 0x00u;
    XREG(REG_JPEG_RST) = 0x01u;

    /* Halt encoder & load Q-tables while stopped */
    XREG32(REG_JPEG_CTRL) = 0uL;
    video_mjpeg_load_qtables();

    /* Frame height (BE), encoder mode/flags, MCU count - 1 (BE), frame width (BE) */
    write_u16be(REG_JPEG_HEIGHT_BE, height);
    XREG32(0xF806) = 0x0000E201uL;
    write_u16be(REG_JPEG_MCU_M1_BE, (width >> 4) * (height >> 3) - 1u);
    write_u16be(REG_JPEG_WIDTH_BE, width);
    for (i = 0u; i < sizeof(jpeg_sampling); i++) XREG(0xF80Eu + i) = jpeg_sampling[i];

    /* SOF0 frame dimensions (LE) */
    XREG16(REG_JPEG_WIDTH_LE) = width;
    XREG16(REG_JPEG_HEIGHT_LE) = height;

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
void video_bridge_restart(void) {
    run_table(&bridge_stop_table[BRIDGE_RESET]);
    delay_ms(1u);
    video_bridge_enable(cur_is_mjpeg);
}

static __xdata uint8_t pkt_flush_ticks;   /* post-stop packetizer flush, see video_pkt_flush_begin */

void video_init(void) {
    video_clock_init();

    /* Pre-load JPEG Q-tables, enable video-to-USB bridge (YUY2 default) & pre-configure 1080p60 */
    XREG(0xF04C) &= (uint8_t)~0x02;
    video_bridge_enable(0u);
    video_mjpeg_load_qtables();
    match_in.w = 1920u;
    match_in.h = 1080u;
    video_timing_configure();

    /* Nothing streams until a host starts it */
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
__xdata uint8_t vid_dbg_flushes;     /* flushes started (wrap-around) */

static void video_pkt_flush_begin(void) {
    XREG(REG_VID_PKT_CTRL) = VID_PKT_RUN;
    XREG(REG_VID_PKT_MODE) = 0x80u;
    pkt_flush_ticks = 2u; /* 100..200 ms at the watchdog tick */
    vid_dbg_flushes++;
}

static void pkt_flush_done(void) {
    pkt_flush_ticks = 0u;
    XREG(REG_VID_PKT_MODE) = 0x00u;
    XREG(REG_VID_PKT_CTRL) = VID_PKT_STOP;
}

void video_pkt_flush_end(void) {
    if (!pkt_flush_ticks) return;
    delay_ms(vid_dbg_flush_ms);              /* a stream restarted right away: hold the reset a little longer */
    pkt_flush_done();
}

static __xdata uint32_t wd_last_sig = 0xFFFFFFFFuL;
static __xdata uint8_t  wd_stall_cnt;
static __xdata uint8_t  wd_good_cnt;
static __xdata uint8_t  wd_f12a_pulse;
static __xdata uint8_t  wd_recover_phase;
/* Debug counters & HID-triggered actions (readable/writable over HID 0xB5/0xB6,
 * see docs/DEVELOPMENT.md). Non-static so they appear in build/open_ms2130.map. */
__xdata uint8_t wd_dbg_pulse_cnt;  /* Phase-0 0xF12A pulses issued */
__xdata uint8_t wd_dbg_rearm_cnt;  /* Phase-1 full EP7/0xF120 re-arms issued */
__xdata uint8_t wd_dbg_vsync_cnt;  /* 0xF620 VSYNC-stall bridge resets issued */
__xdata uint8_t wd_dbg_force;      /* 1 = force phase 0, 2 = force phase 1 on next tick */
/* First VSYNC-stall since boot (or since wd_dbg_snap_n was written 0 over HID): watchdog
 * ticks since the stream started, then 0xF006, 0xD156, 0xF58E, 0xF04C, 0xF050, 0xF007,
 * 0xF04D, 0xF00B, 0xF00C and 0xF120..0xF137 as they were before the bridge reset. */
__xdata uint8_t wd_dbg_snap_n;
static const __code uint16_t snap_regs[9] = { 0xF006, 0xD156, 0xF58E, 0xF04C, 0xF050, 0xF007, 0xF04D, 0xF00B, 0xF00C };
__xdata uint8_t wd_dbg_snap[34];
static __xdata uint8_t wd_ticks;   /* watchdog ticks since the stream started (saturates) */

static __xdata uint8_t  wd_grace;
static __xdata uint8_t  wd_vs_div;

static void wd_reset(void) {
    wd_stall_cnt = 0u;
    wd_good_cnt = 0u;
    wd_f12a_pulse = 0u;
    wd_recover_phase = 0u;
}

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
        if (pkt_flush_ticks && --pkt_flush_ticks == 0u) pkt_flush_done();
        if (!pkt_flush_ticks) video_power_down(); /* idle (also re-gates after a HID toggle) */
        if (wd_f12a_pulse) XREG(REG_VID_PKT_MODE) = 0x00u;
        wd_reset();
        wd_dbg_force = 0u;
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
            for (i = 0u; i < sizeof(snap_regs) / 2u; i++) wd_dbg_snap[1u + i] = XREG(snap_regs[i]);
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
__xdata uint8_t vid_dbg_start_trb;      /* DWC3 start TRB chosen by the last video_stream_start */
__xdata uint8_t vid_dbg_start_cnt[2]; /* starts at TRB0 / TRB1 (wrap-around) */

uint8_t video_stream_start(uint16_t width, uint16_t height, uint32_t frame_interval_100ns, uint8_t is_mjpeg) {
    uint8_t gated;
    video_set_mode(width, height, frame_interval_100ns, is_mjpeg);
    video_pkt_flush_end();
    video_aborted = 0u;
    wd_reset();
    cur_is_mjpeg = is_mjpeg;

    /* 0. Pre-compute frame-rate matched timing (pure computation; gives cur_f006 for
     *    video_power_up, which also relocks the VPLL), halt packetizer & JPEG, hold bridge in reset */
    video_want_fast(width);
    big_slow = 0u;
    rd_htot = rd_dbg_htot;
    video_compute_matched_timing();
    gated = vid_dbg_pwr_gated;
    if (sd_level != vid_dbg_pll2_fast || !(XREG(0xD12B) & 0x01u)) {
        /* SDRAM clock change: only with the SDRAM powered down (as boot calibrated it) */
        if (!gated) video_power_down_now();
        if (!video_pll2_rate(sd_level) && sd_level == SDRAM_282) {
            sdram_dbg_cal[SDRAM_282].tap = 0xFFu;    /* not fit after all: 210 MHz until the next boot */
            video_want_fast(width);
            video_pll2_rate(sd_level);
            video_compute_matched_timing();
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
    run_table(bridge_stop_table);
    delay_ms(1u);

    rd_state = 0u;
    REG_FRC_MODE &= (uint8_t)~0x08u;         /* a stop during the fast read leaves it frozen */

    /* 1. Apply frame-rate matched VPLL/pixel clock (0xF006) & Timing Gen */
    video_timing_configure();
    if (video_aborted) return 1u;

    /* 2. Release bridge reset, select MJPEG vs YUY2 mode (0xF04C bit 1), init JPEG if
     *    needed, and enable bridge output right at VBLANK BEFORE arming 0xF120 + DWC3
     *    (matches stock 0x4555 so DWC3 TRB0 and 0xF120 BUF0 always start in phase). */
    video_bridge_enable(is_mjpeg);

    /* 3. Configure Hardware Video Packetizer (0xF10C..0xF12F) while stopped (0xF120=0x80) */
    XREG16(REG_PKT_EVT_BASE_L) = DWC3_DMA_EVT_BUF;
    XREG(REG_VID_PKT_CTRL)    = VID_PKT_STOP;

    XREG16(REG_VID_PKT_BASE_L) = DWC3_DMA_VID_BUF0;
    /* Ping-pong halves = one UVC payload each: 2 x 30 KB at SuperSpeed, 2 x 15 KB at
     * High-Speed (as stock), so a payload fits one 512 B-packet uvcvideo URB (see uvc.h) */
    XREG16(REG_VID_PKT_TOTAL_L) = uvc_max_payload() << 1;
    XREG16(REG_VID_PKT_HALF_L) = uvc_max_payload();
    XREG16(REG_VID_PKT_TRB_L) = DWC3_DMA_BULK_TRB;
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
    wd_reset();
    run_table(bridge_stop_table);
    dwc3_ep_bulk_in_stop();
    if (was_live) video_pkt_flush_begin(); /* EP 7 is ending: nothing reaches the host */
    else          video_idle_power_down(); /* the flush tick gates it after a live stop */
}

/* --- MJPEG bitrate telemetry (sampled at ~10 Hz from hdmirx_poll) --- */

#define JPEG_STATS_WINDOW 10u /* samples per average/peak window (~1 s) */

static __xdata struct {
    uint32_t last, avg, peak;    /* reported */
    uint32_t sum, win_max;       /* of the window so far */
    uint8_t  n;                  /* samples in it */
} js;

static uint32_t jpeg_read_frame_size(void) {
    static __xdata uint32_t a, b;
    uint8_t tries = 3u;
    /* The encoder updates the 3 bytes once per frame; re-read to avoid a torn value */
    b = XREG32(REG_JPEG_FRAME_SIZE);
    do {
        a = b;
        b = XREG32(REG_JPEG_FRAME_SIZE);
    } while (a != b && --tries);
    return b & 0x00FFFFFFuL;
}

void video_stats_poll(void) {
    uint8_t i;
    if (!video_streaming || !cur_is_mjpeg) {
        for (i = 0u; i < sizeof(js); i++) ((__xdata uint8_t *)&js)[i] = 0u;
        return;
    }
    js.last = jpeg_read_frame_size();
    js.sum += js.last;
    if (js.last > js.win_max) js.win_max = js.last;
    if (++js.n >= JPEG_STATS_WINDOW) {
        js.avg = js.sum / JPEG_STATS_WINDOW;
        js.peak = js.win_max;
        js.sum = 0uL;
        js.win_max = 0uL;
        js.n = 0u;
    }
    if (js.avg == 0uL) js.avg = js.last; /* first window not complete yet */
    if (js.peak < js.last) js.peak = js.last;
}

uint32_t video_get_jpeg_last(void) { return js.last; }
uint32_t video_get_jpeg_avg(void)  { return js.avg; }
uint32_t video_get_jpeg_peak(void) { return js.peak; }

uint8_t video_is_live(void) {
    return video_streaming;
}
