/* SPDX-License-Identifier: MIT */
/* Host test for the clock choices in src/video_want.c and src/video_clock.c: which streams get the faster USB bus
 * and SDRAM clocks (video_want_fast), which are 2560x1440 at the input's rate (video_is_60), that the idle
 * power-down gives the bus clock back, when the boot test for 282 MHz runs (video_sdram_calibrate_fast) and the
 * test for 273 MHz at the first stream that needs it (video_sdram_tap_for_clock), against a simulated SDRAM whose
 * taps pass or fail per clock, and where the frame buffers are for each latency setting (video_frc_apply_buffers) */
#define TEST_REG_ARRAY
#include "test_common.h"

#include "../src/ms2130_regs.h"

#include "../src/video.h"
#include "../src/video_int.h"
#include "../src/hw.h"
#include "../src/settings.h"

/* --- the simulated chip --- */
/* PLL2: 0xD123 says which clock is set (N of 150, 140, 188, 204, 182: 180, 210, 282, 306 and 273 MHz), and it
 * locks */
#define D123_180 0x4Au
#define D123_210 0x45u
#define D123_282 0x5Du
#define D123_306 0x65u
#define D123_273 0x5Au
static unsigned ran_at_282, ran_at_306, tap_tests;
/* The read tap test: bit n = tap n passes at that clock. Started with 0xF5C0 bit 0, which then is the result */
static uint32_t taps_180, taps_210, taps_282, taps_306, taps_273;
static void sdram_test_result(void) {
    uint8_t d123 = xreg[0xD123], tap = xreg[0xF5C1] & 0x1Fu;
    uint32_t taps = d123 == D123_306 ? taps_306 : d123 == D123_282 ? taps_282 : d123 == D123_273 ? taps_273
                    : d123 == D123_210 ? taps_210 : taps_180;
    tap_tests++;
    xreg[0xF5C0] = (uint8_t)((xreg[0xF5C0] & 0xFEu) | ((taps >> tap) & 1u));
}
void delay_ms(uint8_t ms) { (void)ms; sdram_test_result(); }
void delay_10us(uint8_t n) {
    (void)n;
    if (xreg[0xD123] == D123_282) ran_at_282++;
    if (xreg[0xD123] == D123_306) ran_at_306++;
}
uint8_t reg_wait(uint16_t reg, uint8_t bits) { (void)reg; (void)bits; return 1; }
void run_table(const regop_t *t) { (void)t; }
void pll_start(uint16_t base, uint8_t bit, uint8_t gate, const uint8_t *cfg) { (void)base; (void)bit; (void)gate; (void)cfg; }

/* --- stand-ins for the neighbours --- */
uint8_t cur_is_mjpeg, vid_dbg_frc_big;
static uint8_t one_buffer;                      /* the choice itself is in video_timing_test.c */
uint8_t video_one_buffer(void) { return one_buffer; }
match_in_t match_in;
uint32_t cur_ival;
/* the HDMI input: its frame period in 24 MHz ticks and its pixel clock in kHz x 64 / 375 */
static uint32_t in_ticks;
static uint16_t in_raw;
uint32_t hdmirx_get_frame_ticks(void) { return in_ticks; }
uint16_t hdmirx_get_pixclk_raw(void) { return in_raw; }
static uint8_t wide;                            /* an input that needs it for a smaller output: see video_timing_test.c */
uint8_t video_wants_210(uint16_t out_w) { return out_w > 1920u || vid_dbg_pll2_mode == 2u || wide; }
static uint8_t saved[SETTINGS_NUM_FIELDS];
uint8_t settings_get(uint8_t field) { return saved[field]; }
static uint8_t superspeed, bus_fast;
uint8_t usb_hid_is_superspeed(void) { return superspeed; }
void dwc3_bus_clock(uint8_t level) { bus_fast = level; }

#include "../src/video_clock.c"
#include "../src/video_want.c"
void video_pattern_update(void) {}
#include "../src/video_common.c"
/* --- video_want_fast(): the clocks of the stream that starts --- */

/* The input: 2560x1440 at 60 Hz (CVT-RB: 241.5 MHz), and the host asks for 30 fps */
#define TICKS(hz)  ((uint32_t)(24000000.0 / (hz) + 0.5))
#define RAW(mhz)   ((uint16_t)((mhz) * 64000.0 / 375.0))
#define IVAL(fps)  (10000000uL / (fps))
static void input_1440p60(void) {
    match_in.w = 2560; in_ticks = TICKS(60); in_raw = RAW(241.5);
    cur_ival = IVAL(30); big_60_off = 0; vid_dbg_pll2_mode = 0;
}
/* A 2560x1440 YUY2 stream at 30 fps over SuperSpeed with latency low and both settings on, on a chip that passed
 * the boot test: the fastest clocks there are */
static void fastest(void) {
    input_1440p60();
    cur_is_mjpeg = 0; superspeed = 1; frc_low_latency = 1;
    usb_turbo = 1; sdram_turbo = 1; lat_extreme = 0;
    sdram_dbg_cal[SDRAM_282].tap = 29;
    sdram_dbg_cal[SDRAM_273].win = 0xFF;                    /* not tested yet */
}

/* fast-usb: the 320 MHz bus clock, only for 2560x1440 YUY2 with low latency (447 MB/s need SuperSpeed, and
 * MJPEG never comes near what 250 MHz carries) */
static void test_fast_usb_streams(void) {
    fastest(); video_want_fast(2560);                   CHECK(usb_level == 1u);
    fastest(); cur_is_mjpeg = 1; video_want_fast(2560); CHECK(usb_level == 0u);
    fastest(); superspeed = 0; video_want_fast(2560);   CHECK(usb_level == 0u);
    fastest(); frc_low_latency = 0; video_want_fast(2560); CHECK(usb_level == 0u);
    fastest(); video_want_fast(1920);                   CHECK(usb_level == 0u);
    fastest(); usb_turbo = 0; video_want_fast(2560);    CHECK(usb_level == 0u);
    /* latency extreme: as if the setting were on, for the same streams */
    fastest(); usb_turbo = 0; lat_extreme = 1; video_want_fast(2560); CHECK(usb_level == 1u);
    fastest(); usb_turbo = 0; lat_extreme = 1; cur_is_mjpeg = 1; video_want_fast(2560); CHECK(usb_level == 0u);
    fastest(); usb_turbo = 0; lat_extreme = 1; video_want_fast(1920); CHECK(usb_level == 0u);
    /* the boot test is about the SDRAM: a chip that failed it still gets the USB clock */
    fastest(); sdram_dbg_cal[SDRAM_282].tap = 0xFF; video_want_fast(2560); CHECK(usb_level == 1u);
}

/* The SDRAM: 180 MHz up to 1920 wide, 210 above, and 282 with fast-sdram or latency extreme for the same
 * low-latency streams, MJPEG too, if the chip passed */
static void test_fast_sdram_streams(void) {
    fastest(); video_want_fast(1920);                   CHECK(sd_level == SDRAM_180);
    fastest(); video_want_fast(2560);                   CHECK(sd_level == SDRAM_282);
    fastest(); cur_is_mjpeg = 1; superspeed = 0; video_want_fast(2560); CHECK(sd_level == SDRAM_282);
    fastest(); frc_low_latency = 0; video_want_fast(2560); CHECK(sd_level == SDRAM_210);
    fastest(); sdram_turbo = 0; video_want_fast(2560);  CHECK(sd_level == SDRAM_210);
    fastest(); sdram_turbo = 0; lat_extreme = 1; video_want_fast(2560); CHECK(sd_level == SDRAM_282);
    fastest(); sdram_dbg_cal[SDRAM_282].tap = 0xFF; video_want_fast(2560); CHECK(sd_level == SDRAM_210);
    fastest(); lat_extreme = 1; sdram_dbg_cal[SDRAM_282].tap = 0xFF; video_want_fast(2560); CHECK(sd_level == SDRAM_210);
}

/* Smaller outputs get 210 MHz for an input that is wider (which ones: video_timing_test.c), and nothing else */
static void test_wide_input_sdram(void) {
    fastest(); wide = 1; video_want_fast(1920);         CHECK(sd_level == SDRAM_210 && usb_level == 0u);
    vid_dbg_pll2_mode = 1; video_want_fast(1920);       CHECK(sd_level == SDRAM_180);   /* 1 = never */
    fastest(); wide = 1; video_want_fast(2560);         CHECK(sd_level == SDRAM_282 && usb_level == 1u);
    wide = 0;
}

/* The clock of the payload headers follows the USB clock the mode would get, and asking changes nothing */
static void test_header_clock(void) {
    fastest(); match_in.w = 1234; cur_ival = 5; cur_is_mjpeg = 1; sd_level = SDRAM_210; usb_level = 0;
    CHECK(video_header_clock(2560, IVAL(30), 0) == 160000000u);              /* fast-usb */
    CHECK(video_header_clock(2560, IVAL(30), 1) == 125333333u);
    CHECK(video_header_clock(1920, IVAL(60), 0) == 125333333u);
    usb_turbo = 0;
    CHECK(video_header_clock(2560, IVAL(60), 0) == 154666667u);
    CHECK(video_header_clock(2560, IVAL(30), 0) == 125333333u);
    CHECK(match_in.w == 1234 && cur_ival == 5 && cur_is_mjpeg == 1 && sd_level == SDRAM_210 && usb_level == 0);
    /* The host was too slow for 60 fps: the running stream stays at 30, but the next one tries 60 again */
    usb_turbo = 0; big_60_off = 1;
    CHECK(video_header_clock(2560, IVAL(60), 0) == 154666667u && big_60_off == 1);
    video_allow_60(); match_in.w = 2560; cur_ival = IVAL(60); cur_is_mjpeg = 0; video_want_fast(2560);
    CHECK(usb_level == 2u);
    /* half of the bus clock: 24 MHz / 3 x N / 3 with N = 2 x 0xD113 + 2 */
    CHECK(8000000u * (2u * 0x2E + 2u) / 3u / 2u == 125333333u && 8000000u * (2u * 0x3B + 2u) / 3u / 2u == 160000000u
          && 8000000u * (2u * 0x39 + 2u) / 3u / 2u + 1u == 154666667u);
}

/* --- video_is_60(): 2560x1440 at the input's rate --- */

/* The same stream at 60 fps, with the settings off and latency tearfree: what it gets, it gets because it needs it */
static void sixty(void) {
    fastest();
    cur_ival = IVAL(60);
    usb_turbo = 0; sdram_turbo = 0; frc_low_latency = 0;
}

/* Only YUY2 over SuperSpeed from an input wider than 1920 at 40.7 to 61 Hz with a pixel clock up to 248 MHz, when
 * the host asks for more than 40 fps, and not after the host was too slow for it (big_60_off) */
static void test_is_60(void) {
    sixty(); CHECK(video_is_60());
    sixty(); cur_ival = IVAL(50); CHECK(video_is_60());
    sixty(); cur_ival = 249999uL; CHECK(video_is_60());
    sixty(); cur_ival = 250000uL; CHECK(!video_is_60());     /* 40 fps */
    sixty(); cur_ival = IVAL(30); CHECK(!video_is_60());
    sixty(); match_in.w = 1920; CHECK(!video_is_60());
    sixty(); match_in.w = 1921; CHECK(video_is_60());
    sixty(); cur_is_mjpeg = 1; CHECK(!video_is_60());
    sixty(); superspeed = 0; CHECK(!video_is_60());
    sixty(); big_60_off = 1; CHECK(!video_is_60());
    /* the input's rate, as the high byte of its period: 0x060000..0x08FFFF ticks */
    sixty(); in_ticks = TICKS(50); CHECK(video_is_60());
    sixty(); in_ticks = TICKS(59.94); CHECK(video_is_60());
    sixty(); in_ticks = 0x060000uL; CHECK(video_is_60());    /* 61.04 Hz */
    sixty(); in_ticks = 0x05FFFFuL; CHECK(!video_is_60());
    sixty(); in_ticks = 0x08FFFFuL; CHECK(video_is_60());    /* 40.69 Hz */
    sixty(); in_ticks = 0x090000uL; CHECK(!video_is_60());
    sixty(); in_ticks = TICKS(120); CHECK(!video_is_60());
    sixty(); in_ticks = TICKS(30); CHECK(!video_is_60());
    sixty(); in_ticks = 0; CHECK(!video_is_60());            /* no input */
    /* the pixel clock: 42325 = 248.0 MHz is the last one, and 0 means it isn't known */
    sixty(); in_raw = 42325u; CHECK(video_is_60());
    sixty(); in_raw = 42326u; CHECK(!video_is_60());
    sixty(); in_raw = 1u; CHECK(video_is_60());
    sixty(); in_raw = 0u; CHECK(!video_is_60());
    CHECK(RAW(248.0) == 42325u);
}

/* Its clocks: the SDRAM at 273 MHz unless the chip failed the test for it, and the USB bus at 309 MHz for inputs
 * above 52 Hz. Whatever the latency setting is; with low latency the settings' clocks come on top */
static void test_60_streams(void) {
    sixty(); video_want_fast(2560);                         CHECK(sd_level == SDRAM_273 && usb_level == 2u);
    sixty(); frc_low_latency = 1; video_want_fast(2560);    CHECK(sd_level == SDRAM_273 && usb_level == 2u);
    /* a 50 Hz input: 2560x1440 YUY2 at 50 fps fits the normal bus clock */
    sixty(); in_ticks = TICKS(50); video_want_fast(2560);   CHECK(sd_level == SDRAM_273 && usb_level == 0u);
    sixty(); in_ticks = 0x06FFFFuL; video_want_fast(2560);  CHECK(usb_level == 2u);     /* 52.3 Hz */
    sixty(); in_ticks = 0x070000uL; video_want_fast(2560);  CHECK(usb_level == 0u);
    /* the chip: untested (0xFF) and 7 taps or more are fit, fewer aren't, and then neither clock is raised */
    sixty(); sdram_dbg_cal[SDRAM_273].win = 7;  video_want_fast(2560); CHECK(sd_level == SDRAM_273 && usb_level == 2u);
    sixty(); sdram_dbg_cal[SDRAM_273].win = 6;  video_want_fast(2560); CHECK(sd_level == SDRAM_210 && usb_level == 0u);
    sixty(); sdram_dbg_cal[SDRAM_273].win = 0;  video_want_fast(2560); CHECK(sd_level == SDRAM_210 && usb_level == 0u);
    /* not such a stream: as before */
    sixty(); cur_ival = IVAL(30); video_want_fast(2560);    CHECK(sd_level == SDRAM_210 && usb_level == 0u);
    sixty(); big_60_off = 1; video_want_fast(2560);         CHECK(sd_level == SDRAM_210 && usb_level == 0u);
    sixty(); video_want_fast(1920);                         CHECK(sd_level == SDRAM_180 && usb_level == 0u);
    /* the debug switch for the SDRAM clock: 1 = never fast, 2 = 210 MHz for every width */
    sixty(); vid_dbg_pll2_mode = 1; video_want_fast(2560);  CHECK(sd_level == SDRAM_180 && usb_level == 0u);
    sixty(); vid_dbg_pll2_mode = 2; video_want_fast(1920);  CHECK(sd_level == SDRAM_210 && usb_level == 0u);
    /* low latency with fast-usb, fast-sdram or extreme: 320 and 282 MHz replace 309 and 273 */
    sixty(); frc_low_latency = 1; usb_turbo = 1; video_want_fast(2560);   CHECK(sd_level == SDRAM_273 && usb_level == 1u);
    sixty(); frc_low_latency = 1; sdram_turbo = 1; video_want_fast(2560); CHECK(sd_level == SDRAM_282 && usb_level == 2u);
    sixty(); frc_low_latency = 1; lat_extreme = 1; video_want_fast(2560); CHECK(sd_level == SDRAM_282 && usb_level == 1u);
    sixty(); usb_turbo = 1; sdram_turbo = 1; video_want_fast(2560);       CHECK(sd_level == SDRAM_273 && usb_level == 2u);
    vid_dbg_pll2_mode = 0;
}

/* --- video_power_down(): what a stream leaves behind --- */

/* The bus clock belongs to the stream: without one (idle, the NO SIGNAL screen, before a restart) it is the
 * normal one again, so a chip that can't take 320 or 309 MHz works after the stream is closed */
static void test_power_down_gives_bus_clock_back(void) {
    vid_dbg_pwr_gated = 0; vid_dbg_pwr_save = 1;
    bus_fast = 2;
    xreg[0xF006] = 1; xreg[0xF003] = 0xBF;
    video_power_down();
    CHECK(vid_dbg_pwr_gated == 1u && bus_fast == 0u && xreg[0xF003] == 0u);
#ifdef BOARD_MS2131
    CHECK(xreg[0xF006] == 1u);                              /* HDMI OUT goes on: it keeps its pixel clock */
#else
    CHECK(xreg[0xF006] == 0u);
#endif
    bus_fast = 1;                                           /* gated already: nothing to do */
    video_power_down();
    CHECK(bus_fast == 1u);
    bus_fast = 0;
}

/* --- video_sdram_calibrate_fast(): the boot test --- */

/* A chip like the UltraSemi stick: 23 of 32 taps pass at 180 and 210 MHz, 10 in a row at 282 (24..31, 0, 1) and
 * all but the first of those at 306. The middle of the ten is tap 29, and 27..31 pass at 306 */
static void good_chip(void) {
    taps_180 = taps_210 = 0xFFE00FFFuL;                    /* 12..20 fail */
    taps_282 = 0xFF000003uL;
    taps_306 = 0xFE000003uL;
    taps_273 = 0xFF800007uL;                               /* twelve in a row: 23..31, 0, 1, 2 */
}
static void boot(uint8_t fast_sdram, uint8_t latency) {
    memset(xreg, 0, sizeof xreg);
    memset(saved, SETTINGS_UNSET, sizeof saved);
    saved[SETTING_FAST_SDRAM] = fast_sdram;
    saved[SETTING_LOW_LATENCY] = latency;
    ran_at_282 = ran_at_306 = 0; tap_tests = 0;
    sdram_turbo = 0; vid_dbg_pwr_gated = 0; bus_fast = 0;
    vid_dbg_pll2_fast = SDRAM_180;                          /* a boot starts with every variable at 0 */
    video_clock_init();                                     /* as video_init() does, in this order */
    video_sdram_calibrate_fast();
    /* however it went: 180 MHz, the pipeline gated until a stream starts */
    CHECK(xreg[0xD123] == D123_180 && vid_dbg_pll2_fast == SDRAM_180 && vid_dbg_pwr_gated == 1u);
}
/* What settings_apply() does after such a boot with latency extreme saved, then a 2560x1440 stream starts */
static void extreme_stream(void) {
    input_1440p60();
    cur_is_mjpeg = 0; superspeed = 1; usb_turbo = 0;
    frc_low_latency = 1; lat_extreme = 1;
    video_want_fast(2560);
}
#define TESTED 0x40u   /* video_get_sdram_clock(), status page 9 */
#define PASSED 0x80u

static void test_boot_test(void) {
    good_chip();
    /* nothing saved, or the settings that don't ask for it: the SDRAM never runs above 210 MHz */
    boot(SETTINGS_UNSET, SETTINGS_UNSET);
    CHECK(!(video_get_sdram_clock() & (TESTED | PASSED)) && !ran_at_282 && !ran_at_306 && !sdram_turbo);
    CHECK(sdram_dbg_cal[SDRAM_210].win == 23u);
    boot(0, VID_LAT_LOW);
    CHECK(!(video_get_sdram_clock() & (TESTED | PASSED)) && !ran_at_282 && !ran_at_306);
    /* fast-sdram saved: tested, passed, and the setting is on */
    boot(1, SETTINGS_UNSET);
    CHECK((video_get_sdram_clock() & (TESTED | PASSED)) == (TESTED | PASSED) && sdram_turbo == 1u);
    CHECK(sdram_dbg_cal[SDRAM_282].tap == 29u && sdram_dbg_cal[SDRAM_282].win == 10u && ran_at_282 && ran_at_306);
    /* latency extreme saved: tested as well, whatever fast-sdram says, and that setting stays as it is */
    boot(SETTINGS_UNSET, VID_LAT_EXTREME);
    CHECK((video_get_sdram_clock() & (TESTED | PASSED)) == (TESTED | PASSED) && sdram_turbo == 0u);
    CHECK(sdram_dbg_cal[SDRAM_282].tap == 29u);
    boot(0, VID_LAT_EXTREME);
    CHECK((video_get_sdram_clock() & (TESTED | PASSED)) == (TESTED | PASSED) && sdram_turbo == 0u);
    extreme_stream();                                       /* and its 2560x1440 stream gets 282 MHz */
    CHECK(sd_level == SDRAM_282);

    /* chips that don't earn it: tested, not passed, and no stream gets 282 MHz */
    taps_282 = 0x3F000000uL;                                /* six taps: fewer than seven in a row */
    boot(SETTINGS_UNSET, VID_LAT_EXTREME);
    CHECK((video_get_sdram_clock() & (TESTED | PASSED)) == TESTED && !ran_at_306);
    extreme_stream();
    CHECK(sd_level == SDRAM_210);
    good_chip();
    taps_306 = 0xF6000003uL;                                /* two taps below the middle one fails at 306 */
    boot(1, SETTINGS_UNSET);
    CHECK((video_get_sdram_clock() & (TESTED | PASSED)) == TESTED && ran_at_306);
    CHECK(sdram_dbg_cal[SDRAM_210].win == 23u);             /* the 210 MHz sweep ran after it all the same */
}

/* --- video_sdram_tap_for_clock(): the tap of the stream's clock, and the test for 273 MHz --- */

/* What video_stream_start() does for a clock: set it, then ask for its tap. The tap that was loaded is in 0xF5C1 */
static uint8_t stream_clock(uint8_t level) {
    CHECK(video_pll2_rate(level));
    tap_tests = 0;
    return video_sdram_tap_for_clock();
}
#define TAP (xreg[0xF5C1] & 0x1Fu)

static void test_tap_for_clock(void) {
    good_chip();
    boot(SETTINGS_UNSET, SETTINGS_UNSET);
    /* the boot swept 180 and 210 MHz only: 273 isn't tested, and for video_want_fast() that is fit */
    CHECK(sdram_dbg_cal[SDRAM_273].win == 0xFFu && sdram_dbg_cal[SDRAM_273].tap == 0xFFu);
    CHECK(sdram_dbg_cal[SDRAM_210].tap == 0u && sdram_dbg_cal[SDRAM_180].tap == 0u);   /* middle of 21..31, 0..11 */
    /* 180 and 210 MHz: the tap of the boot, no test */
    xreg[0xF5C1] = 0xE5;
    CHECK(stream_clock(SDRAM_210) == 1u && !tap_tests && xreg[0xF5C1] == 0xE0u);   /* the other bits stay */
    /* the first stream at 273 MHz sweeps all 32 taps once and takes the middle of the run */
    CHECK(stream_clock(SDRAM_273) == 1u && tap_tests == 32u);
    CHECK(sdram_dbg_cal[SDRAM_273].win == 12u && sdram_dbg_cal[SDRAM_273].tap == 29u && TAP == 29u);
    CHECK(!(video_get_sdram_clock() & (TESTED | PASSED)) && (video_get_sdram_clock() & 7u) == SDRAM_273);
    /* the next one doesn't test again */
    xreg[0xF5C1] = 0;
    CHECK(stream_clock(SDRAM_273) == 1u && !tap_tests && TAP == 29u);

    /* a chip with six taps in a row there: not fit. No tap is loaded, the caller starts again, and
     * video_want_fast() then doesn't ask for 273 MHz any more */
    taps_273 = 0x0000003FuL;
    boot(SETTINGS_UNSET, SETTINGS_UNSET);
    xreg[0xF5C1] = 0x1F;
    CHECK(stream_clock(SDRAM_273) == 0u && tap_tests == 32u && sdram_dbg_cal[SDRAM_273].win == 6u);
    sixty(); sdram_dbg_cal[SDRAM_273].win = 6; video_want_fast(2560);
    CHECK(sd_level == SDRAM_210 && usb_level == 0u);
    CHECK(stream_clock(SDRAM_273) == 0u && !tap_tests);     /* nor is it tested twice */
    taps_273 = 0x0000007FuL;                                /* seven are enough */
    boot(SETTINGS_UNSET, SETTINGS_UNSET);
    CHECK(stream_clock(SDRAM_273) == 1u && sdram_dbg_cal[SDRAM_273].win == 7u && TAP == 3u);

    /* no tap passed at 210 MHz: that clock runs with the 180 MHz tap, and with tap 0 if that failed too */
    good_chip();
    taps_210 = 0;
    taps_180 = 0x00000F00uL;                                /* 8..11: the middle is 10 */
    boot(SETTINGS_UNSET, SETTINGS_UNSET);
    CHECK(sdram_dbg_cal[SDRAM_210].tap == 0xFFu && sdram_dbg_cal[SDRAM_180].tap == 10u);
    CHECK(stream_clock(SDRAM_210) == 1u && TAP == 10u);
    taps_180 = 0;
    boot(SETTINGS_UNSET, SETTINGS_UNSET);
    xreg[0xF5C1] = 0x1F;
    CHECK(stream_clock(SDRAM_210) == 1u && TAP == 0u);
    good_chip();
}

/* --- video_frc_apply_buffers(): where the two frame buffers are in the SDRAM --- */

/* Addresses are 24 bits (docs/registers.md): buffer 0 ends at 0xF584..0xF586, buffer 1 is 0xF594..0xF596 to
 * 0xF587..0xF589. (The order of the two high bytes of buffer 1 can't be seen here: they are plain variables) */
static uint32_t buf1_start(void) { return ((uint32_t)REG_SDRAM_BUF1_START_HI << 16) | ((uint32_t)xreg[0xF595] << 8) | xreg[0xF594]; }
static uint32_t buf1_end(void) { return ((uint32_t)REG_SDRAM_BUF1_END_HI << 16) | ((uint32_t)xreg[0xF588] << 8) | xreg[0xF587]; }
static void test_frame_buffers(void) {
    /* two buffers: the stock layout, one half of the SDRAM each */
    vid_dbg_frc_big = 0; one_buffer = 0;
    video_frc_apply_buffers();
    CHECK(xreg[0xF586] == 0x0Fu && buf1_start() == 0x100000uL && buf1_end() == 0x1FFFFFuL);
    /* one: buffer 1 is buffer 0, so the output reads what the input is writing */
    one_buffer = 1;
    video_frc_apply_buffers();
    CHECK(xreg[0xF586] == 0x0Fu && buf1_start() == 0x000000uL && buf1_end() == 0x0FFFFFuL);
    one_buffer = 0;
    video_frc_apply_buffers();
    CHECK(xreg[0xF586] == 0x0Fu && buf1_start() == 0x100000uL && buf1_end() == 0x1FFFFFuL);
    /* over 1080p a frame needs more than a half: both are the whole SDRAM, either way */
    vid_dbg_frc_big = 1;
    video_frc_apply_buffers();
    CHECK(xreg[0xF586] == 0x1Fu && buf1_start() == 0x000000uL && buf1_end() == 0x1FFFFFuL);
    one_buffer = 1;
    video_frc_apply_buffers();
    CHECK(xreg[0xF586] == 0x1Fu && buf1_start() == 0x000000uL && buf1_end() == 0x1FFFFFuL);
    /* and back to a stream up to 1080p */
    vid_dbg_frc_big = 0;
    video_frc_apply_buffers();
    CHECK(xreg[0xF586] == 0x0Fu && buf1_start() == 0x000000uL && buf1_end() == 0x0FFFFFuL);
}

/* video_tap_choose() against the plain way: the run from every tap on */
static void tap_choice(void) {
    static const uint32_t some[] = { 0, 0xFFFFFFFFu, 1, 0x80000000u, 0x80000001u, 0x7FFFFFFFu, 0xFFFFFFFEu, 0xFFF00FFFu,
                                     0x55555555u, 0x00FF00FFu, 0xF000000Fu, 0xF0000FF0u };
    uint32_t x = 1;
    for (unsigned n = 0; n < 200000; n++) {
        sdram_cal_t c = { 0 };
        unsigned best = 0, start = 0, len;
        uint32_t map;
        x = x * 1664525u + 1013904223u;
        map = n < sizeof(some) / sizeof(some[0]) ? some[n] : x ^ x >> 15;
        if (n & 1u) map |= map << 1 | map >> 31;          /* longer runs */
        if (n & 2u) map |= map << 3 | map >> 29;
        for (unsigned i = 0; i < 4; i++) c.pass[i] = (uint8_t)(map >> (8 * i));
        for (unsigned tap = 0; tap < 32; tap++) {
            for (len = 0; len < 32 && (map >> ((tap + len) & 31) & 1u); len++) { }
            if (len > best) { best = len; start = tap; }
        }
        video_tap_choose(&c);
        CHECK(c.win == best && c.tap == (best ? ((start + best / 2) & 31u) : 0xFFu));
    }
}

int main(void) {
    tap_choice();
    test_fast_usb_streams();
    test_fast_sdram_streams();
    test_wide_input_sdram();
    test_header_clock();
    test_is_60();
    test_60_streams();
    test_power_down_gives_bus_clock_back();
    test_boot_test();
    test_tap_for_clock();
    test_frame_buffers();
    printf("video clocks: fast-usb, fast-sdram and 60 fps streams, power-down, boot test, 273 MHz test, frame buffers: ok\n");
    return 0;
}
