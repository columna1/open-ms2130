/* SPDX-License-Identifier: MIT */
/* Host test for src/video_timing.c. video_compute_matched_timing(): the output rate for an input and a request, how
 * it is locked to the input, and totals that the timing generator and the genlock can take. video_calc_geometry():
 * the width that is stored of inputs wider than 1920.
 * Only what it reaches has a stand-in (LINK_REACHED in the Makefile). */
#define TEST_REG_ARRAY
#include "test_common.h"

#include "../src/ms2130_regs.h"
#include "../src/hw.h"
#include "../src/video.h"
#include "../src/video_int.h"

uint8_t cur_is_mjpeg, frc_low_latency, sd_level, usb_level, big_slow, gl_dbg_state;
uint16_t rd_htot = 3350, rd_dbg_htot = 3350;
uint8_t wd_frame_ticks;
__bit gl_behind;
static uint32_t in_ticks;                       /* input period, 24 MHz ticks */
static uint8_t superspeed = 1;
sdram_cal_t sdram_dbg_cal[5];
uint8_t vid_dbg_pll2_mode;
uint32_t hdmirx_get_frame_ticks(void) { return in_ticks; }
uint8_t usb_hid_is_superspeed(void) { return superspeed; }
static uint16_t in_raw;                         /* pixel clock, kHz x 64 / 375; 0 = unknown: no fast read over 1080p */
uint16_t hdmirx_get_pixclk_raw(void) { return in_raw; }
void usb_hid_drain(void) {}
uint8_t video_is_60(void) { return 0; }
static uint16_t size_w, size_h;                 /* input */
static uint8_t interlaced;
uint8_t hdmirx_get_input_size(uint16_t *w, uint16_t *h) { *w = size_w; *h = size_h; return 1; }
uint8_t hdmirx_is_interlaced(void) { return interlaced; }
static uint16_t size_htot;                      /* 0 = 280 more than the width */
uint16_t hdmirx_get_input_htot(void) { return size_htot ? size_htot : (uint16_t)(size_w + 280u); }
uint32_t u32_abs_diff(uint32_t a, uint32_t b) { return a > b ? a - b : b - a; }
/* handover.c: on while a half fills faster than USB sends it */
static uint8_t fast_fill, handover_on;
uint8_t video_is_fast_fill(void) { return fast_fill; }
void handover_start(uint8_t rsc, uint8_t fast) { (void)rsc; (void)fast; }
void handover_stop(void) { handover_on = 0; }
void handover_rate(uint8_t fast) { handover_on = fast; }
void handover_isr(void) {}

/* what video_update_framerate() calls */
__bit video_streaming, gl_latched;
uint8_t wd_dbg_force, cur_f006, cur_is_120hz;
uint16_t cur_htot, cur_vtot, cur_out_w, cur_out_h;
void usb_hid_poll(void) {}
void delay_10us(uint8_t n) { (void)n; }
void run_table(const regop_t *t) { (void)t; }
uint8_t hdmirx_is_locked(void) { return 1; }
uint8_t hdmirx_input_unsupported(void) { return 0; }
void video_bridge_hold(void) {}
void video_want_fast(uint16_t out_w) { (void)out_w; }
static uint8_t clock_after_stop;
void video_apply_pixel_clock(uint8_t div) { (void)div; clock_after_stop = !handover_on; }
void video_bridge_restart(void) {}
void video_genlock_retime(void) {}
void uvc_on_input_changed(void) {}
uint8_t hdmirx_get_colorspace(void) { return 0; }

#include "../src/video_timing.c"

static double fps(double in_hz, unsigned w, unsigned h, double want, uint8_t mjpeg, uint8_t low) {
    double out;
    in_ticks = in_hz ? (uint32_t)(24e6 / in_hz) : 0;
    cur_is_mjpeg = mjpeg; frc_low_latency = low;
    video_set_mode((uint16_t)w, (uint16_t)h, (uint32_t)(1e7 / want), mjpeg);
    video_timing_forget();
    video_compute_matched_timing();
    CHECK(match_f006 >= 2 && match_htot >= w && !(match_htot & 1) && match_htot <= HTOT_MAX);
    CHECK(match_vtot >= h + 24 && match_vtot <= VTOT_MAX);
    out = 480e6 / (match_f006 + 1) / match_htot / match_vtot;
    /* Locked: the output has to run at the rate that the genlock takes for granted */
    if (match_n) {
        double t = in_hz / match_n;
        if (match_cad) t = in_hz * match_cad / (match_cad + 1.0);
        if (out < t * 0.999 || out > t * 1.001) printf("%g Hz, %ux%u at %g, latency %u: %g instead of %g fps\n", in_hz, w, h, want, low, out, t);
        CHECK(out > t * 0.999 && out < t * 1.001);
    }
    return out;
}
#define NEAR(a, b) ((a) > (b) * 0.999 && (a) < (b) * 1.001)

/* A stream start waits for two input periods, or the first frames show the picture of an earlier stream */
static void test_fill(void) {
    (void)fps(60, 1920, 1080, 60, 0, 0);    CHECK(video_fill_ms(0) == 34 && video_fill_ms(1) == 34);
    (void)fps(24, 1920, 1080, 60, 0, 0);    CHECK(video_fill_ms(0) == 84);
    (void)fps(20, 1920, 1080, 60, 0, 0);    CHECK(video_fill_ms(1) == 101);
    (void)fps(120, 1280, 720, 120, 0, 0);   CHECK(video_fill_ms(1) == 17);
    /* a new SDRAM clock: with low latency too */
    (void)fps(60, 1920, 1080, 60, 0, 1);    CHECK(video_fill_ms(0) == 0 && video_fill_ms(1) == 34);
    /* a fraction of the input's rate */
    (void)fps(60, 1920, 1080, 30, 0, 0);    CHECK(video_fill_ms(1) == 0);
    /* free-running, and 5 of 6 frames */
    (void)fps(50, 1920, 1080, 30, 0, 0);    CHECK(video_fill_ms(0) == 41);
    (void)fps(60, 1920, 1080, 50, 0, 1);    CHECK(match_cad && video_fill_ms(0) == 34 && video_fill_ms(1) == 34);
    (void)fps(60, 1280, 720, 120, 0, 1);    CHECK(!match_n && video_fill_ms(0) == 34);
    (void)fps(60, 2560, 1440, 30, 0, 0);    CHECK(video_fill_ms(1) == 0);
    /* the input's rate isn't known yet */
    (void)fps(0, 1920, 1080, 60, 0, 0);     CHECK(video_fill_ms(0) == 34);
}

/* 720p YUY2 at 120 fps: an input up to about 69 Hz is shown twice */
static void test_120hz(void) {
    for (uint8_t low = 0; low <= 1; low++) {
        CHECK(NEAR(fps(60, 1280, 720, 120, 0, low), 120) && !match_n && !match_frc_drop);
        CHECK(NEAR(fps(59.94, 1280, 720, 120, 0, low), 119.88));
        CHECK(NEAR(fps(100, 1280, 720, 120, 0, low), 100) && match_n == 1);
        CHECK(NEAR(fps(120, 1280, 720, 120, 0, low), 120) && match_n == 1 && !match_frc_drop);
        /* Up to 10 % faster than the request is still 1:1, so the output is faster than the request too */
        CHECK(NEAR(fps(130, 1280, 720, 120, 0, low), 130) && match_n == 1 && !match_cad && !match_frc_drop);
        /* Faster than that: the FRC drops the frames that are too many. With low latency the genlock does, below 1.5
         * times the request: m of m + 1 frames, with the m that comes closest (165 Hz: 3 of 4, a bit over 120 fps) */
        CHECK(NEAR(fps(133, 1280, 720, 120, 0, low), low ? 133 * 9 / 10.0 : 120) && match_cad == (low ? 9 : 0) && match_frc_drop == !low);
        CHECK(NEAR(fps(144, 1280, 720, 120, 0, low), 120) && match_cad == (low ? 5 : 0) && match_frc_drop == !low);
        CHECK(NEAR(fps(165, 1280, 720, 120, 0, low), low ? 123.75 : 120) && match_cad == (low ? 3 : 0) && match_frc_drop == !low);
        CHECK(NEAR(fps(200, 1280, 720, 120, 0, low), 120) && match_frc_drop);
        CHECK(NEAR(fps(240, 1280, 720, 120, 0, low), 120) && match_n == 2 && match_frc_drop);
        CHECK(NEAR(fps(0, 1280, 720, 120, 0, low), 120) && !match_n);
    }
}

/* The size of the picture in the output frame */
static int shown(unsigned w, unsigned h, uint8_t ilace, unsigned out_w, unsigned out_h, unsigned disp_w, unsigned disp_h) {
    size_w = (uint16_t)w; size_h = (uint16_t)h; interlaced = ilace;
    video_calc_geometry((uint16_t)out_w, (uint16_t)out_h);
    if (g_disp_w == disp_w && g_disp_h == disp_h && g_mem_h <= size_h) return 1;
    printf("%ux%u%c in %ux%u: %ux%u, stored %u lines\n", w, h, ilace ? 'i' : 'p', out_w, out_h, g_disp_w, g_disp_h, g_mem_h);
    return 0;
}

/* A field has half of the picture's lines, but its shape: 1080i fills a 1080p frame, 480i and 576i are 3:2 and 5:4 like
 * 480p and 576p. HDMI sends those two with every pixel twice, or four times */
static void test_shape(void) {
    in_ticks = 400000;
    aspect_pillarbox = 1; aspect_native = 0;
    CHECK(shown(1920, 1080, 0, 1920, 1080, 1920, 1080));
    CHECK(shown(1920, 540, 0, 1920, 1080, 1920, 540));          /* really that flat */
    CHECK(shown(1920, 540, 1, 1920, 1080, 1920, 1080));
    CHECK(shown(1920, 540, 1, 1280, 720, 1280, 720));
    CHECK(shown(1920, 540, 1, 640, 480, 640, 360));
    CHECK(shown(720, 480, 0, 1920, 1080, 1620, 1080) && shown(1440, 240, 1, 1920, 1080, 1620, 1080));
    CHECK(shown(720, 576, 0, 1920, 1080, 1350, 1080) && shown(1440, 288, 1, 1920, 1080, 1350, 1080));
    CHECK(shown(720, 240, 1, 1920, 1080, 1620, 1080) && shown(2880, 288, 1, 1920, 1080, 1350, 1080));
    CHECK(shown(1440, 240, 0, 1920, 1080, 1920, 320));          /* not interlaced: as it is */
    CHECK(shown(1440, 240, 1, 640, 480, 640, 426));
    aspect_native = 1;
    CHECK(shown(1280, 720, 0, 1920, 1080, 1280, 720));
    CHECK(shown(1920, 540, 1, 1920, 1080, 1920, 1080));
    CHECK(shown(1920, 540, 1, 1280, 720, 1280, 720));
    CHECK(shown(1440, 240, 1, 1920, 1080, 720, 480));
    aspect_pillarbox = 0; aspect_native = 0;
    CHECK(shown(1920, 540, 1, 640, 480, 640, 480));
}

/* 210 MHz: every output over 1920 wide, and up to 1080p for inputs of which it shows more than half the width, on a chip
 * whose sweep at that clock found enough taps */
static void test_wants_210(void) {
    static const struct { uint16_t in, out; uint8_t wide; } k[] = {
        { 2560, 1920, 1 }, { 2560, 1600, 1 }, { 2560, 1280, 0 }, { 3440, 1920, 1 }, { 3840, 1920, 0 }, { 1920, 1920, 0 },
    };
    static const struct { uint8_t win, ok; } c[] = { { 20, 1 }, { 32, 1 }, { SDRAM_WIN_MIN, 1 }, { SDRAM_WIN_MIN - 1u, 0 }, { 0, 0 }, { 0xFF, 0 } };
    unsigned i, j;
    for (i = 0; i < sizeof k / sizeof k[0]; i++) {
        for (j = 0; j < sizeof c / sizeof c[0]; j++) {
            size_w = k[i].in; size_h = 1440; sdram_dbg_cal[SDRAM_210].win = c[j].win;
            CHECK(video_wants_210(k[i].out) == (k[i].wide && c[j].ok) && video_wants_210(2560));
        }
    }
    /* over vid_dbg_wide_mhz half the width is stored anyway (2560x1440 at 65 Hz) */
    size_w = 2560; sdram_dbg_cal[SDRAM_210].win = 20;
    in_raw = 241.5 * 64000 / 375; CHECK(video_wants_210(1920));
    in_raw = 261.8 * 64000 / 375; CHECK(!video_wants_210(1920) && video_wants_210(2560));
    in_raw = 0;
}

/* The width stored of an input for an output of up to 1080p, at 180 or 210 MHz */
static unsigned stored(unsigned w, unsigned h, double mhz, double hz, unsigned out_w, unsigned out_h, uint8_t sd) {
    uint8_t st;
    size_w = (uint16_t)w; size_h = (uint16_t)h; in_raw = (uint16_t)(mhz * 64000 / 375);
    sd_level = sd;
    (void)fps(hz, out_w, out_h, 60, 0, 1);
    st = video_calc_geometry((uint16_t)out_w, (uint16_t)out_h);
    CHECK((st == VID_IN_LIVE || st == VID_IN_FITTED) && g_mem_w <= w && g_mem_w <= out_w);
    in_raw = 0; sd_level = SDRAM_180;
    return g_mem_w;
}
static void test_stored_width(void) {
    /* 210 MHz: all the output can show. 180 MHz can't write that fast: half the input */
    CHECK(stored(2560, 1440, 241.5, 60, 1920, 1080, SDRAM_210) == 1920);
    CHECK(stored(2560, 1440, 241.5, 60, 1920, 1080, SDRAM_180) == 1280);
    CHECK(stored(2560, 1080, 181.3, 60, 1920, 810, SDRAM_210) == 1920);
    CHECK(stored(2560, 1440, 241.5, 60, 1280, 720, SDRAM_210) == 1280);
    /* half of a 4K input is all of the output, and faster than vid_dbg_wide_mhz it stays at half */
    CHECK(stored(3840, 2160, 297, 30, 1920, 1080, SDRAM_180) == 1920);
    CHECK(stored(3440, 1440, 265, 50, 1920, 804, SDRAM_210) == 1720);
    /* up to 1920 wide nothing changes */
    CHECK(stored(1920, 1080, 148.5, 60, 1920, 1080, SDRAM_180) == 1920);
    CHECK(stored(1920, 1080, 148.5, 60, 1920, 1080, SDRAM_210) == 1920);
    /* a fast one after a wide one, in a stream that keeps the 210 MHz: as narrow as in a new stream */
    size_htot = 2640;
    CHECK(stored(1920, 1080, 297, 100, 1920, 1080, SDRAM_180) == 960);
    CHECK(stored(1920, 1080, 297, 100, 1920, 1080, SDRAM_210) == 960);
    size_htot = 2720;                           /* and the wide one still gets the larger budget */
    CHECK(stored(2560, 1440, 241.5, 60, 1920, 1080, SDRAM_210) == 1920);
    size_htot = 0;
}

static void test_others(void) {
    for (uint8_t low = 0; low <= 1; low++) {
        CHECK(NEAR(fps(60, 1920, 1080, 60, 0, low), 60) && match_n == 1);
        CHECK(NEAR(fps(59.94, 1920, 1080, 60, 1, low), 59.94) && match_n == 1);
        CHECK(NEAR(fps(60, 1920, 1080, 30, 0, low), 30) && match_n == 2 && match_frc_drop);
        CHECK(NEAR(fps(120, 1920, 1080, 60, 1, low), 60) && match_n == 2);
        CHECK(NEAR(fps(60, 1920, 1080, 50, 0, low), 50) && (low ? match_cad == 5 : !match_n));
        CHECK(NEAR(fps(30, 1920, 1080, 60, 0, low), 30) && match_n == 1);
        CHECK(NEAR(fps(60, 2560, 1440, 30, 0, low), 30) && match_n == 2);
        CHECK(NEAR(fps(60, 640, 480, 10, 1, low), 10) && match_n == 6);
    }
}

/* One buffer and a read over two input periods: whole if it is locked and has more blanking */
static void test_two_periods(void) {
    static const struct { double in; unsigned w, h, want; uint8_t mjpeg, ss; } k[] = {
        { 120, 1920, 1080, 60, 0, 1 }, { 120, 1920, 1080, 60, 1, 1 }, { 120, 1280, 720, 60, 1, 1 }, { 120, 1920, 1080, 30, 0, 1 },
        { 60, 1920, 1080, 30, 1, 0 }, { 60, 640, 480, 30, 0, 0 }, { 60, 320, 240, 30, 0, 0 }, { 120, 384, 216, 60, 1, 1 },
    };
    unsigned i;
    for (i = 0; i < sizeof k / sizeof k[0]; i++) {
        superspeed = k[i].ss;
        (void)fps(k[i].in, k[i].w, k[i].h, k[i].want, k[i].mjpeg, 1);
        CHECK(match_n == 2u * match_k && match_gl && match_vtot / match_k >= k[i].h + (k[i].h > 320 ? k[i].h / 16 + 10 : 30));
    }
    superspeed = 1;
}

/* Up to 1080p: one buffer or two, the FRC's drop bit, and how often the read fits into the output period */
static unsigned frc_applied;
void video_frc_apply_buffers(void) { frc_applied++; }
static void check_frc(double in_hz, unsigned w, unsigned h, double want, uint8_t low, uint8_t one, uint8_t drop, uint8_t k) {
    (void)fps(in_hz, w, h, want, 0, low);
    REG_FRC_SYNC = 0x20;
    frc_applied = 0;
    video_apply_frc_drop();
    CHECK(video_one_buffer() == one && REG_FRC_SYNC == (drop ? 0x22 : 0x20) && match_k == k && frc_applied == 1u);
}
static void test_frc(void) {
    /* locked 1:1: two buffers with both settings. With low latency the bit makes the output read the frame that is being
     * written, and tearfree reads the one before it, which is whole in any phase */
    check_frc(60, 1920, 1080, 60, 0, 0, 0, 1);     check_frc(60, 1920, 1080, 60, 1, 0, 1, 1);
    check_frc(50, 1280, 720, 60, 0, 0, 0, 1);      check_frc(30, 1920, 1080, 60, 1, 0, 1, 1);
    gl_behind = 1;                                 /* tearfree with a host that is too slow: like low latency */
    check_frc(60, 1920, 1080, 60, 0, 0, 1, 1);     check_frc(60, 1920, 1080, 60, 1, 0, 1, 1);
    check_frc(60, 1280, 720, 120, 0, 0, 0, 1);     /* but never where the output is faster than the input */
    gl_behind = 0;
    /* the same on USB 2.0. Low latency is always locked there, tearfree in most modes */
    superspeed = 0;
    check_frc(60, 1280, 720, 60, 0, 0, 0, 1);      CHECK(match_gl);
    check_frc(60, 1280, 720, 60, 1, 0, 1, 1);      CHECK(match_gl);
    check_frc(60, 720, 480, 60, 0, 0, 0, 1);       CHECK(!match_gl);
    check_frc(60, 720, 480, 60, 1, 0, 1, 1);       CHECK(match_gl);
    check_frc(60, 1920, 1080, 30, 0, 0, 1, 1);     check_frc(60, 1920, 1080, 30, 1, 1, 0, 1);  /* no fast read */
    check_frc(60, 1920, 1080, 20, 1, 0, 1, 1);     CHECK(match_gl);        /* three periods: whole only from two buffers */
    check_frc(60, 1920, 1080, 10, 1, 0, 1, 1);     check_frc(60, 640, 480, 30, 1, 1, 0, 1);
    superspeed = 1;
    /* a fraction of the input's rate: a fast read with both, one buffer with low latency */
    check_frc(60, 1920, 1080, 30, 0, 0, 1, 2);     check_frc(60, 1920, 1080, 30, 1, 1, 0, 2);
    check_frc(60, 1920, 1080, 20, 0, 0, 1, 3);     check_frc(60, 1920, 1080, 20, 1, 1, 0, 3);
    /* tearfree only if the read takes one input period: not 1080p60 of 120 Hz with 30 fps */
    check_frc(120, 1920, 1080, 30, 0, 0, 1, 1);    check_frc(120, 1920, 1080, 30, 1, 1, 0, 2);
    /* 5 of 6 frames: the genlock picks them with low latency, in one buffer. Without it the output runs freely */
    check_frc(60, 1920, 1080, 50, 1, 1, 0, 1);     check_frc(60, 1920, 1080, 50, 0, 0, 1, 1);
    /* free-running and slower than the input: two buffers with both */
    check_frc(50, 1920, 1080, 30, 0, 0, 1, 1);     check_frc(50, 1920, 1080, 30, 1, 0, 1, 1);
    /* faster than the input, which is shown twice: with the bit the output stopped, and from one buffer every second
     * frame was torn, because the read overtakes the write */
    check_frc(60, 1280, 720, 120, 0, 0, 0, 1);     check_frc(60, 1280, 720, 120, 1, 0, 0, 1);
    /* over 1080p there is one buffer anyway, and never the bit */
    vid_dbg_frc_big = 1;
    REG_FRC_SYNC = 0x22; (void)fps(60, 2560, 1440, 30, 0, 0); video_apply_frc_drop(); CHECK(REG_FRC_SYNC == 0x20);
    vid_dbg_frc_big = 0;
}

/* A running 2560x1440 stream whose input goes from 60 to 50 Hz: a half now fills slower than USB sends it, so the early
 * handover has to end, before the new timing is written. As long as the fill stays fast it goes on */
static void test_handover_ends(void) {
    uint8_t slow;
    for (slow = 0; slow < 2; slow++) {
        video_streaming = 1;
        size_w = 2560; size_h = 1440; in_raw = 0;
        in_ticks = 24000000uL / 60;
        video_set_mode(2560, 1440, 333333uL, 0);
        cur_out_w = 2560; cur_out_h = 1440;
        video_timing_forget();
        handover_on = 1; fast_fill = !slow;
        vid_dbg_frc_big = 1;                   /* as in every stream over 1080p */
        in_ticks = 24000000uL / 50;
        video_compute_matched_timing();        /* the scaler fits already: only the timing changes */
        applied_state = video_calc_geometry(cur_out_w, cur_out_h);
        applied_mem_w = g_mem_w;
        applied_top = vid_top;
        cur_htot = 0; cur_f006 = 0xFF; clock_after_stop = 0;     /* any change of the timing */
        video_update_framerate();
        CHECK(handover_on == !slow && (!slow || clock_after_stop));
    }
    video_streaming = 0;
    vid_dbg_frc_big = 0;
}

int main(void) {
    test_handover_ends();
    test_others();
    test_two_periods();
    test_shape();
    test_fill();
    test_wants_210();
    test_stored_width();
    test_120hz();
    test_frc();
    printf("video_timing: ok\n");
    return 0;
}
