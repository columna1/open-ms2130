/* SPDX-License-Identifier: MIT */
/* Host test for src/genlock.c, piece by piece: where the first-copy search finds its line (par_place), which
 * streams it runs for and when a search frame slows down (par_setup), the target phase and which reads may run in
 * two speeds (gl_setup), the phase error in lines (gl_error), the vtot each output VSYNC gets (gl_on_output: steps,
 * jumps, the slots of a cadence, the frames 2560x1440 at 60 fps gives up), which input frames are kept out of the
 * buffer (rd_start, rd_hold), the read in two speeds and the host that can't take it (rd_go_fast, rd_go_back,
 * rd_check), the search's results, slide and spacing (par_eval, par_step), the switch from 60 to 30 fps
 * (video_leave_60), the three values of the latency setting, tearfree with a slow host (gl_watch_host), and the main loop's part (video_genlock_poll: which
 * pass sees which event, and how late). Registers and the neighbours are stand-ins.
 * Times are 16 bits that wrap, and an int has 32 here: the cases that set the times themselves, and the polled
 * ones that time a read or a search frame, keep "now" above the times it is compared with (below microframe 1024) */
#define TEST_REG_ARRAY
#include "test_common.h"
#include <unistd.h>

#define GENLOCK_TEST
#include "../src/ms2130_regs.h"

#include "../src/video.h"
#include "../src/video_int.h"

/* --- what video.c, video_clock.c and video_timing.c own: the stream that runs --- */
__bit video_streaming;
uint8_t  cur_is_mjpeg, cur_f006, frc_low_latency, lat_extreme;
uint8_t vid_dbg_layout;
uint16_t cur_out_w, cur_out_h, cur_htot, cur_vtot, g_disp_h;
match_in_t match_in;
uint8_t  match_f006, match_n, match_gl, match_cad, vid_top, vid_dbg_big_div, big_slow, vid_dbg_frc_big;
uint16_t match_htot, match_vtot, vid_dbg_big_htot;
uint32_t match_tmp, match_num;
uint8_t  hdmi_avi_seen, big_60_off;
static unsigned frc_applied, new_framerate;
void video_update_framerate(void) { new_framerate++; }
uint32_t div_round(uint32_t a, uint32_t b) { return (a + (b >> 1)) / b; }
uint8_t video_big_fast_base(void) { return 0; }
void video_apply_frc_drop(void) { frc_applied++; }
void video_timing_forget(void) {}
void delay_10us(uint8_t n) { (void)n; }
void usb_hid_drain(void) {}
static uint8_t superspeed;
uint8_t usb_hid_is_superspeed(void) { return superspeed; }

/* The HDMI input, as hdmirx.c measures it: none unless a test names one */
typedef struct { uint16_t w, h, htot, vtot; double mhz; } input_t;
static const input_t IN_1080P60 = { 1920, 1080, 2200, 1125, 148.5 };          /* CEA */
static const input_t IN_1440P60 = { 2560, 1440, 2720, 1481, 241.5 };          /* CVT-RB */
static const input_t IN_1440P30 = { 2560, 1440, 2720, 1481, 120.75 };         /* the same lines, half the clock */
static const input_t IN_2560X1080P60 = { 2560, 1080, 2720, 1111, 181.25 };    /* CVT-RB */
static const input_t *in;
uint16_t hdmirx_get_pixclk_raw(void) { return in ? (uint16_t)(in->mhz * 64000.0 / 375.0 + 0.5) : 0; }
uint8_t hdmirx_get_input_size(uint16_t *w, uint16_t *h) { if (!in) return 0; *w = in->w; *h = in->h; return 1; }
uint16_t hdmirx_get_input_htot(void) { return in ? in->htot : 0; }
uint16_t hdmirx_get_input_vtot(void) { return in ? in->vtot : 0; }
/* The USB time: DSTS bits 16:3 are the microframe */
static uint16_t usb_uframe;
uint32_t dwc3_reg_read(uint16_t addr) { CHECK(addr == 0xC70Cu); return (uint32_t)usb_uframe << 3; }

static void par_sample(void);                  /* the firmware's is assembly */
uint8_t usb_level;
static unsigned handover_stops;
void handover_stop(void) { handover_stops++; }
void handover_start(uint8_t rsc, uint8_t fast) { (void)rsc; (void)fast; }
void handover_isr(void) {}
#include "../src/genlock.c"
static uint16_t sampled_at;
static unsigned samples;
static void par_sample(void) { sampled_at = par_src; samples++; }

/* --- par_place(): where the line to compare is --- */

/* A YUY2 frame leaves the chip as payloads of 30720 bytes, a 12-byte header and 30708 of the picture, into the
 * two halves of the USB SRAM in turn; the last one is short. The search compares the last line that is whole
 * inside the last full payload. Counted here with divisions, the firmware walks the lines */
#define HEADER  12u
#define PAYLOAD 30708uL
static void expect_place(uint16_t w, uint16_t h, uint32_t payloads, uint16_t off, uint8_t tail_level) {
    uint32_t line = (uint32_t)w * 2u, total = line * h;
    uint32_t full = total / PAYLOAD, rest = total % PAYLOAD;
    uint32_t last = full * PAYLOAD / line - 1u;             /* lines 0..last end inside the full payloads */
    cur_out_w = w; cur_out_h = h;
    par_place();
    CHECK(rest != 0u && full + 1u == payloads);
    CHECK(last * line >= (full - 1u) * PAYLOAD);            /* and it starts inside the last of them */
    CHECK(par_off == HEADER + last * line - (full - 1u) * PAYLOAD && par_off == off);
    /* the level the short payload leaves in its half, low byte (0xF136). A full half reads 30720 = 0x7800,
     * an empty one 12: neither may look like it */
    CHECK(par_tail == (uint8_t)(HEADER + rest) && par_tail == tail_level);
    CHECK(par_tail != 0x00u && par_tail != HEADER);
    /* 64 samples of luma (even bytes) spread over that line, none beyond its end */
    CHECK(!(par_pitch & 1u) && !((par_off - HEADER) & 1u));
    CHECK(64uL * par_pitch <= line && 64uL * par_pitch > line - line / 10u);
    CHECK(par_off + 63uL * par_pitch < HEADER + PAYLOAD);
}

static void test_line_place(void) {
    static const uint16_t sizes[][2] = { {1600, 1200}, {1360, 768}, {1280, 1024}, {1280, 960}, {1024, 768},
        {800, 600}, {720, 576}, {720, 480}, {640, 480}, {640, 360}, {384, 216}, {320, 240} };
    unsigned i;
    /* 1920x1080: 4,147,200 B = 135 x 30708 + 1620, so 136 payloads and a level of 1632 = 0x660.
     * Payload 135 has the bytes from 4,114,872 on; line 1078 starts at 4,139,520 and ends at 4,143,360,
     * line 1079 ends past 4,145,580. 4,139,520 - 4,114,872 + 12 = 24,660 */
    expect_place(1920, 1080, 136, 24660, 0x60);
    /* 1280x720: 1,843,200 B = 60 x 30708 + 720: 61 payloads, level 732 = 0x2DC. Payload 60 starts at
     * 1,811,772, line 718 at 1,838,080: + 12 = 26,320 */
    expect_place(1280, 720, 61, 26320, 0xDC);
    /* 2560x1440: 7,372,800 B = 240 x 30708 + 2880: 241 payloads, level 2892 = 0xB4C. Payload 240 starts at
     * 7,339,212, line 1438 at 7,362,560: + 12 = 23,360 */
    expect_place(2560, 1440, 241, 23360, 0x4C);
    for (i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        uint32_t total = (uint32_t)sizes[i][0] * 2u * sizes[i][1];
        uint32_t line = (uint32_t)sizes[i][0] * 2u, full = total / PAYLOAD;
        expect_place(sizes[i][0], sizes[i][1], full + 1u,
                     (uint16_t)(HEADER + (full * PAYLOAD / line - 1u) * line - (full - 1u) * PAYLOAD),
                     (uint8_t)(HEADER + total % PAYLOAD));
    }
}

/* Which half has the line changes from frame to frame (1920x1080: every time), so it is read from the fill
 * level of half 1: with the short payload there the line is in half 0, with a full half 1 it is there */
static void test_line_half(void) {
    cur_out_w = 1920; cur_out_h = 1080;
    par_reset();
    par_place();
    samples = 0;
    xreg[0xF136] = 0x60;                                    /* 1632 bytes: the short payload */
    par_grab();
    CHECK(samples == 1u && sampled_at == 24660u);
    xreg[0xF136] = 0x00;                                    /* 30720 bytes: full */
    par_grab();
    CHECK(samples == 2u && sampled_at == DWC3_DMA_VID_BUF1 + 24660u);
}

/* --- par_setup(): which streams are searched, and the times of a search frame --- */

/* Output timing as video_compute_matched_timing() picks it (frames per second = 480 MHz / (div + 1) / htot /
 * vtot) and the input period in 24 MHz ticks */
typedef struct { uint16_t w, h; uint8_t div; uint16_t htot, vtot; uint32_t tin; } stream_t;
static const stream_t M_1080P30_OF_60 = { 1920, 1080, 2, 2396, 2226, 400000uL };     /* 30.00 */
static const stream_t M_1080P30_OF_5994 = { 1920, 1080, 2, 2394, 2230, 400400uL };   /* 29.97 */
static const stream_t M_720P30_OF_60 = { 1280, 720, 5, 1766, 1510, 400000uL };       /* 30.00 */
static const stream_t M_1080P25_OF_50 = { 1920, 1080, 2, 2870, 2230, 480000uL };     /* 25.00 */
static const stream_t M_720P60_OF_120 = { 1280, 720, 2, 1766, 1510, 200000uL };      /* 60.00 */
static const stream_t M_720P50_OF_100 = { 1280, 720, 2, 2122, 1508, 240000uL };      /* 50.00 */
static const stream_t M_1080P60 = { 1920, 1080, 2, 2396, 1113, 400000uL };           /* 60.00 */
static const stream_t M_1080P10_OF_60 = { 1920, 1080, 15, 2662, 1127, 400000uL };    /* 10.00, read at 30 MHz */
static const stream_t M_720P10_OF_60 = { 1280, 720, 35, 1766, 755, 400000uL };       /* 10.00, read at 13.3 MHz */
static const stream_t M_1440P30_OF_60 = { 2560, 1440, 3, 2636, 1519, 400331uL };     /* 29.97, read at 120 MHz */
static const stream_t M_1440P30 = { 2560, 1440, 3, 2636, 1519, 800662uL };           /* the same from a 30 Hz input */
static const stream_t M_1440P60 = { 2560, 1440, 1, 2703, 1481, 400331uL };           /* 59.95, read at 240 MHz */

/* Every second input frame of m as YUY2 over SuperSpeed with latency low, and first-copy as after a boot */
static void defaults(const stream_t *m) {
    vid_dbg_layout = 0;
    cur_out_w = m->w; cur_out_h = g_disp_h = m->h;
    cur_f006 = m->div; cur_htot = m->htot; cur_vtot = match_vtot = m->vtot;
    match_in.tin = m->tin; match_in.low = 0; match_n = 2; match_gl = 1; match_cad = 0; vid_dbg_frc_big = 0;
    vid_top = 20;
    cur_is_mjpeg = 0; frc_low_latency = 1; lat_extreme = 0; par_dbg_on = 1; superspeed = 1;
    in = NULL;
}
/* The same for 2560x1440 at a part of the input's rate: one buffer, and no genlock timing (GL_BIG) */
static void defaults_big(const stream_t *m) {
    defaults(m);
    vid_dbg_frc_big = 1; match_gl = 0;
}
/* What the genlock works out at the start of that stream: 1 = the search may run */
static uint8_t searches(void) {
    gl_period();
    par_setup();
    return par_dbg_ok;
}

/* The search is for 30 fps games, which a console sends as 60 Hz with every picture twice. Every second frame
 * of a 100 or 120 Hz input is real 50 or 60 fps: there a search frame would only show its bottom lines one
 * input frame newer (found in the review of #74), and a 50 Hz input was never meant */
static void test_search_only_for_60hz_inputs(void) {
    defaults(&M_1080P30_OF_60);   CHECK(searches());
    defaults(&M_1080P30_OF_5994); CHECK(searches());
    defaults(&M_720P30_OF_60);    CHECK(searches());
    defaults(&M_720P60_OF_120);   CHECK(!searches());
    defaults(&M_720P50_OF_100);   CHECK(!searches());
    defaults(&M_1080P25_OF_50);   CHECK(!searches());
    /* the limits the code names: 57 to 64 Hz */
    defaults(&M_1080P30_OF_60); match_in.tin = 24000000uL / 57u; CHECK(searches());
    defaults(&M_1080P30_OF_60); match_in.tin = 24000000uL / 64u; CHECK(searches());
    defaults(&M_1080P30_OF_60); match_in.tin = 24000000uL / 56u; CHECK(!searches());
    defaults(&M_1080P30_OF_60); match_in.tin = 24000000uL / 65u; CHECK(!searches());
}

/* What else it needs: YUY2, SuperSpeed, low latency, every second input frame, and the first-copy setting,
 * which latency extreme overrides */
static void test_search_conditions(void) {
    defaults(&M_1080P30_OF_60); cur_is_mjpeg = 1;    CHECK(!searches());
    defaults(&M_1080P30_OF_60); superspeed = 0;      CHECK(!searches());
    defaults(&M_1080P30_OF_60); frc_low_latency = 0; CHECK(!searches());
    defaults(&M_1080P30_OF_60); match_n = 1;         CHECK(!searches());
    defaults(&M_1080P30_OF_60); match_n = 3;         CHECK(!searches());
    defaults(&M_1080P30_OF_60); par_dbg_on = 0;      CHECK(!searches());
    defaults(&M_1080P30_OF_60); par_dbg_on = 0; lat_extreme = 1; CHECK(searches());
}

/* A search frame is read at the stream's clock down to line par_sw and at a part of it from there, 28 lines
 * of blanking included, so that it ends 0.6 ms after the period it started in: then its last lines show the
 * next input frame. Up to 1080p the read takes one of the two input periods and the part is a third, a 120 MHz
 * read of 2560x1440 takes nearly both and it is half. In microseconds, a line being htot x (div + 1) / 480 MHz */
static void expect_probe(const stream_t *m, double part) {
    double line, end, period;
    if (part == 2.0) defaults_big(m); else defaults(m);
    CHECK(searches());
    line = m->htot * (m->div + 1.0) / 480.0;
    period = line * m->vtot;
    CHECK(par_sw < m->h);
    end = line * par_sw + part * line * (m->h + 28u - par_sw);
    CHECK(end - period > 500.0 && end - period < 700.0);
    CHECK(480.0 / (par_div + 1.0) * part == 480.0 / (m->div + 1.0));     /* 0xF006 of that part of the clock */
    /* when to switch, 1/64 of a 125 us microframe after the VSYNC: within a line of that line's start */
    CHECK(par_t * (125.0 / 64.0) <= line * par_sw && par_t * (125.0 / 64.0) > line * (par_sw - 1.0));
}
static void test_search_frame_timing(void) {
    expect_probe(&M_1080P30_OF_60, 3.0);
    expect_probe(&M_1080P30_OF_5994, 3.0);
    expect_probe(&M_720P30_OF_60, 3.0);
    expect_probe(&M_1440P30_OF_60, 2.0);
}

/* --- gl_error(): how many lines the output VSYNC is late --- */

/* The times are in 1/64 microframe (1.953 us). The 240 MHz read with htot 2750 (fast-usb) has lines of
 * 2750 / 240 MHz = 11.458 us = 5.867 units: 1000 units are 170.5 lines. As a whole number of units a line is 5,
 * which made it 200, and the genlock then overshot by 17 %: the answer has to be within 2 % */
static int16_t error_at(int16_t phase, uint16_t goal) { gl_e = phase; return gl_error(goal); }
static void test_error_in_lines(void) {
    int16_t lines;
    defaults(&M_1080P30_OF_60);                             /* 60 Hz input: a period of 8533 units */
    cur_f006 = 1; cur_htot = 2750;
    gl_period();
    CHECK(gl_p == 8533u);
    lines = error_at(2000 + 1000, 2000);
    CHECK(lines >= 168 && lines <= 173 && gl_dbg_err == 1000);
    lines = error_at(2000 - 1000, 2000);                    /* early */
    CHECK(lines <= -168 && lines >= -173 && gl_dbg_err == -1000);
    /* within half a period of the goal: 1000 units before the next input VSYNC is 1000 early */
    lines = error_at(2000 + 8533 - 1000, 2000);
    CHECK(lines <= -168 && lines >= -173 && gl_dbg_err == -1000);
    CHECK(error_at(2000, 2000) == 0);
    /* the 120 MHz read with htot 2636: 21.97 us = 11.25 units, 1000 units are 88.9 lines */
    cur_f006 = 3; cur_htot = 2636;
    gl_period();
    lines = error_at(1000, 0);
    CHECK(lines >= 87 && lines <= 90);
}

/* --- gl_setup(): the target, and what may run with this input --- */

#define UNITS(us) ((us) * 64.0 / 125.0)                     /* 1/64 microframe */
static double in_line(void) { return UNITS(in->htot / in->mhz); }
static double out_line(void) { return UNITS(cur_htot * (cur_f006 + 1.0) / 480.0); }

/* The output VSYNC should come this long after the input's: the input's blanking and 4 lines, less the output
 * lines in front of the picture (counted in whole time units, as the firmware has them), the time the write of
 * the picture takes longer than its read if it does, and the margins */
static double expect_target(uint16_t disp_h, double margin) {
    double t = in_line() * (in->vtot - in->h + 4u) + margin;
    double longer = in_line() * in->h - out_line() * disp_h;
    t -= (double)(((cur_out_h - disp_h) / 2u + vid_top) * (unsigned)out_line());
    return longer > 0.0 ? t + longer : t;
}
static int near(double is, double want, double by) { return is >= want - by && is <= want + by; }

static void test_target(void) {
    /* 1080p60 as it comes: 49 input lines of 14.8 us less 20 output lines of 15 us, + 0.1 ms */
    defaults(&M_1080P60); match_n = 1; in = &IN_1080P60;
    gl_setup();
    CHECK(gl_p == 8533u && near(gl_dbg_tgt, expect_target(1080, 50.0), 3.0));
    CHECK(gl_dbg_tgt > 250 && gl_dbg_tgt < 300);             /* ~0.55 ms */
    /* a 2560x1080 input as a letterbox of 810 lines: 135 more output lines before the picture, and its write
     * takes 4 ms longer than the read of those 810 lines, so the read starts that much later */
    defaults(&M_1080P60); match_n = 1; in = &IN_2560X1080P60; g_disp_h = 810;
    gl_setup();
    CHECK(near(gl_dbg_tgt, expect_target(810, 50.0), 4.0));
    CHECK(gl_dbg_tgt > 1100 && gl_dbg_tgt < 1400);
    /* Moving the same picture to the top removes 135 lines before it. */
    int16_t centred = gl_dbg_tgt;
    vid_dbg_layout = VID_LAYOUT_TOP_LEFT;
    gl_setup();
    CHECK(gl_dbg_tgt == centred + 135 * gl_line);
    /* the short blanking of 2560x1440 at 60 fps (6 lines), and its margins: 0.2 ms with low latency, 1 ms tearfree */
    defaults(&M_1440P60); match_n = 1; in = &IN_1440P60; vid_dbg_frc_big = 1; vid_top = 6;
    gl_setup();
    CHECK(near(gl_dbg_tgt, expect_target(1440, 50.0 + 100.0), 3.0));
    frc_low_latency = 0;
    gl_setup();
    CHECK(near(gl_dbg_tgt, expect_target(1440, 50.0 + 512.0), 3.0));
    match_cad = 5;                                          /* but not in a cadence: its slots are narrow */
    gl_setup();
    CHECK(near(gl_dbg_tgt, expect_target(1440, 50.0 + 100.0), 3.0) && gl_slot == gl_p / 5u);
    /* 2560x1440 at 30 fps from a 30 Hz input: 0.2 ms, and the write is 1 ms slower than the 120 MHz read */
    defaults_big(&M_1440P30); match_n = 1; in = &IN_1440P30;
    gl_setup();
    CHECK(near(gl_dbg_tgt, expect_target(1440, 50.0 + 100.0), 4.0));
    CHECK(in_line() * 1440.0 - out_line() * 1440.0 > 400.0);
    /* 10 fps: the read takes 80 ms longer than the write, more than the 64 ms a 16-bit difference holds. Taken for
     * a write that takes longer, it put the target 46 ms behind the input and the output never locked (#83) */
    defaults(&M_1080P10_OF_60); match_n = 6; frc_low_latency = 0; in = &IN_1080P60;
    CHECK(out_line() * 1080.0 - in_line() * 1080.0 > 32768.0);
    gl_setup();
    CHECK(near(gl_dbg_tgt, expect_target(1080, 50.0), 3.0));
    CHECK(gl_dbg_tgt > -520 && gl_dbg_tgt < -440);          /* ~0.9 ms before it: 20 slow output lines */
    defaults(&M_720P10_OF_60); match_n = 6; frc_low_latency = 0; in = &IN_1080P60;
    CHECK(out_line() * 720.0 - in_line() * 1080.0 > 32768.0);
    gl_setup();
    CHECK(near(gl_dbg_tgt, expect_target(720, 50.0), 3.0));
    CHECK(gl_dbg_tgt > -960 && gl_dbg_tgt < -880);          /* ~1.8 ms: 20 lines of 132 us */
    /* nothing known of the input, or a blanking that can't be: a 16th of the period */
    defaults(&M_1080P60); match_n = 1;
    gl_setup();
    CHECK(gl_dbg_tgt == 533);
    {
        static const input_t most = { 1920, 1080, 2200, 1080 + 255, 148.5 };   /* the most that is believed */
        static const input_t odd = { 1920, 1080, 2200, 1080 + 256, 148.5 };
        in = &most;
        gl_setup();
        CHECK(near(gl_dbg_tgt, expect_target(1080, 50.0), 4.0) && gl_dbg_tgt > 1500);
        in = &odd;
        gl_setup();
        CHECK(gl_dbg_tgt == 533);
    }
}

/* The two-speed read is for 2560x1440 at a part of the input's rate, with low latency over SuperSpeed, from an
 * input of that height (or with the 240 MHz base clock), when the input frame is complete well before the read
 * ends. The first-copy search follows the same stream there */
static uint8_t two_speeds(void) { gl_setup(); return rd_dbg_ok; }
static void test_two_speed_conditions(void) {
    defaults_big(&M_1440P30_OF_60); in = &IN_1440P60;
    CHECK(two_speeds() == rd_dbg_mode && rd_dbg_mode == 3u && par_dbg_ok == 1u);
    defaults_big(&M_1440P30_OF_60); in = &IN_1440P60; frc_low_latency = 0; CHECK(!two_speeds() && !par_dbg_ok);
    defaults_big(&M_1440P30_OF_60); in = &IN_1440P60; superspeed = 0;      CHECK(!two_speeds() && !par_dbg_ok);
    defaults_big(&M_1440P30_OF_60); in = &IN_1440P60; cur_out_w = 1920;    CHECK(!two_speeds());
    defaults_big(&M_1440P30_OF_60); in = &IN_1440P60; cur_is_mjpeg = 1;    CHECK(two_speeds() && !par_dbg_ok);
    /* every input frame is shown: none to keep out */
    defaults_big(&M_1440P30); in = &IN_1440P30; match_n = 1;               CHECK(!two_speeds());
    /* a 1080p input scaled up: only with the 240 MHz base clock */
    defaults_big(&M_1440P30_OF_60); in = &IN_1080P60;                      CHECK(!two_speeds());
    defaults_big(&M_1440P30_OF_60); in = &IN_1080P60; cur_f006 = 1; cur_htot = 3350; CHECK(two_speeds());
    /* nothing known of the input */
    defaults_big(&M_1440P30_OF_60);                                        CHECK(!two_speeds() && !par_dbg_ok);
    /* up to 1080p and 2560x1440 at 60 fps (genlock timing) never: the read ends with the write */
    defaults(&M_1080P30_OF_60); in = &IN_1080P60;                          CHECK(!two_speeds() && par_dbg_ok == 1u);
    defaults(&M_1440P60); in = &IN_1440P60; match_n = 1; vid_dbg_frc_big = 1; CHECK(!two_speeds() && !par_dbg_ok);
}

/* --- gl_on_output(): the vtot of the frame that starts --- */

#define VTOT XREG16(REG_TG_VTOT)
/* A stream whose genlock is locked and has made its first correction, without first-copy search */
static void locked(const input_t *i) {
    in = i;
    par_reset();
    gl_setup();
    par_dbg_ok = 0;
    gl_first = 0; gl_catch = 0; gl_settle = 0; gl_last = 0;
    gl_dbg_jumps = 0; gl_dbg_slips = 0; gl_leave_60 = 0; rd_state = 0; low_next = 0;
    REG_FRC_MODE = 0;
}
/* The output VSYNC is seen `phase` after the last input VSYNC: the vtot it arms */
static uint16_t vsync(int16_t phase) {
    while (phase < 0) phase += (int16_t)gl_p;
    gl_dbg_state = 2; gl_age = 0;
    gl_t_in = 20000u; gl_now = (uint16_t)(20000u + phase);
    VTOT = 0; xreg[REG_TG_LATCH_ADDR] = 0; gl_latched = 0;
    gl_on_output();
    CHECK(xreg[REG_TG_LATCH_ADDR] == 1u && gl_latched);     /* armed with it, and the watchdog is told */
    return VTOT;
}
/* ... `lines` output lines after the target (+ = late). In fours, which are a whole number of time units */
static uint16_t vsync_late(int16_t lines) { return vsync(gl_dbg_tgt + lines / 4 * (int16_t)gl_line4); }

/* Half of the error per frame. A frame gets shorter only as far as the blanking allows: vtot below the picture, the lines
 * in front of it and 4 more stops the output. An output that is early by more than 0.3 ms (up to 1080p, low latency) or 16 lines
 * (above) gets the whole error at once: near the start of the input frame it would tear */
static void test_steps(void) {
    defaults(&M_1080P60); match_n = 1; locked(&IN_1080P60);
    CHECK(gl_room() == 1113 - 1080 - 20 - 4);
    CHECK(vsync_late(0) == 1113u && gl_dbg_corr == 0 && gl_dbg_err == 0);
    CHECK(vsync_late(12) == 1113u - 6u && gl_dbg_corr == 6);
    CHECK(vsync_late(-12) == 1113u + 6u && gl_dbg_corr == -6);
    CHECK(vsync_late(16) == 1113u - 8u);
    CHECK(vsync_late(20) == 1113u - 9u);                    /* the room */
    CHECK(vsync_late(400) == 1113u - 9u);
    CHECK(vsync_late(-16) == 1113u + 8u && !gl_dbg_jumps);
    CHECK(vsync_late(-32) == 1113u + 32u && gl_dbg_jumps == 1u);
    CHECK(vsync_late(0) == 1113u && vsync_late(0) == 1113u);            /* settling */
    CHECK(vsync_late(-400) == 1113u + 400u && gl_dbg_jumps == 2u);
    CHECK(vsync_late(0) == 1113u && vsync_late(0) == 1113u);
    frc_low_latency = 0;                                    /* tearfree is whole there too: no hurry */
    CHECK(vsync_late(-400) == 1113u + 16u && gl_dbg_jumps == 2u);
    gl_behind = 1;                                          /* unless the host is slow: it reads like low latency */
    CHECK(vsync_late(-400) == 1113u + 400u && gl_dbg_jumps == 3u);
    CHECK(vsync_late(0) == 1113u && vsync_late(0) == 1113u);
    gl_behind = 0;
    frc_low_latency = 1;
    /* the blanking of 2560x1440 at 60 fps: 6 lines in front */
    defaults(&M_1440P60); match_n = 1; match_in.low = MATCH_60; vid_dbg_frc_big = 1; vid_top = 6;
    locked(&IN_1440P60);
    CHECK(gl_room() == 1481 - 1440 - 6 - 2);                /* 2 lines after the picture instead of 4 */
    CHECK(vsync_late(360) == 1481u - 33u);
    CHECK(1481u - 33u > vid_top + 1440u);                   /* never into the picture: that freezes the output */
    CHECK(vsync_late(-16) == 1481u + 8u && !gl_dbg_jumps);
    /* one buffer and early by more than 16 lines: it tears at the top, so the whole error at once */
    CHECK(vsync_late(-20) == 1481u + 20u && gl_dbg_jumps == 1u);
    CHECK(vsync_late(-400) == 1481u + 400u && gl_dbg_jumps == 2u);
    /* an input event older than 32 periods says nothing: the nominal frame, and it starts over */
    gl_dbg_state = 2; gl_age = 32; VTOT = 0; gl_first = 0;
    gl_on_output();
    CHECK(VTOT == 1481u && gl_dbg_state == 1u && gl_first && gl_dbg_corr == 0);
    /* never more than the counter has */
    defaults(&M_1440P60); match_n = 1; vid_dbg_frc_big = 1; cur_vtot = 4000;
    locked(&IN_1440P60);
    CHECK(vsync_late(-400) == 4095u);
}

/* After a start the whole error is corrected in one frame: shorter if the blanking has the lines, else longer,
 * up to the target after the next input VSYNC (the frame may come out a few lines short of it, the steps follow).
 * Up to 1080p two frames without a correction follow, while it takes effect */
static void test_first_correction(void) {
    uint16_t vt;
    double lines;
    defaults(&M_1080P60); match_n = 1; locked(&IN_1080P60);
    gl_first = 1;
    CHECK(vsync_late(8) == 1113u - 8u && !gl_first && gl_dbg_jumps == 1u);
    CHECK(vsync_late(100) == 1113u && vsync_late(100) == 1113u);         /* settling */
    CHECK(vsync_late(12) == 1113u - 6u);
    gl_first = 1;
    CHECK(vsync_late(-200) == 1113u + 200u && gl_dbg_jumps == 2u);
    gl_settle = 0; gl_first = 1; par_soon = 0;
    vt = vsync_late(200);                                   /* 3 ms late: 13.6 ms to the next target */
    lines = (gl_p - 50.0 * gl_line4) / out_line();
    CHECK(vt > 1113u + lines * 0.99 - 4.0 && vt < 1113u + lines * 1.03 && gl_dbg_jumps == 3u);
    CHECK(par_soon);                                        /* that may be the other copy of a 30 fps game */
    /* the frame after a search frame is late on purpose (gl_catch): shorter by what there is, never longer */
    gl_settle = 0; gl_catch = 1;
    CHECK(vsync_late(200) == 1113u - 9u && !gl_catch && gl_dbg_jumps == 4u);
    /* over 1080p the next frame is corrected again: no settling */
    defaults(&M_1440P60); match_n = 1; match_in.low = MATCH_60; vid_dbg_frc_big = 1; vid_top = 6;
    locked(&IN_1440P60);
    gl_first = 1;
    CHECK(vsync_late(-200) == 1481u + 200u && vsync_late(12) == 1481u - 6u);
}

/* 2560x1440 at 60 fps makes up only 31 lines (0.35 ms) per frame. A frame that is over a quarter period late and
 * lost over 2 ms since the one before gives an input frame up: one long frame to the next target. The 12th
 * of those without a break means that the host can't take this rate: that frame gets 4095 lines, and
 * video_leave_60() is asked for */
static void test_slips(void) {
    uint16_t vt;
    double lines;
    unsigned i;
    defaults(&M_1440P60); match_n = 1; match_in.low = MATCH_60; vid_dbg_frc_big = 1; vid_top = 6;
    locked(&IN_1440P60);
    CHECK(vsync_late(0) == 1481u);
    vt = vsync_late(540);                                   /* 3110 units = 6 ms late, all of it new */
    lines = (gl_p - 135.0 * gl_line4) / out_line();
    CHECK(vt > 1481u + lines * 0.99 - 4.0 && vt < 1481u + lines * 1.03);
    CHECK(gl_dbg_slips == 1u && gl_dbg_jumps == 1u && !gl_leave_60);
    /* late but not falling behind any more, or by less than a quarter period: it catches up in steps */
    CHECK(vsync_late(600) == 1481u - 33u && gl_dbg_slips == 1u);
    CHECK(vsync_late(0) == 1481u);
    CHECK(vsync_late(360) == 1481u - 33u && gl_dbg_slips == 1u);
    /* the same stream without the mode's flag (a cadence of a smaller output has it too): slips aren't counted */
    match_in.low = 0;
    CHECK(vsync_late(0) == 1481u && vsync_late(540) > 2000u && gl_dbg_slips == 1u);
    match_in.low = MATCH_60;
    for (i = 2; i < 12; i++) {
        CHECK(vsync_late(0) == 1481u);
        CHECK(vsync_late(540) > 2000u && gl_dbg_slips == i && !gl_leave_60);
    }
    CHECK(vsync_late(0) == 1481u);
    CHECK(vsync_late(540) == 4095u && gl_dbg_slips == 12u && gl_leave_60 == 1u);
    /* every second frame of the input is shown (30 fps): a late read is whole, nothing to give up */
    defaults_big(&M_1440P30_OF_60); locked(&IN_1440P60);
    CHECK(vsync_late(0) == 1519u);
    CHECK(vsync_late(300) < 1519u && !gl_dbg_slips && !gl_dbg_jumps);
}

/* While the source changes its rate, the match for the new one, and with it gl_p and GL_BIG, is there before the new timing.
 * The output is late or early in every frame then, which says nothing about the host */
static void test_late_between_rates(void) {
    unsigned i;
    /* 60 -> 30 Hz: no genlock timing any more, but the output still runs at 60 fps */
    defaults(&M_1440P60); match_n = 1; match_gl = 0; vid_dbg_frc_big = 1; vid_top = 6; rd_htot = 2750; match_vtot = 1518;
    locked(&IN_1440P60);
    rd_dbg_slow = 0;
    for (i = 0; i < 11; i++) (void)vsync_late(340);
    CHECK(rd_dbg_slow <= 2u && rd_htot == 2750u);
    match_vtot = cur_vtot; rd_dbg_slow = 0;                 /* the timing is the one of the match: there it is the host */
    for (i = 0; i < 11; i++) (void)vsync_late(340);
    CHECK(rd_dbg_slow == 22u && rd_htot == 2750u);
    rd_dbg_slow = 0;
    /* 60 -> 50 Hz: each frame ends 3 ms early */
    defaults(&M_1440P60); match_n = 1; match_in.low = MATCH_60; vid_dbg_frc_big = 1; vid_top = 6; match_vtot = 1486 + 1338;
    locked(&IN_1440P60);
    for (i = 0; i < 40; i++) CHECK(vsync_late(-280) == 1481u + 280u);
    CHECK(gl_dbg_slips <= 1u && !gl_leave_60);
    /* the timing of the match again. By rounding they can be one line apart for good */
    for (match_vtot = cur_vtot - 1u; match_vtot <= cur_vtot + 1u; match_vtot++) {
        gl_dbg_slips = 0;
        for (i = 0; i < 11; i++) (void)vsync_late(-280);
        CHECK(gl_dbg_slips == 11u && !gl_leave_60);
    }
}

/* The source changes its rate, and gl_p follows 0.2 to 0.3 s later. Until then every input event is off, and the output
 * with it, but that is not the host's fault: the stream has to keep its rate. Here both run on a common time axis */
typedef struct { double in_ms, out_ms; } rate_t;
static void run_rates(rate_t *r, double period_ms, unsigned ms, double jitter_ms) {
    static unsigned n;
    double t, end;
    for (t = r->in_ms < r->out_ms ? r->in_ms : r->out_ms, end = t + ms; t < end && !gl_leave_60; t += 0.125) {
        usb_uframe = (uint16_t)(t * 8.0) & 0x3FFFu;
        if (t >= r->in_ms) {
            xreg[HDMI_PDEC_ISTS + 2u] = 0x04u;
            r->in_ms += period_ms + ((n++ & 1u) ? jitter_ms : -jitter_ms);
        } else {
            xreg[HDMI_PDEC_ISTS + 2u] = 0u;
        }
        if (t >= r->out_ms) xreg[REG_TG_LATCH_ADDR] = 0u;
        video_genlock_poll();
        if (t >= r->out_ms) r->out_ms += VTOT * out_line() / 512.0;
    }
}
static void test_input_rate_change(void) {
    static const double rates[] = { 1000.0 / 50.0, 1000.0 / 57.0, 1000.0 / 30.0, 1000.0 / 24.0, 1000.0 / 75.0 };
    unsigned i;
    rate_t r;
    for (i = 0; i < 4u * sizeof(rates) / sizeof(rates[0]); i++) {
        defaults(&M_1440P60); match_n = 1; match_gl = 1; match_in.low = MATCH_60; vid_dbg_frc_big = 1; vid_top = 6;
        locked(&IN_1440P60);
        video_streaming = 1; gl_dbg_state = 0;
        r.in_ms = 1000.0; r.out_ms = 1005.0 + (i & 3u) * 4.0;
        run_rates(&r, gl_p / 512.0, 500, 0.1);
        CHECK(gl_dbg_state == 2u && !gl_dbg_slips);
        run_rates(&r, rates[i >> 2], 400, 0.1);             /* gl_p stays */
        CHECK(!gl_leave_60);
        run_rates(&r, gl_p / 512.0, 400, 0.1);              /* back again */
        CHECK(!gl_leave_60 && gl_dbg_state == 2u);
        /* a steady input leaves the counts alone, also after 0.24 ms of jitter; one event that is 0.7 ms off doesn't */
        gl_dbg_slips = 9; rd_dbg_slow = 9; gl_dbg_behind = 9; gl_cnt = 1;
        run_rates(&r, gl_p / 512.0, 150, 0.12);
        CHECK(gl_dbg_slips == 9u && rd_dbg_slow == 9u);
        r.in_ms += 0.7;
        run_rates(&r, gl_p / 512.0, 40, 0.0);
        CHECK(gl_dbg_slips <= 1u && !rd_dbg_slow);
        video_streaming = 0;
        video_genlock_poll();
    }
}

/* --- gl_cadence(): m output frames in m + 1 input periods --- */

/* 60 Hz -> 50 fps: five output frames in six input periods, so the phase grows by a fifth of an input period per
 * frame. Each fifth has its own target, and the nearest one counts */
static void test_cadence(void) {
    int16_t slot;
    unsigned k;
    defaults(&M_1080P60); match_n = 1; match_cad = 5;
    cur_vtot = 1336;                                        /* 49.96 fps */
    locked(&IN_1080P60);
    slot = (int16_t)(gl_p / 5u);
    CHECK(gl_slot == 1706u);
    for (k = 0; k < 5; k++) {
        /* on the target of slot k, and 12 lines to each side of it */
        CHECK(vsync(gl_dbg_tgt + (int16_t)k * slot) == 1336u && gl_dbg_err == 0);
        CHECK(vsync(gl_dbg_tgt + (int16_t)k * slot + 3 * (int16_t)gl_line4) == 1336u - 6u);
        CHECK(vsync(gl_dbg_tgt + (int16_t)k * slot - 3 * (int16_t)gl_line4) == 1336u + 6u);
        /* up to half a slot away it is still this one */
        rd_state = 0;
        (void)vsync(gl_dbg_tgt + (int16_t)k * slot + slot / 2 - 10);
        CHECK(gl_dbg_err == slot / 2 - 10);
        (void)vsync(gl_dbg_tgt + (int16_t)k * slot - slot / 2 + 10);
        /* (before the first target that is the end of the period before: five slots are 3 units short of it) */
        CHECK(gl_dbg_err >= -(slot / 2 - 10) && gl_dbg_err <= -(slot / 2 - 10) + (k ? 0 : 3));
    }
    /* The input frame that starts during the last slot's read is not shown: it is kept out of the buffer (rd_hold).
     * That is set up one frame before, in the slot before the last, for the input VSYNC after the next */
    rd_state = 0;
    (void)vsync(gl_dbg_tgt);              CHECK(rd_state == 0u);
    (void)vsync(gl_dbg_tgt + slot);       CHECK(rd_state == 0u);
    (void)vsync(gl_dbg_tgt + 2 * slot);   CHECK(rd_state == 0u);
    (void)vsync(gl_dbg_tgt + 3 * slot);
    CHECK(rd_state == 6u && rd_left == 0u && rd_t1 == (uint16_t)(20000u + 2u * gl_p));
    /* in the last slot itself nothing changes then */
    rd_state = 7; rd_t1 = 1;
    (void)vsync(gl_dbg_tgt + 4 * slot);
    CHECK(rd_state == 7u && rd_t1 == 1u);
    /* but if a late output skipped that slot, there is still the time to the next input VSYNC */
    rd_state = 0;
    (void)vsync(gl_dbg_tgt + 4 * slot);
    CHECK(rd_state == 6u && rd_left == 0u && rd_t1 == (uint16_t)(20000u + gl_p));
    /* a target more than half a slot after the input VSYNC (the letterbox): an output VSYNC right at the start of
     * the period is in the last slot of the period before */
    defaults(&M_1080P60); match_n = 1; match_cad = 5; cur_vtot = 1336; g_disp_h = 810;
    locked(&IN_2560X1080P60);
    CHECK(gl_dbg_tgt > slot / 2 + 200);
    (void)vsync(100);
    CHECK(gl_dbg_err == 100 - (gl_dbg_tgt + 4 * slot - (int16_t)gl_p));
    CHECK(rd_state == 6u && rd_t1 == (uint16_t)(20000u + gl_p));
    rd_state = 0;
}

/* --- rd_start(), rd_hold(): input frames kept out of the one buffer --- */

#define FROZEN (REG_FRC_MODE & 0x08u)                        /* nothing new gets into the buffer */
/* An output VSYNC of a GL_BIG stream at `now`, `phase` after the input VSYNC */
static void read_starts(uint16_t now, int16_t phase) {
    gl_now = now; gl_e = phase;
    rd_start();
}
static void pass(uint16_t now) { gl_now = now; rd_poll(); }

/* A read of every n-th input frame that takes longer than an input period: the frame that starts next would
 * overtake it, so it and the other ones that aren't shown are kept out, from 2 ms after N has started (the bit
 * takes effect at an input VSYNC) to 2 ms after the last of them has */
static void test_hold(void) {
    const uint16_t t = 10000u;
    defaults_big(&M_1440P30_OF_60); locked(&IN_1440P60);
    rd_dbg_ok = 0;                                          /* tearfree: one speed */
    CHECK(gl_p == 8540u);
    read_starts(t, 300);                                    /* N started 300 before */
    CHECK(rd_state == 6u && rd_left == 0u && rd_t1 == t - 300u + 8540u);
    pass(t + 600u);        CHECK(rd_state == 6u && !FROZEN);   /* 900 after it: too early */
    pass(t + 724u);        CHECK(rd_state == 7u && FROZEN);
    pass(t + 8240u);       CHECK(rd_state == 7u && FROZEN);    /* N + 1 starts */
    pass(t + 8240u + 1023u); CHECK(rd_state == 7u && FROZEN);
    pass(t + 8240u + 1024u); CHECK(rd_state == 0u && !FROZEN); /* N + 2 gets in */
    /* every third input frame: one more period */
    match_n = 3;
    read_starts(t, 300);
    CHECK(rd_state == 6u && rd_left == 1u);
    pass(t + 800u);        CHECK(rd_state == 7u && FROZEN);
    pass(t + 8240u + 1024u); CHECK(rd_state == 7u && FROZEN && rd_left == 0u);
    pass(t + 8240u + 8540u + 1023u); CHECK(rd_state == 7u && FROZEN);
    pass(t + 8240u + 8540u + 1024u); CHECK(rd_state == 0u && !FROZEN);
    match_n = 2;
    /* a bit early, less than 1 ms before an input VSYNC: that frame can't be kept out any more, so it is N */
    read_starts(t, 8540 - 500);
    CHECK(rd_state == 6u && rd_t1 == t + 500u + 8540u);
    pass(t + 500u + 1023u); CHECK(rd_state == 6u && !FROZEN);
    pass(t + 500u + 1024u); CHECK(rd_state == 7u && FROZEN);
    REG_FRC_MODE = 0; rd_state = 0;
    /* a main loop pass so long that N + 1 is less than 1 ms away: too late, this frame goes without */
    read_starts(t, 300);
    pass(t + 8240u - 511u);
    CHECK(rd_state == 0u && !FROZEN);
    /* the buffer is held since before this VSYNC (the switch to 30 fps): this read shows the frame that is
     * there, whatever its phase, and the input gets in again 2 ms after its next VSYNC */
    REG_FRC_MODE = 0x08; rd_state = 7; rd_t1 = t + 30000u;
    read_starts(t, 6000);
    CHECK(rd_state == 7u && FROZEN && rd_left == 0u);
    pass(t + 2540u + 1023u); CHECK(rd_state == 7u && FROZEN);
    pass(t + 2540u + 1024u); CHECK(rd_state == 0u && !FROZEN);
    /* with two speeds allowed, a read that starts in the first quarter of N is timed for them instead */
    rd_dbg_ok = 3;
    read_starts(t, 2134);  CHECK(rd_state == 1u && rd_t0 == t);
    rd_state = 0;                                           /* as the main loop leaves it at an output VSYNC */
    read_starts(t, 2135);  CHECK(rd_state == 6u);
    rd_state = 0;
    /* every input frame is shown: nothing to keep out */
    match_n = 1; rd_dbg_ok = 0;
    read_starts(t, 300);   CHECK(rd_state == 0u);
    /* the other bits of the FRC's register are not touched */
    match_n = 2; REG_FRC_MODE = 0xA5;
    read_starts(t, 300);
    pass(t + 800u);        CHECK(REG_FRC_MODE == 0xADu);
    pass(t + 8240u + 1024u); CHECK(REG_FRC_MODE == 0xA5u);
    REG_FRC_MODE = 0;
}

/* --- video_leave_60(): from 60 to 30 fps in a running stream --- */

/* gl_on_output() has made the frame 4095 lines long. Once its USB frame has ended (0xF1AC steps, no read takes
 * less than 8 ms), the buffer is held, the 30 fps timing is set and the frame is ended: with a vtot that the line
 * counter can't have passed yet, or the output would stop */
static void test_leave_60(void) {
    const uint16_t t = 10000u;
    double lines;
    defaults(&M_1440P60); match_n = 1; match_in.low = MATCH_60; vid_dbg_frc_big = 1; vid_top = 6;
    locked(&IN_1440P60);
    gl_leave_60 = 1; gl_t_out = t; big_60_off = 0; new_framerate = 0; rd_htot = 2750; VTOT = 4095;
    xreg[0xF1AC] = 7;
    gl_now = t + 4000u; video_leave_60();                   /* 7.8 ms: still being read */
    xreg[0xF1AC] = 8;                                       /* the frame before this one ends */
    gl_now = t + 4095u; video_leave_60();
    CHECK(gl_leave_60 == 1u && !big_60_off && !new_framerate && !FROZEN && VTOT == 4095u);
    gl_now = t + 4096u; video_leave_60();                   /* the same USB frame */
    gl_now = t + 8000u; video_leave_60();
    CHECK(gl_leave_60 == 1u && !big_60_off && !new_framerate && !FROZEN && VTOT == 4095u);
    xreg[0xF1AC] = 9;                                       /* it has ended, 16.8 ms after the VSYNC */
    gl_now = t + 8600u; usb_uframe = (uint16_t)((t + 8600u + 64u) >> 6);    /* and the new timing took 125 us */
    gl_first = 0; xreg[REG_TG_LATCH_ADDR] = 0;
    xreg[HDMI_PDEC_ISTS + 2u] = 0x04u; xreg[HDMI_PDEC_ICLR + 2u] = 0;
    video_leave_60();
    CHECK(xreg[HDMI_PDEC_ICLR + 2u] == 0x04u);              /* an input VSYNC in between: nobody knows when */
    xreg[HDMI_PDEC_ISTS + 2u] = 0;
    CHECK(gl_leave_60 == 0u && big_60_off == 1u && new_framerate == 1u);
    CHECK(FROZEN && rd_state == 7u && rd_left == 0u && rd_t1 == t + 8600u + 2u * 8540u);
    CHECK(gl_first);                                        /* the next frame's phase is whatever it is */
    CHECK(rd_htot == 3400u);                                /* the 30 fps read: the lines of a slow host */
    lines = (double)(gl_now - t) / out_line();
    CHECK(gl_now == (uint16_t)(usb_uframe << 6) && gl_now > t + 8600u && xreg[REG_TG_LATCH_ADDR] == 1u);
    CHECK(VTOT >= lines + 8.0 && VTOT < lines * 1.06 + 9.0);    /* the firmware counts with short lines */
    /* the arithmetic, with a line of exactly 4 time units (htot 1875 at 240 MHz): the lines since the VSYNC and 8.
     * And a host that stalled the read for a while: 30 ms after the VSYNC it is still counted */
    cur_htot = 1875; gl_period();
    CHECK(gl_line4 == 16u);
    gl_leave_60 = 1; gl_t_out = t; VTOT = 0;
    xreg[0xF1AC] = 9;
    gl_now = t + 100u; video_leave_60();
    xreg[0xF1AC] = 10;
    gl_now = t + 15360u - 64u; usb_uframe = (uint16_t)((t + 15360u) >> 6);
    video_leave_60();
    CHECK(gl_leave_60 == 0u && VTOT == (uint16_t)(((usb_uframe << 6) - t) / 4u + 8u) && VTOT > 3800u && VTOT < 3850u);
    cur_htot = M_1440P60.htot; gl_period();
    /* a host that stopped reading: after 40 ms the time isn't good for that any more, and the frame keeps
     * its 4095 lines */
    gl_leave_60 = 1; gl_t_out = t; big_60_off = 0; VTOT = 0; rd_htot = 3400;
    xreg[0xF1AC] = 9;
    gl_now = t + 100u; video_leave_60();
    xreg[0xF1AC] = 10;
    gl_now = t + 20481u; usb_uframe = (uint16_t)((t + 20481u) >> 6);
    video_leave_60();
    CHECK(gl_leave_60 == 0u && big_60_off == 1u && VTOT == 4095u && rd_htot == 3400u);
    rd_state = 0; REG_FRC_MODE = 0; big_60_off = 0;
}

/* --- the latency setting --- */

/* tearfree, low and extreme. Extreme is low, and only it switches the other options on */
static void test_latency_values(void) {
    video_streaming = 0;                                    /* else it waits for the next output VSYNC */
    video_set_latency(VID_LAT_LOW);
    CHECK(frc_low_latency == 1u && !lat_extreme && video_get_latency() == VID_LAT_LOW);
    video_set_latency(VID_LAT_EXTREME);
    CHECK(frc_low_latency == 1u && lat_extreme == 1u && video_get_latency() == VID_LAT_EXTREME);
    CHECK(video_get_low_latency() == 1u);
    video_set_latency(VID_LAT_LOW);
    CHECK(frc_low_latency == 1u && !lat_extreme && video_get_latency() == VID_LAT_LOW);
    video_set_latency(VID_LAT_EXTREME);
    frc_applied = 0;
    video_set_latency(VID_LAT_TEARFREE);
    CHECK(frc_low_latency == 0u && !lat_extreme && video_get_latency() == VID_LAT_TEARFREE && frc_applied == 1u);
    /* While 2560x1440 at 30 fps runs with the genlock, the buffers change at the next output VSYNC, between two
     * frames. Until then the setting reads as what was asked for */
    defaults_big(&M_1440P30_OF_60);
    vid_dbg_big_div = 3; vid_dbg_big_htot = 2636;
    video_streaming = 1; gl_dbg_state = 2; frc_applied = 0;
    video_set_latency(VID_LAT_TEARFREE);
    CHECK(frc_low_latency == 1u && !frc_applied);
    CHECK(video_get_low_latency() == 0u && video_get_latency() == VID_LAT_TEARFREE);
    video_set_latency(VID_LAT_EXTREME);
    CHECK(!frc_applied && video_get_low_latency() == 1u && video_get_latency() == VID_LAT_EXTREME);
    /* Without the genlock there is no VSYNC to wait for */
    gl_dbg_state = 0; low_next = 0;
    video_set_latency(VID_LAT_TEARFREE);
    CHECK(frc_low_latency == 0u && frc_applied == 1u && !low_next);
    video_streaming = 0; gl_dbg_state = 0; low_next = 0;
}

/* The first-copy setting: off stops the search at once, on lets the genlock's next look at the timing start it */
static void test_first_copy_setting(void) {
    defaults(&M_1080P30_OF_60); in = &IN_1080P60;
    gl_setup();
    CHECK(par_dbg_ok == 1u);
    video_set_first_copy(0);
    CHECK(!par_dbg_on && !par_dbg_ok);
    gl_setup();
    CHECK(!par_dbg_ok);
    video_set_first_copy(2);
    CHECK(par_dbg_on == 1u && !par_dbg_ok);
    gl_setup();
    CHECK(par_dbg_ok == 1u);
}

/* --- the first-copy search: results (par_eval), the slide and when a search frame starts (par_step) --- */

/* A search frame's line has been compared: with the next frame (adj: equal if the two are a pair, so the stream
 * shows second copies) and with the frame before it (mot: the picture moves) */
static void search_result(uint16_t adj, uint16_t mot) {
    par_trip = 1; par_dbg_adj = adj; par_dbg_mot = mot;
    par_eval();
}
static void search_counts_reset(void) {
    par_dbg_still = 0; par_dbg_second = 0; par_dbg_other = 0; par_dbg_slides = 0; par_dbg_wrong = 0;
}

/* A still picture says nothing. A moving one whose search frame equals the next frame is a second copy, and the
 * fifth of those in a row (film gives at most three) slides the read one input period earlier. 60 fps content
 * differs by a quarter of the motion or more, a first copy by all of it: nothing to do */
static void test_search_results(void) {
    unsigned i;
    defaults(&M_1080P30_OF_60); in = &IN_1080P60;
    par_reset();
    gl_setup();
    CHECK(par_dbg_ok == 1u && par_dbg_min == 96u && par_dbg_need == 5u);
    search_counts_reset();
    search_result(0, 95);
    CHECK(par_dbg_still == 1u && !par_dbg_second && !par_dbg_other && !par_slide);
    for (i = 1; i <= 4; i++) {
        search_result(0, 1000);
        CHECK(par_dbg_second == i && par_dbg_wrong == i && !par_slide && !par_dbg_slides);
    }
    search_result(0, 96);                                   /* the least that counts as motion */
    CHECK(par_dbg_second == 5u && par_dbg_slides == 1u && par_dbg_still == 1u && !par_dbg_other);
    /* one input period, in output lines */
    CHECK(near(par_slide * out_line(), gl_p, gl_p / 100.0));
    par_slide = 0;
    /* film (A A A B B): three, then a first copy. They have to be in a row */
    search_counts_reset();
    for (i = 0; i < 3; i++) search_result(0, 1000);
    search_result(1000, 1000);
    CHECK(par_dbg_second == 3u && par_dbg_other == 1u && par_dbg_wrong == 0u);
    for (i = 0; i < 4; i++) search_result(0, 1000);
    CHECK(par_dbg_second == 7u && !par_slide && !par_dbg_slides);
    /* 60 fps content: one frame step against four */
    search_counts_reset();
    for (i = 0; i < 8; i++) search_result(250, 1000);
    CHECK(par_dbg_other == 8u && !par_dbg_second && !par_slide);
    /* two output frames in a row (no search frame) are no result at all */
    par_trip = 0; par_dbg_adj = 0; par_dbg_mot = 1000;
    par_eval();
    CHECK(par_dbg_other == 8u && !par_dbg_second && !par_dbg_still);
    /* where the line is: up to a sixteenth of the motion and the noise of a source is a second copy, one more is not */
    search_counts_reset();
    search_result(102, 1000);
    CHECK(par_dbg_second == 1u && !par_dbg_other);
    search_result(103, 1000);
    CHECK(par_dbg_second == 1u && par_dbg_other == 1u && !par_slide);
    /* with little motion the noise could be 60 fps content (a quarter of 319 is 79, of 160 it is 40): no result */
    search_counts_reset();
    search_result(60, 320);
    CHECK(par_dbg_second == 1u && !par_dbg_still);
    search_counts_reset();
    search_result(59, 319); search_result(20, 319); search_result(40, 160);
    CHECK(par_dbg_still == 3u && !par_dbg_second && !par_dbg_other);
    search_result(19, 319); search_result(60, 319);
    CHECK(par_dbg_still == 3u && par_dbg_second == 1u && par_dbg_other == 1u);
    /* 2560x1440: the same period in its longer lines */
    defaults_big(&M_1440P30_OF_60); in = &IN_1440P60;
    par_reset();
    gl_setup();
    CHECK(par_dbg_ok == 1u);
    search_counts_reset();
    for (i = 0; i < 5; i++) search_result(0, 1000);
    CHECK(par_dbg_slides == 1u && near(par_slide * out_line(), gl_p, gl_p / 100.0));
    par_reset(); rd_dbg_ok = 0;
}

/* Two output frames in a row have been compared */
static void frames_differ_by(uint16_t sad) {
    par_trip = 0; par_dbg_mot = sad;
    par_eval();
}
static void moving_frames(unsigned n) { while (n--) frames_differ_by(1000); }

/* A 30 fps game, unlike film, moves for more than PAR_QUIET compared frames without a repeat. From then on one
 * second copy is enough after a picture that was held too long, two without that sign */
static void test_search_game(void) {
    unsigned noise, i;
    defaults(&M_1080P30_OF_60); in = &IN_1080P60;
    for (noise = 0; noise <= 40u; noise += 40u) {           /* the source may change a repeated picture a bit */
        par_reset(); gl_setup(); search_counts_reset();
        moving_frames(11);
        CHECK(!par_rep);
        frames_differ_by((uint16_t)noise);
        CHECK(par_rep == 1u && !par_slide);
        par_dbg_hints = 0; par_soon = 0;
        par_next_frame(0);
        CHECK(par_soon && par_dbg_hints == 1u);
        search_result((uint16_t)noise, 1000);
        CHECK(par_dbg_slides == 1u && par_slide);
        par_slide = 0;
        /* that was for this hint only */
        search_result(0, 1000);
        CHECK(par_dbg_slides == 1u && par_dbg_wrong == 1u);
    }
    /* it counts at once, also soon after another one */
    par_reset(); gl_setup();
    par_hold = 200; par_hold_len = 240;
    moving_frames(11); frames_differ_by(0);
    par_next_frame(0);
    CHECK(par_soon && !par_rep);
    /* a first copy after the hint (the picture was held for four refreshes): nothing to do, and film's count again */
    search_counts_reset();
    search_result(1000, 1000);
    CHECK(!par_slide && par_need == 5u);
    /* no hint: two */
    par_reset(); gl_setup(); search_counts_reset();
    moving_frames(11);
    search_result(0, 1000);
    CHECK(!par_slide);
    search_result(0, 1000);
    CHECK(par_dbg_slides == 1u && par_slide);
    /* one moving frame too few: could be film */
    par_reset(); gl_setup(); search_counts_reset();
    moving_frames(10); frames_differ_by(0);
    par_next_frame(0);
    search_result(0, 1000);
    CHECK(par_dbg_second == 1u && !par_slide);
    /* hitches in a group: three count, however close. Film after a game gets no more than those either */
    par_reset(); gl_setup(); search_counts_reset();
    moving_frames(11);
    for (i = 1; i <= 6u; i++) {
        frames_differ_by(0);
        par_next_frame(0);
        search_result(0, 1000);
        CHECK(par_dbg_slides == (i <= 3u ? i : 3u));
        par_slide = 0;
        search_result(1000, 1000);
        moving_frames(4);
    }
    moving_frames(7);
    CHECK(par_trust == 3u);
    par_reset();
}

/* Film in 60 Hz: 24 fps repeats every 5th output frame, 25 fps every 6th. Search frames, `gap` output frames apart, hide the
 * comparisons of two frames each. Whatever they hide, it must never look like a game */
static void test_search_film(void) {
    static const uint8_t gaps[] = { 4, 8, 16, 32, 64, 128 };        /* par_dbg_fast, par_dbg_ival */
    unsigned period, g, shift, n;
    defaults(&M_1080P30_OF_60); in = &IN_1080P60;
    for (period = 5; period <= 6u; period++) {
        for (g = 0; g < sizeof(gaps); g++) {
            for (shift = 0; shift < period * gaps[g]; shift++) {
                par_reset(); gl_setup();
                for (n = shift; n < shift + 600u; n++) {
                    if ((n + shift / period) % gaps[g] < 2u) continue;
                    frames_differ_by((n % period) ? 1000 : 0);
                    CHECK(!par_trust && par_need == 5u);
                }
            }
        }
    }
    par_reset();
}

/* The slide takes all the blanking a frame can lose, whatever the phase says meanwhile: one frame up to 1080p
 * (with the two frames without corrections of a jump after it), about 14 at 2560x1440 */
static void test_slide(void) {
    unsigned i, frames = 0, lines = 0;
    uint16_t vt;
    defaults(&M_1080P30_OF_60); locked(&IN_1080P60);
    par_setup();
    CHECK(par_dbg_ok == 1u);
    for (i = 0; i < 5; i++) search_result(0, 1000);
    CHECK(par_slide == 1113u);
    CHECK(vsync_late(-40) == 2226u - 1113u && !par_slide);
    CHECK(vsync_late(40) == 2226u && vsync_late(40) == 2226u);
    CHECK(vsync_late(40) == 2226u - 20u);                   /* and the steps go on */
    defaults_big(&M_1440P30_OF_60); locked(&IN_1440P60);
    par_setup();
    CHECK(par_dbg_ok == 1u && gl_room() == 55);
    for (i = 0; i < 5; i++) search_result(0, 1000);
    CHECK(par_slide == 760u);
    while (par_slide) {
        CHECK(rd_state == 0u);                              /* read at the base clock, nothing kept out */
        vt = vsync_late(40);
        CHECK(vt <= 1519u && vt >= 1519u - 55u && frames < 100u);
        lines += 1519u - vt;
        frames++;
    }
    CHECK(lines == 760u && frames == 14u);
    par_reset(); rd_state = 0; rd_dbg_ok = 0; REG_FRC_MODE = 0;
}

/* Output frames of a moving picture until the next search frame starts */
static unsigned frames_to_search(void) {
    unsigned n = 0;
    uint8_t before = par_dbg_probes;
    while (par_dbg_probes == before && n < 1000u) {
        CHECK(par_step(1) == 0);
        n++;
    }
    CHECK(n < 1000u && rd_state == 4u && par_cls[par_i] == PAR_PROBE);
    rd_state = 0; par_cls[par_i] = PAR_NONE;
    return n;
}

/* A search frame starts 4 frames after the last one while there is a reason, else after the interval, and never a
 * multiple of 5 frames after it: film repeats every 5 output frames, so every one would see the same place of
 * the cycle. Never while the picture stands still, but with the first frame that moves again */
static void test_search_spacing(void) {
    unsigned i;
    uint8_t before;
    defaults(&M_1080P30_OF_60); in = &IN_1080P60;
    par_reset();
    gl_setup();
    CHECK(par_dbg_ok == 1u && par_dbg_fast == 4u);
    par_last = 1000;                                        /* the last two frames differed */
    CHECK(frames_to_search() == 4u);                        /* a start is a reason */
    CHECK(frames_to_search() == 4u);
    par_dbg_fast = 5;
    CHECK(frames_to_search() == 6u);
    par_dbg_fast = 4;
    par_soon = 0;
    par_dbg_ival = 16; CHECK(frames_to_search() == 16u);
    par_dbg_ival = 10; CHECK(frames_to_search() == 11u);
    par_dbg_ival = 20; CHECK(frames_to_search() == 21u);
    par_dbg_ival = 64; CHECK(frames_to_search() == 64u);
    /* frames that the genlock doesn't offer (settling, a jump, a read in one speed) don't start one */
    before = par_dbg_probes;
    for (i = 0; i < 100; i++) CHECK(par_step(0) == 0);
    CHECK(par_dbg_probes == before);
    CHECK(frames_to_search() == 1u);
    /* a still picture, for longer than the count goes */
    par_last = 0;
    for (i = 0; i < 600; i++) CHECK(par_step(1) == 0);
    CHECK(par_dbg_probes == (uint8_t)(before + 1u) && rd_state == 0u);
    par_last = 1000;
    CHECK(frames_to_search() == 1u);
    par_reset();
}

/* --- rd_freeze(), rd_go_fast(), rd_go_back(): the read in two speeds --- */

#define HTOT XREG16(REG_TG_HTOT)
/* 2560x1440 at 30 fps from a 1440p60 input, read at 120 MHz (21.97 us a line), the second part at 240 MHz with
 * htot 3350 (13.96 us). The output VSYNC is at t, 300 after the input's */
#define BASE_LINE (2636.0 * 4.0 / 480.0)
#define FAST_LINE (3350.0 * 2.0 / 480.0)
static void two_speed_frame(uint16_t t) {
    defaults_big(&M_1440P30_OF_60); locked(&IN_1440P60);
    CHECK(rd_dbg_ok == 3u && gl_p == 8540u);
    rd_dbg_now = 1; rd_htot = 3350; rd_vt = 1519; rd_fast = 0;
    xreg[0xF006] = 3; HTOT = 2636; VTOT = 1519; xreg[0xF1AC] = 40;
    read_starts(t, 300);
    CHECK(rd_state == 1u && !FROZEN);
}
/* a pass at a whole microframe, for the parts that read the time themselves */
static void pass_uf(uint16_t uf) { usb_uframe = uf; pass((uint16_t)(uf << 6)); }

static void test_two_speed_read(void) {
    const uint16_t t = 160u << 6, n1 = t + 8240u;           /* n1: N is complete, N + 1 starts */
    const double left = 1460.0 * UNITS(BASE_LINE) - 8240.0; /* what the read (20 blank lines, the picture) still takes */
    double gained, spare;
    uint16_t uf;
    two_speed_frame(t);
    rd_dbg_frames = 0; rd_dbg_forced = 0;
    /* 4 ms after the VSYNC, well inside N: N + 1 will be kept out. Nothing else changes yet */
    pass(t + 2000u); CHECK(rd_state == 1u && !FROZEN);
    pass(t + 2100u); CHECK(rd_state == 2u && FROZEN);
    pass(n1 - 1u);   CHECK(rd_state == 2u && xreg[0xF006] == 3u && HTOT == 2636u && VTOT == 1519u);
    /* N is complete: 240 MHz and the longer lines. The frame gets the lines the fast clock counts on top in up to
     * 16 ms, and about 10 ms more of them: if the switch back comes late, the output VSYNC waits */
    xreg[REG_TG_LATCH_ADDR] = 0;
    pass(n1);
    CHECK(rd_state == 3u && FROZEN && xreg[0xF006] == 1u && HTOT == 3350u && rd_dbg_frames == 1u);
    CHECK(xreg[REG_TG_LATCH_ADDR] == 1u);
    gained = 16000.0 / FAST_LINE - 16000.0 / BASE_LINE;
    spare = (VTOT - 1519.0 - gained) * FAST_LINE;
    CHECK(spare > 9000.0 && spare < 11000.0);
    /* N + 1 has started, and is being skipped: 2 ms later the next one may get in again */
    pass(n1 + 1000u); CHECK(rd_state == 3u && FROZEN);
    pass(n1 + 1100u); CHECK(rd_state == 3u && !FROZEN);
    /* the rest takes 13.96 / 21.97 of its time now. Not over yet: it stays fast, whatever the USB side says */
    xreg[0xF1AC] = 41;
    pass(n1 + (uint16_t)(left * FAST_LINE / BASE_LINE) - 100u);
    CHECK(rd_state == 3u && xreg[0xF006] == 1u && HTOT == 3350u);
    /* over, and 0.25 ms: with the end of the USB frame the clock goes back, in one long line (26 lines), and the
     * frame gets what the fast clock has counted on top, so that its period stays */
    uf = (uint16_t)((n1 + (uint16_t)(left * FAST_LINE / BASE_LINE) + 128u) >> 6) + 2u;
    xreg[REG_TG_LATCH_ADDR] = 0;
    pass_uf(uf);
    CHECK(rd_state == 0u && !FROZEN && xreg[0xF006] == 3u && HTOT == 2636u && xreg[REG_TG_LATCH_ADDR] == 1u);
    gained = ((uf << 6) - n1) * (1.0 / UNITS(FAST_LINE) - 1.0 / UNITS(BASE_LINE));
    CHECK(near(VTOT, 1519.0 + gained - 65536.0 / 2636.0, 2.5) && !rd_dbg_forced);

    /* A host that stalled the read: the USB frame hasn't ended. It stays fast until 2 ms before N + 2 starts,
     * when the clock has to be back: an ordinary line then */
    two_speed_frame(t);
    pass(t + 2100u);
    pass(n1);
    CHECK(rd_state == 3u && xreg[0xF006] == 1u);
    pass_uf(uf);
    CHECK(rd_state == 3u && xreg[0xF006] == 1u && HTOT == 3350u);
    pass_uf((uint16_t)((n1 + 8540u - 1024u) >> 6));         /* 2.02 ms before */
    CHECK(rd_state == 3u && xreg[0xF006] == 1u);
    uf = (uint16_t)((n1 + 8540u - 1024u) >> 6) + 1u;
    pass_uf(uf);
    CHECK(rd_state == 0u && !FROZEN && xreg[0xF006] == 3u && HTOT == 2636u && rd_dbg_forced == 1u);
    gained = ((uf << 6) - n1) * (1.0 / UNITS(FAST_LINE) - 1.0 / UNITS(BASE_LINE));
    CHECK(near(VTOT, 1519.0 + gained, 2.5));

    /* A main loop pass that ends 1 ms or more after that: the output can be past the end of the frame it should have, so the
     * length from the switch stays, which is longer */
    two_speed_frame(t);
    pass(t + 2100u);
    pass(n1);
    uf = VTOT;
    CHECK(rd_state == 3u && uf > 2000u);
    pass_uf((uint16_t)((n1 + 8540u - 1024u + 512u) >> 6) + 2u);
    CHECK(rd_state == 0u && !FROZEN && xreg[0xF006] == 3u && VTOT == uf);

    /* A main loop pass so long that N + 1 is less than 1 ms away: too late to keep it out, so this frame is
     * read at the base clock */
    two_speed_frame(t);
    pass(n1 - 450u);
    CHECK(rd_state == 0u && !FROZEN);
    pass(n1);
    CHECK(xreg[0xF006] == 3u && HTOT == 2636u && VTOT == 1519u);
    /* A stream that has given the faster clock up (rd_check): N + 1 is still kept out, the clock stays */
    two_speed_frame(t);
    rd_dbg_now = 3;
    pass(t + 2100u);
    pass(n1);
    CHECK(rd_state == 3u && FROZEN && xreg[0xF006] == 3u && HTOT == 2636u && VTOT == 1519u);
    pass(n1 + 1100u);
    CHECK(!FROZEN);
    rd_state = 0; rd_dbg_ok = 0; rd_dbg_now = 1; rd_fast = 0;
}

/* --- rd_check(): a host that can't take the fast read --- */

/* Every VSYNC that comes late after a fast read counts 2, one in time takes 1 off. At 24 the stream goes one
 * step slower, for the rest of it: longer lines first (3400, with fast-usb 3100 before that), then the clock.
 * Two time steps (12 lines of the 120 MHz clock, 0.26 ms) are in time, three are late */
static void late_frames(unsigned n, int16_t lines) { while (n--) rd_check(lines); }
static void test_slow_host(void) {
    defaults_big(&M_1440P30_OF_60);
    rd_fast = 1; rd_dbg_slow = 0; rd_htot = 3350; rd_dbg_now = 1;
    late_frames(11, 18);
    CHECK(rd_dbg_slow == 22u && rd_htot == 3350u);
    late_frames(1, 12);
    CHECK(rd_dbg_slow == 21u);
    late_frames(1, -40);
    CHECK(rd_dbg_slow == 20u);
    late_frames(1, 200);
    CHECK(rd_dbg_slow == 22u && rd_htot == 3350u && rd_dbg_now == 1u);
    late_frames(1, 18);
    CHECK(rd_dbg_slow == 0u && rd_htot == 3400u && rd_dbg_now == 1u);
    late_frames(11, 18);
    CHECK(rd_htot == 3400u && rd_dbg_now == 1u);
    late_frames(1, 18);
    CHECK(rd_htot == 3400u && rd_dbg_now == 2u && rd_dbg_slow == 0u);
    late_frames(12, 18);
    CHECK(rd_dbg_now == 3u);
    /* in time never counts below 0 */
    late_frames(5, 0);
    CHECK(rd_dbg_slow == 0u);
    /* a frame that wasn't read fast says nothing about that */
    rd_fast = 0; rd_dbg_now = 1; rd_htot = 3350;
    late_frames(40, 200);
    CHECK(rd_dbg_slow == 0u && rd_htot == 3350u && rd_dbg_now == 1u);
    /* with the fast USB bus clock the lines start at 2750: two steps */
    rd_fast = 1; rd_htot = 2750;
    late_frames(12, 18);
    CHECK(rd_htot == 3100u && rd_dbg_now == 1u);
    late_frames(12, 18);
    CHECK(rd_htot == 3400u && rd_dbg_now == 1u);
    late_frames(12, 18);
    CHECK(rd_htot == 3400u && rd_dbg_now == 2u);
    /* The whole frame at 240 MHz (the SDRAM at 282 MHz), every frame counts, in its shorter lines: the longer lines
     * first, then the whole frame at 160 MHz, both as a new timing at the next output VSYNC */
    defaults_big(&M_1440P30_OF_60);
    cur_f006 = 1; cur_htot = 3350; cur_vtot = 2390; vid_dbg_big_div = 1; vid_dbg_big_htot = 2636;
    rd_fast = 0; rd_dbg_slow = 0; rd_htot = 3350; rd_dbg_now = 1; big_slow = 0; low_next = 0;
    late_frames(12, 24);
    CHECK(rd_dbg_slow == 0u && rd_htot == 3350u);
    late_frames(11, 36);
    CHECK(rd_htot == 3350u && !low_next);
    late_frames(1, 36);
    CHECK(rd_htot == 3400u && low_next == 0x81u && !big_slow && rd_dbg_now == 1u);
    low_next = 0;
    late_frames(12, 36);
    CHECK(rd_htot == 3400u && big_slow == 1u && rd_dbg_now == 2u && low_next == 0x81u);
    low_next = 0; big_slow = 0; rd_dbg_now = 1; rd_htot = 3350; rd_fast = 0; big_div = 0;
}

/* --- video_genlock_poll(): the main loop's part --- */

/* One pass `gap` microframes after the one before, which sees an input VSYNC (an AVI InfoFrame has arrived:
 * 0xEF80 bit 18), an output VSYNC (the timing latch 0xF620 bit 0 has cleared), both or none */
#define IN_VSYNC  1u
#define OUT_VSYNC 2u
#define KEEP_VTOT 4u                         /* the register still has the running frame's length, not 0 */
static uint16_t poll_pass(uint16_t gap, uint8_t events) {
    usb_uframe += gap;
    if (events & IN_VSYNC) { xreg[0xEF82] |= 0x04u; xreg[0xEF8A] = 0; }
    if (events & OUT_VSYNC) { xreg[REG_TG_LATCH_ADDR] &= 0xFEu; if (!(events & KEEP_VTOT)) VTOT = 0; }
    video_genlock_poll();
    if (events & IN_VSYNC) {
        CHECK(xreg[0xEF8A] == 0x04u && hdmi_avi_seen);      /* cleared, and the link watchdog is told */
        xreg[0xEF82] &= 0xFBu;
    }
    if (events & OUT_VSYNC) CHECK(xreg[REG_TG_LATCH_ADDR] & 0x01u);      /* armed for the next one */
    return VTOT;
}
/* A pass every microframe up to `uf`, and that one after `gap` */
static uint16_t poll_to(uint16_t uf, uint16_t gap, uint8_t events) {
    while (usb_uframe != (uint16_t)(uf - gap)) (void)poll_pass(1, 0);
    return poll_pass(gap, events);
}
/* The stream starts at microframe 8 and sees its first input VSYNC at 10 */
static void stream_starts(void) {
    video_streaming = 1; gl_dbg_on = 1; gl_dbg_state = 0; low_next = 0; rd_state = 0; REG_FRC_MODE = 0;
    gl_dbg_late_in = 0; gl_dbg_late_out = 0; gl_dbg_in_ev = 0; gl_dbg_out_ev = 0; gl_dbg_jumps = 0;
    xreg[0xEF82] &= 0xFBu; xreg[REG_TG_LATCH_ADDR] = 0; VTOT = 0; xreg[0xF006] = cur_f006;
    usb_uframe = 8;
    video_genlock_poll();
    CHECK(gl_dbg_state == 1u && VTOT == cur_vtot && xreg[REG_TG_LATCH_ADDR] == 1u);
    (void)poll_to(10, 1, IN_VSYNC);
    CHECK(gl_dbg_state == 2u && gl_dbg_in_ev == 1u);
}
static void stream_stops(void) {
    video_streaming = 0;
    video_genlock_poll();
    CHECK(gl_dbg_state == 0u && rd_state == 0u && !FROZEN);
}
/* Half of what an output VSYNC `phase` after the input's is late, in lines */
static double half_step(uint16_t phase) { return (phase - gl_dbg_tgt) / out_line() / 2.0; }

/* The poll sees an event when its pass runs, so it happened some time since the pass before. After a long pass
 * (a control request) that says too little: an event seen more than 2 microframes after the last pass moves
 * nothing. The output frame then gets the nominal length, and the input's phase stays the older event's */
static void test_poll_late_events(void) {
    uint16_t vt;
    defaults(&M_1080P60); match_n = 1; in = &IN_1080P60; par_dbg_on = 0;
    stream_starts();
    CHECK(gl_dbg_tgt > 250 && gl_dbg_tgt < 300 && gl_dbg_late == 2u);
    /* the first output VSYNC after that: the whole error at once, and two frames to let it take effect */
    (void)poll_to(16, 1, OUT_VSYNC);
    CHECK(gl_dbg_jumps == 1u && gl_dbg_out_ev == 1u);
    CHECK(poll_to(30, 1, OUT_VSYNC) == 1113u && poll_to(40, 1, OUT_VSYNC) == 1113u);
    /* 384 after the input VSYNC, seen 2 microframes after the pass before: half of the ~13 lines */
    (void)poll_to(200, 1, IN_VSYNC);
    vt = poll_to(206, 2, OUT_VSYNC);
    CHECK(vt < 1113u - 5u && near(1113.0 - vt, half_step(384), 1.0) && gl_dbg_corr == 1113 - vt);
    CHECK(!gl_dbg_late_out && !gl_dbg_late_in);
    /* the same seen after 3: no correction */
    (void)poll_to(340, 1, IN_VSYNC);
    vt = poll_to(346, 3, OUT_VSYNC);
    CHECK(vt == 1113u && gl_dbg_corr == 0 && gl_dbg_late_out == 1u && gl_dbg_out_ev == 5u);
    /* the next one counts again */
    (void)poll_to(480, 1, IN_VSYNC);
    vt = poll_to(486, 1, OUT_VSYNC);
    CHECK(near(1113.0 - vt, half_step(384), 1.0) && gl_dbg_late_out == 1u);
    /* an input VSYNC seen after 3: the one from 480 still counts, 140 microframes = one period and 427 ago */
    (void)poll_to(620, 3, IN_VSYNC);
    CHECK(gl_dbg_late_in == 1u && gl_dbg_in_ev == 5u && gl_dbg_state == 2u);
    vt = poll_to(626, 1, OUT_VSYNC);
    CHECK(gl_dbg_err == (int16_t)(146 * 64 - 8533) - gl_dbg_tgt && vt == 1113u - 9u);
    /* seen after 2, it is the new phase */
    (void)poll_to(760, 2, IN_VSYNC);
    vt = poll_to(766, 1, OUT_VSYNC);
    CHECK(gl_dbg_late_in == 1u && gl_dbg_err == 384 - gl_dbg_tgt && near(1113.0 - vt, half_step(384), 1.0));
    /* without events the input's phase goes on by itself, period after period */
    vt = poll_to(766 + 403, 1, OUT_VSYNC);                  /* 3 periods and 577 after the one of 760 */
    CHECK(gl_dbg_err == (int16_t)(409 * 64 - 3 * 8533) - gl_dbg_tgt && vt == 1113u - 9u);
    /* A pass over 64 ms: the 16-bit times have wrapped, so it waits for a new input VSYNC */
    (void)poll_pass(511, 0);
    CHECK(gl_dbg_state == 2u);
    (void)poll_pass(512, 0);
    CHECK(gl_dbg_state == 1u);
    CHECK(poll_pass(1, OUT_VSYNC) == 1113u);
    /* the genlock switched off in a running stream: the nominal frame length once, then nothing */
    (void)poll_pass(1, IN_VSYNC);
    CHECK(gl_dbg_state == 2u);
    gl_dbg_on = 0; VTOT = 0;
    video_genlock_poll();
    CHECK(gl_dbg_state == 0u && VTOT == 1113u);
    VTOT = 0;
    video_genlock_poll();
    CHECK(VTOT == 0u);
    gl_dbg_on = 1;
    stream_stops();
    par_dbg_on = 1;
}

/* A long pass while a long frame runs (the source changes its mode, and the PHY takes ~150 ms): the output can be past the
 * nominal end of the frame, which it would then never meet. So that length stays until a VSYNC is seen in time */
static void test_poll_long_pass(void) {
    unsigned k;
    defaults(&M_1440P60); match_n = 1; match_in.low = MATCH_60; vid_dbg_frc_big = 1; vid_top = 6;
    in = &IN_1440P60; par_dbg_on = 0;
    stream_starts();
    (void)poll_pass(1, IN_VSYNC);
    VTOT = 2488;
    CHECK(poll_pass(1197, OUT_VSYNC | KEEP_VTOT) == 2488u && gl_dbg_corr == 0);
    /* gl_setup() runs next, for 2 to 4 ms. An output VSYNC in that time waits for the pass after it, which sees that it is late */
    xreg[REG_TG_LATCH_ADDR] = 0; usb_uframe++; k = gl_dbg_late_out;
    video_genlock_poll();
    CHECK(!gl_due && xreg[REG_TG_LATCH_ADDR] == 0u);
    CHECK(poll_pass(24, 0) == 1481u && xreg[REG_TG_LATCH_ADDR] == 1u && gl_dbg_late_out == k + 1u && gl_dbg_corr == 0);
    VTOT = 2488;
    CHECK(poll_pass(64, OUT_VSYNC | KEEP_VTOT) == 1481u);   /* 8 ms: at line 715 at most */
    VTOT = 2488;
    CHECK(poll_pass(65, OUT_VSYNC | KEEP_VTOT) == 2488u);
    (void)poll_pass(1, 0);
    VTOT = 1470;                                            /* a shorter one is over before the nominal end */
    CHECK(poll_pass(1197, OUT_VSYNC | KEEP_VTOT) == 1481u);
    stream_stops();
    /* a read in two speeds needs the time of the VSYNC: after 1 ms it is good enough, after 20 it isn't */
    defaults_big(&M_1440P30_OF_60); in = &IN_1440P60; par_dbg_on = 0;
    stream_starts();
    CHECK(rd_dbg_ok);
    (void)poll_pass(1, IN_VSYNC);
    VTOT = 1760;
    CHECK(poll_pass(8, OUT_VSYNC | KEEP_VTOT) == 1519u && rd_state);
    rd_state = 0; REG_FRC_MODE = 0;
    (void)poll_pass(1, 0);
    VTOT = 1760;
    CHECK(poll_pass(160, OUT_VSYNC | KEEP_VTOT) == 1760u && rd_state == RD_HOLD);
    /* ... and from then on it may run again */
    for (k = 0; k < 400 && !rd_dbg_ok; k++) (void)poll_pass(1, k % 133 == 0 ? IN_VSYNC : 0);
    CHECK(rd_dbg_ok && !FROZEN);
    /* a slide goes on with a late VSYNC, by as much as it can take off a frame */
    par_slide = 100; par_room = 30;
    CHECK(poll_pass(8, OUT_VSYNC) == 1519u - 30u && par_slide == 70u && !rd_state);
    par_slide = 0;
    /* the same with a new latency setting at that VSYNC */
    video_set_latency(0);
    VTOT = 3000;
    CHECK(low_next && poll_pass(1197, OUT_VSYNC | KEEP_VTOT) == 3000u && !low_next);
    stream_stops();
    frc_low_latency = 1; par_dbg_on = 1;
}

/* Tearfree with a host that takes longer than an input period for a frame: once the output has lost a whole period the
 * FRC drops frames (gl_behind), and stops that when the lag is made up for. 1080p60: 133.3 microframes per period */
static uint16_t behind_t;
static void output_frames(unsigned n, uint16_t uframes) {
    while (n--) {
        behind_t += uframes;
        (void)poll_to(behind_t, 1, OUT_VSYNC);
    }
}
/* Output frames of that length until the bit changes, at most n */
static unsigned frames_until(uint8_t state, unsigned n, uint16_t uframes) {
    unsigned k = 0;
    while (gl_behind != state && k < n) { output_frames(1, uframes); k++; }
    return k;
}
static void tearfree_60(void) {
    defaults(&M_1080P60); match_n = 1; in = &IN_1080P60; par_dbg_on = 0; frc_low_latency = 0;
    video_genlock_reset();                                  /* as video_stream_start() does */
    stream_starts();
    behind_t = 10; frc_applied = 0;
}
static void test_poll_host_behind(void) {
    unsigned k;
    tearfree_60();
    output_frames(300, 133);
    CHECK(!gl_behind && !gl_dbg_behind && !frc_applied);
    for (k = 0; k < 30; k++) {                              /* a hold-up of 5 ms, 3 times a second, made up for */
        output_frames(1, 173);
        output_frames(10, 129);
        output_frames(9, 133);
    }
    CHECK(!gl_behind && !frc_applied);
    output_frames(100, 133);
    /* 20.4 ms per frame: 29 of 133 microframes lost in each */
    CHECK(frames_until(1, 50, 163) == 5u && frc_applied == 1u);
    output_frames(200, 163);
    CHECK(gl_behind && frc_applied == 1u && gl_dbg_behind == gl_p + gl_p / 4u);
    k = frames_until(0, 2000, 133);                         /* back in time: after seconds, it may come and go */
    CHECK(k > 200u && k < 420u && frc_applied == 2u);
    /* only 1 % too slow: the write laps the read all the same, every ~100 frames */
    k = frames_until(1, 2000, 135);
    CHECK(k > 60u && k < 130u);
    /* the next stream starts without it, also after one that ended like that */
    stream_stops();
    tearfree_60();
    CHECK(!gl_behind && !gl_dbg_behind);
    output_frames(4, 163);
    CHECK(!gl_behind && !frc_applied);
    output_frames(4, 163);
    CHECK(gl_behind && frc_applied == 1u);
    frc_low_latency = 1;                                    /* it reads like that anyway */
    output_frames(1, 163);
    CHECK(!gl_behind && !gl_dbg_behind);
    output_frames(20, 163);
    CHECK(!gl_behind);
    stream_stops();
    /* the lag of a source that changes its mode (one long pass) goes with the first input VSYNC of the new phase */
    tearfree_60();
    output_frames(3, 133);
    (void)poll_pass(400, OUT_VSYNC);
    CHECK(gl_behind);
    (void)poll_pass(60, IN_VSYNC);                          /* late: says nothing */
    for (k = 0; k < 40; k++) (void)poll_pass(1, 0);
    (void)poll_pass(1, IN_VSYNC);
    CHECK(gl_dbg_behind == 0u);
    behind_t = usb_uframe + 20u;
    (void)poll_to(behind_t, 1, OUT_VSYNC);
    CHECK(!gl_behind);
    stream_stops();
    /* a restart of the genlock in a running stream: the time since the last output VSYNC says nothing */
    tearfree_60();
    gl_dbg_state = 0; gl_dbg_behind = 5000; usb_uframe += 400; behind_t = usb_uframe;
    video_genlock_poll();
    CHECK(gl_dbg_behind == 0u);
    output_frames(1, 133);
    CHECK(gl_dbg_behind == 0u);
    stream_stops();
    /* the genlock's own jump at a stream start: one long frame to get behind the input. Not the host's fault */
    tearfree_60();
    behind_t += 40;                                         /* the output starts 5 ms after the input */
    for (k = 0; k < 10 && !gl_settle; k++) output_frames(1, 133);
    CHECK(VTOT > cur_vtot + cur_vtot / 2u);
    output_frames(1, 133 + 93);
    CHECK(gl_dbg_behind < gl_p / 2u);
    output_frames(20, 133);
    CHECK(!gl_dbg_behind && !gl_behind && !frc_applied);
    output_frames(8, 163);                                  /* and then the host counts again */
    CHECK(gl_behind && frc_applied == 1u);
    stream_stops();
    /* every second input frame: the output takes two periods, and drops frames anyway */
    defaults(&M_1080P30_OF_60); in = &IN_1080P60; par_dbg_on = 0; frc_low_latency = 0;
    video_genlock_reset();
    stream_starts();
    behind_t = 10;
    output_frames(20, 267);
    CHECK(!gl_behind && !gl_dbg_behind);
    stream_stops();
    /* over 1080p there is one buffer: nothing to choose */
    defaults(&M_1440P60); match_n = 1; match_in.low = MATCH_60; vid_dbg_frc_big = 1; vid_top = 6;
    in = &IN_1440P60; par_dbg_on = 0; frc_low_latency = 0;
    video_genlock_reset();
    stream_starts();
    behind_t = 10;
    output_frames(10, 163);
    CHECK(!gl_behind && !gl_dbg_behind);
    stream_stops();
    gl_leave_60 = 0; big_60_off = 0;
    par_dbg_on = 1;
}

/* 2560x1440 at 60 fps can't afford to lose corrections: there an output VSYNC counts up to 6 microframes late
 * (with nonstop control requests most are seen after 0.4..0.6 ms). And its count of frames given up goes down
 * by one every 16 frames */
static void test_poll_60(void) {
    uint16_t vt, t;
    unsigned k;
    defaults(&M_1440P60); match_n = 1; match_in.low = MATCH_60; vid_dbg_frc_big = 1; vid_top = 6;
    in = &IN_1440P60; par_dbg_on = 0;
    stream_starts();
    CHECK(gl_dbg_tgt > 350 && gl_dbg_tgt < 400);               /* ~0.74 ms */
    vt = poll_to(18, 1, OUT_VSYNC);                         /* the first one, 512 after it: the whole error */
    CHECK(gl_dbg_jumps == 1u && near(1481.0 - vt, 2.0 * half_step(512), 1.0));
    t = 144;
    (void)poll_to(t, 1, IN_VSYNC);
    vt = poll_to(t + 8, 6, OUT_VSYNC);
    CHECK(vt < 1481u - 4u && near(1481.0 - vt, half_step(512), 1.0) && !gl_dbg_late_out);
    t += 134;
    (void)poll_to(t, 1, IN_VSYNC);
    vt = poll_to(t + 8, 7, OUT_VSYNC);
    CHECK(vt == 1481u && gl_dbg_corr == 0 && gl_dbg_late_out == 1u);
    /* input VSYNCs have no such allowance */
    t += 134;
    (void)poll_to(t, 3, IN_VSYNC);
    CHECK(gl_dbg_late_in == 1u);
    (void)poll_to(t + 6, 1, OUT_VSYNC);
    /* frames given up: 5 so far, and none in the next 32 frames */
    gl_dbg_slips = 5;
    for (k = 0; k < 16; k++) {
        t += 134;
        (void)poll_to(t, 1, IN_VSYNC);
        vt = poll_to(t + 6, 1, OUT_VSYNC);
        CHECK(vt <= 1481u + 1u && vt >= 1481u - 1u);       /* 384 after it: on the target */
    }
    CHECK(gl_dbg_slips == 4u);
    for (k = 0; k < 16; k++) {
        t += 134;
        (void)poll_to(t, 1, IN_VSYNC);
        (void)poll_to(t + 6, 1, OUT_VSYNC);
    }
    CHECK(gl_dbg_slips == 3u && gl_dbg_jumps == 1u);
    gl_dbg_slips = 1;
    for (k = 0; k < 40; k++) {
        t += 134;
        (void)poll_to(t, 1, IN_VSYNC);
        (void)poll_to(t + 6, 1, OUT_VSYNC);
    }
    CHECK(gl_dbg_slips == 0u && gl_dbg_late_out == 1u && !gl_leave_60);
    stream_stops();
    par_dbg_on = 1;
}

/* A cadence up to 1080p (60 Hz -> 50 fps) has the same allowance as 2560x1440 at 60 fps: its output VSYNC
 * counts up to 6 microframes late, where a plain 1080p60 stream gives the correction up after 2 (above) */
static void test_poll_cadence_late(void) {
    uint16_t t;
    defaults(&M_1080P60); match_n = 1; match_cad = 5; cur_vtot = 1336;
    in = &IN_1080P60; par_dbg_on = 0;
    stream_starts();
    CHECK(match_cad == 5u && !vid_dbg_frc_big);
    (void)poll_to(18, 1, OUT_VSYNC);                        /* the first one: the whole error */
    CHECK(gl_dbg_jumps == 1u && !gl_dbg_late_out);
    t = 144;
    (void)poll_to(t, 1, IN_VSYNC);
    (void)poll_to(t + 8, 6, OUT_VSYNC);
    CHECK(!gl_dbg_late_out);
    t += 134;
    (void)poll_to(t, 1, IN_VSYNC);
    (void)poll_to(t + 8, 7, OUT_VSYNC);
    CHECK(gl_dbg_late_out == 1u && gl_dbg_corr == 0);
    stream_stops();
    match_cad = 0;
    par_dbg_on = 1;
}

/* An input re-check (video_check_input) can choose the cadence of a running stream before video_genlock_retime() has
 * run for it. The slot length has to be 0 then, also after an earlier stream with a cadence (its length would be the
 * wrong one), and with 0, dividing the phase into slots never ended: the firmware stood still. Until gl_setup() has
 * run, the output follows the plain target */
static void test_poll_new_cadence(void) {
    uint16_t t;
    defaults(&M_1080P60); match_n = 1; match_cad = 0; cur_vtot = 1336;
    in = &IN_1080P60; par_dbg_on = 0;
    gl_slot = 2133;                                         /* left over from 4 slots: gl_setup() has to clear it */
    stream_starts();
    (void)poll_to(18, 1, OUT_VSYNC);
    t = 144;
    (void)poll_to(t, 1, IN_VSYNC);                          /* gl_setup() ran after the first output VSYNC */
    match_cad = 5;
    alarm(5);                                               /* ends the test if it hangs */
    (void)poll_to(t + 8, 1, OUT_VSYNC);
    CHECK(gl_dbg_state == 2u && !rd_state && gl_slot == 0u);
    video_genlock_retime();
    CHECK(gl_slot == gl_p / 5u);
    t += 160;                                               /* and from then on in slots */
    (void)poll_to(t, 1, OUT_VSYNC);
    CHECK(gl_dbg_state == 2u);
    alarm(0);
    stream_stops();
    match_cad = 0;
    par_dbg_on = 1;
}

/* A search frame from start to end, 1080p30 of a 60 Hz input: the output VSYNC that offers a frame of a moving
 * picture 4 frames after the last one starts it; at line par_sw the pixel clock goes to a third, so that the
 * frame ends 0.6 ms after its period; its line is read at that VSYNC if not before, the clock goes back, and the
 * frame that starts there makes the whole 0.6 ms up at once (in steps it would take frames, and the search
 * frames would show) */
static void test_poll_search_frame(void) {
    uint16_t vt, t_out, uf, phase;
    double line;
    defaults(&M_1080P30_OF_60); in = &IN_1080P60;
    stream_starts();
    CHECK(par_dbg_ok == 1u && par_div == 8u && par_sw < 1080u);
    line = out_line();
    gl_first = 0;                                           /* as after the first correction ... */
    par_gap = 3; par_last = 1000;                           /* ... and three frames of a moving picture */
    par_dbg_probes = 0; samples = 0; xreg[0xF1AC] = 7;
    vt = poll_to(15, 1, OUT_VSYNC);                         /* 320 after the input VSYNC */
    t_out = 15u << 6;
    CHECK(near(2226.0 - vt, half_step(320), 1.0));
    CHECK(par_dbg_probes == 1u && rd_state == 4u && xreg[0xF006] == 2u);
    /* down to line par_sw at the stream's clock */
    uf = (uint16_t)((t_out + (uint16_t)(par_sw * line)) >> 6);
    VTOT = 0;
    (void)poll_to(uf, 1, 0);
    CHECK(rd_state == 4u && xreg[0xF006] == 2u && VTOT == 0u);
    (void)poll_to(uf + 2u, 1, 0);
    CHECK(rd_state == 5u && xreg[0xF006] == 8u && VTOT == 1080u + 28u);
    /* its VSYNC: two input periods and 0.6 ms after the one before */
    uf = (uint16_t)((t_out + 2u * 8533u + 307u + 32u) >> 6);
    phase = (uint16_t)((uf << 6) - (10u << 6) - 2u * 8533u);
    CHECK(phase - 320 > 250 && phase - 320 < 370 && !samples);
    vt = poll_to(uf, 1, OUT_VSYNC);
    CHECK(samples == 1u && rd_state == 0u && xreg[0xF006] == 2u);
    CHECK(2226 - vt > 40 && near(2226.0 - vt, 2.0 * half_step(phase), 1.5) && gl_dbg_jumps == 1u);
    stream_stops();
    par_reset();
}

/* The latency setting of a running stream waits: up to 1080p for the input's blanking, and the ~10 Hz poll then works the
 * timing out again (low_retime). Over 1080p for the next output VSYNC, which gets the nominal length, and the genlock
 * changes the read clock itself */
static void test_latency_in_stream(void) {
    unsigned n;
    defaults(&M_1080P60); match_n = 1; in = &IN_1080P60; par_dbg_on = 0;
    stream_starts();
    low_retime = 0; frc_applied = 0;
    (void)poll_to(20, 1, 0);
    video_set_latency(VID_LAT_TEARFREE);
    /* The input VSYNCs are at 10, 143.3 and 276.7. Not in the middle of an input frame, and not at an output VSYNC there */
    CHECK(poll_to(60, 1, OUT_VSYNC));
    (void)poll_to(143, 1, 0);
    CHECK(frc_low_latency == 1u && !frc_applied && !low_retime && video_get_latency() == VID_LAT_TEARFREE);
    (void)poll_to(145, 1, 0);
    CHECK(frc_low_latency == 0u && frc_applied == 1u && low_retime && !low_next);
    low_retime = 0;
    (void)poll_to(160, 1, 0);
    video_set_latency(VID_LAT_LOW);
    (void)poll_to(278, 6, 0);                               /* a long pass: maybe too late, so the next one */
    CHECK(frc_low_latency == 0u && frc_applied == 1u);
    (void)poll_to(412, 1, 0);
    CHECK(frc_low_latency == 1u && frc_applied == 2u && low_retime);
    /* Only long passes, as with a host that asks all the time: at the 16th output VSYNC */
    video_set_latency(VID_LAT_TEARFREE);
    for (n = 1; n < 16u; n++) {
        (void)poll_pass(3, OUT_VSYNC);
        (void)poll_pass(3, 0);
        CHECK(frc_low_latency == 1u && video_get_latency() == VID_LAT_TEARFREE);
    }
    (void)poll_pass(3, OUT_VSYNC);
    CHECK(frc_low_latency == 0u && frc_applied == 3u && !low_next);
    stream_stops();
    defaults_big(&M_1440P30_OF_60); in = &IN_1440P60; par_dbg_on = 0;
    vid_dbg_big_div = 3; vid_dbg_big_htot = 2636;
    stream_starts();
    low_retime = 0; frc_applied = 0;
    video_set_latency(VID_LAT_TEARFREE);
    (void)poll_to(20, 1, 0);
    CHECK(frc_low_latency == 1u && !frc_applied && video_get_latency() == VID_LAT_TEARFREE);
    CHECK(poll_to(21, 1, OUT_VSYNC) == 1519u && gl_dbg_corr == 0);
    CHECK(frc_low_latency == 0u && frc_applied == 1u && video_get_latency() == VID_LAT_TEARFREE && !low_retime);
    CHECK(!rd_dbg_ok);                                      /* tearfree: no read in two speeds */
    stream_stops();
    par_dbg_on = 1; frc_low_latency = 1;
}

/* The early handover of the video halves (handover.c): only where a half is full before USB has sent the other one */
static void test_fast_fill(void) {
    match_in.low = MATCH_60; usb_level = 2; cur_f006 = 1; cur_htot = 2690;       /* 2560x1440 at 60 fps */
    CHECK(video_is_fast_fill());
    cur_htot = 3232;                           /* at 50: longer lines, USB would overtake the packetizer */
    CHECK(!video_is_fast_fill());
    cur_htot = 2690; usb_level = 0;            /* the normal bus clock: the packetizer is slower than USB */
    CHECK(!video_is_fast_fill());
    usb_level = 2; match_in.low = 0;           /* every other mode */
    CHECK(!video_is_fast_fill());
}

int main(void) {
    test_fast_fill();
    test_line_place();
    test_line_half();
    test_search_only_for_60hz_inputs();
    test_search_conditions();
    test_search_frame_timing();
    test_error_in_lines();
    test_target();
    test_two_speed_conditions();
    test_steps();
    test_first_correction();
    test_slips();
    test_late_between_rates();
    test_input_rate_change();
    test_cadence();
    test_hold();
    test_leave_60();
    test_latency_values();
    test_first_copy_setting();
    test_search_results();
    test_search_game();
    test_search_film();
    test_slide();
    test_search_spacing();
    test_two_speed_read();
    test_slow_host();
    test_poll_late_events();
    test_poll_long_pass();
    test_poll_60();
    test_poll_host_behind();
    test_poll_cadence_late();
    test_poll_new_cadence();
    test_poll_search_frame();
    test_latency_in_stream();
    printf("genlock first-copy search, target, steps and jumps, cadence, held frames, two-speed read, slow host, "
           "60 to 30 fps, latency values, late events, tearfree with a slow host: ok\n");
    return 0;
}
