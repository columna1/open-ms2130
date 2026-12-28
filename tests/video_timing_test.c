/* SPDX-License-Identifier: MIT */
/* Host test for video_compute_matched_timing() in src/video_timing.c: the output rate for an input and a request, how
 * it is locked to the input, and totals that the timing generator and the genlock can take.
 * Only what it reaches has a stand-in (LINK_REACHED in the Makefile). */
#include "test_common.h"

#include "../src/ms2130_regs.h"
#include "../src/video.h"
#include "../src/video_int.h"

uint8_t cur_is_mjpeg, frc_low_latency, sd_level, usb_level, big_slow, gl_dbg_state;
uint16_t rd_htot = 3350, rd_dbg_htot = 3350;
static uint32_t in_ticks;                       /* input period, 24 MHz ticks */
static uint8_t superspeed = 1;
uint32_t hdmirx_get_frame_ticks(void) { return in_ticks; }
uint8_t usb_hid_is_superspeed(void) { return superspeed; }
uint16_t hdmirx_get_pixclk_raw(void) { return 0; }  /* unknown: no fast read over 1080p */
void usb_hid_drain(void) {}
uint8_t video_is_60(void) { return 0; }
uint32_t u32_abs_diff(uint32_t a, uint32_t b) { return a > b ? a - b : b - a; }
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

int main(void) {
    test_others();
    test_120hz();
    printf("video_timing: ok\n");
    return 0;
}
