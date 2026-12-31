/* SPDX-License-Identifier: MIT */
/*
 * Video clocks and SDRAM: PLL2 (SDRAM), VPLL and pixel clock, idle power gating, the read tap
 * sweep, FRC buffers
 */
#include "video.h"
#include "video_int.h"
#include "hw.h"
#include "ms2130_regs.h"
#include "settings.h"
#include "dwc3.h"
#include "usb_hid.h"

/*
 * PLL #2 (0xD120..0xD12B): SDRAM / Video System PLL.
 */
static const __code uint8_t pll2_cfg[8] = { 0x03, 0x01, 0x4A, 0xF4, 0x02, 0x00, 0x10, 0x04 };

/*
 * PLL2 rate. Fout = 24 MHz / M * N / P with 0xD121 = M - 1 (M = 4), 0xD122 = (N - 1) & 1,
 * 0xD123 = (N - 1) >> 1, 0xD124 bits 2:0 = P - 1; lock = 0xD12B bit 0. Stock: N = 150, P = 5
 * = 180 MHz. Fast: N = 140, P = 4 = 210 MHz (VCO 840 MHz), as the MS2131 1440p patches use.
 * A 2560-wide store of a 1440p60 input needs it: 2560x1440@59.95 in, read 1:1 at 96 MHz,
 * corrupted 97 % of the pixels at 180 MHz and none at 210 MHz (Pi 5 hash pattern). Only
 * changed while the SDRAM is powered down (video_stream_start) or idle (video_sdram_calibrate_fast).
 * Turbo: N = 188, P = 4 = 282 MHz, for the 240 MHz read of the low-latency setting. Only on chips that
 * passed video_sdram_calibrate_fast() at that clock and at 306 MHz.
 * 2560x1440 at 60 fps (video_is_60): N = 182 = 273 MHz. The write (241.5 Mpx/s) next to the 240 MHz read was
 * pixel-exact at 270 and all wrong at 267.
 */
static const __code uint8_t pll2_n[5] = { 0x4Au, 0x45u, 0x5Du, 0x65u, 0x5Au };   /* 0xD123, N is even */
__xdata uint8_t vid_dbg_pll2_fast;   /* PLL2 (SDRAM clock) now, SDRAM_* */
__xdata uint8_t vid_dbg_pll2_mode;   /* 0 = fast only for outputs > 1920 wide, 1 = never, 2 = always */

/* 1 = locked at that rate. 0 = not: the clock is unknown, and the next stream start sets it again */
uint8_t video_pll2_rate(uint8_t fast) {
    XREG(0xD123) = pll2_n[fast];
    XREG(0xD124) = (uint8_t)((XREG(0xD124) & 0xF8u) | (fast ? 0x03u : 0x04u));
    vid_dbg_pll2_fast = fast;
    delay_10us(40u);                         /* the lock bit may still be the one of the old rate */
    if (reg_wait(0xD12Bu, 0x01u)) return 1u;
    vid_dbg_pll2_fast = SDRAM_306;
    return 0u;
}

__xdata uint8_t sdram_turbo;         /* setting: 1 = 282 MHz allowed, 0 (default) = never above 210 MHz */
__xdata sdram_cal_t sdram_dbg_cal[5];
__xdata uint8_t frc_low_latency;   /* see video_frc_apply_buffers */
/* SDRAM clock of the stream (SDRAM_*). Fixed while it runs, also when the latency setting changes */
__xdata uint8_t sd_level = SDRAM_180;
__xdata uint8_t lat_extreme;         /* latency setting: 1 = as if first-copy, fast-sdram and fast-usb were on */
__xdata uint8_t usb_turbo;           /* setting: 1 = 320 MHz USB bus clock allowed */
__xdata uint8_t usb_level;

/*
 * PLL #3 / VPLL (0xD140..0xD156): Fractional Video Clock PLL (24 MHz reference).
 */
static __xdata uint8_t current_vpll_div = 0xFF;

static const __code regop_t vpll_off_table[] = {    /* power down and gate */
    REG_CLR(0xD141, 0x40),
    REG_SET(0xD140, 0x07),
    REG_CLR(0xF00E, 0x01),
    REG_CLR(0xD141, 0x02),
    REG_END
};

static const __code regop_t vpll_rate_table[] = {
    /* VCO = 24 MHz * (106 + 2/3) = 2560.000 MHz (0x0AAAAB / 2^20 = 2/3).
     * Post-dividers give exact 2.000x output pixel clock for all 0xF006 dividers:
     *   idx 2 (/8)  = 320.0 MHz (for 0xF006=0x02, 160 MHz pclk)
     *   idx 3 (/16) = 160.0 MHz (for 0xF006=0x05,  80 MHz pclk)
     *   idx 4 (/32) =  80.0 MHz (for 0xF006=0x0B,  40 MHz pclk) */
    REG_WR (0xD148, 0x6A),
    REG_WR (0xD149, 0xAB),
    REG_WR (0xD14A, 0xAA),
    REG_WR (0xD14B, 0x0A),
    REG_SET(0xD147, 0x01), /* frac_en = 1 */
    /* Loop filter / charge pump */
    REG_MOD(0xD140, 0xF0, 0x20),
    REG_WR (0xD143, 0x02),
    REG_END
};

static const __code regop_t vpll_on_table[] = {
    REG_SET(0xF00E, 0x01),
    REG_SET(0xD141, 0x02),
    REG_WR (0xD150, 0x01), /* latch */
    REG_END
};

static void video_vpll_set(uint8_t post_div_idx) {
    run_table(vpll_off_table);
    run_table(vpll_rate_table);
    XREG(0xD145)  = post_div_idx;
    XREG(0xD14F)  = 0x00;                    /* update */
    XREG(0xD140) &= (uint8_t)~0x07;          /* power up */
    delay_10us(10u);
    run_table(vpll_on_table);
    reg_wait(0xD156u, 0x01u);                /* locked 0.35 ms later. Bit 2 never comes with this VCO */
    current_vpll_div = post_div_idx;
}

/*
 * Program output pixel clock divider (0xF006, pclk = 480 MHz / (div + 1)) together with a
 * VPLL of at least 2 x pclk (the MJPEG encoder & output serializer need it). Stock uses the
 * same three VPLL settings and leaves VPLL at the slowest one for every slower pixel clock
 * (measured: 0xF006 up to 0x75 = 4 MHz for 640x480 MJPEG @ 10 fps, D145 = 4).
 */
void video_apply_pixel_clock(uint8_t f006_val) {
    uint8_t vpll_idx = 2u;     /* 0x02..0x04 (160..96 MHz) -> VPLL 320 MHz */
    if (f006_val >= 0x0Bu) {
        vpll_idx = 4u;         /* <= 40 MHz -> VPLL  80 MHz */
    } else if (f006_val >= 0x05u) {
        vpll_idx = 3u;         /* <= 80 MHz -> VPLL 160 MHz */
    }
    if (vpll_idx != current_vpll_div) {
        XREG(REG_PCLK_DIV) = 0xF0u; /* hold output clock slow while VPLL relocks */
        video_vpll_set(vpll_idx);
    }
    XREG(REG_PCLK_DIV) = f006_val;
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
__xdata uint8_t vid_dbg_pwr_gated;   /* 1 = pipeline currently gated */
__xdata uint8_t vid_dbg_pwr_downs;   /* gate events (wrap-around) */
static __xdata uint8_t pwr_saved_f003 = 0xFFu;

static const __code regop_t power_down_table[] = {
    REG_CLR(0xF004, 0x01),
    REG_WR (0xF014, 0x32), /* SDRAM clock idle */
    REG_SET(0xF015, 0x01),
    /* Full SDRAM power-down + controller reset, as stock does (see video_power_up) */
    REG_SET(0xF5CF, 0x20), /* refresh/write inhibit */
    REG_CLR(0xF5ED, 0x01), /* SDRAM power down */
    REG_CLR(0xF00B, 0x40), /* SDRAM controller reset */
    REG_END
};

void video_power_down_now(void) {
    vid_dbg_pwr_gated = 1u;
    vid_dbg_pwr_downs++;
    dwc3_bus_clock(0u);
#ifndef BOARD_MS2131 /* HDMI OUT needs the VPLL: stock leaves it and 0xF006 on while idle there (~8 mA) */
    XREG(REG_PCLK_DIV) = 0x00u;                     /* output pixel clock off */
    run_table(vpll_off_table);
    current_vpll_div = 0xFFu;                 /* next video_apply_pixel_clock() relocks it */
#endif
    run_table(power_down_table);
    pwr_saved_f003 = XREG(0xF003);
    XREG(0xF003)  = 0x00u;
}

void video_power_down(void) {
    if (vid_dbg_pwr_gated || !vid_dbg_pwr_save) return;
    video_power_down_now();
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
 * controller reset. f006_val = the new stream's 0xF006. Blocks ~2 ms.
 */
static const __code regop_t power_up_table[] = {
    REG_CLR(0xF5CF, 0x20), /* release refresh/write inhibit */
    REG_WR (0xF014, 0x23), /* SDRAM clock active */
    REG_CLR(0xF015, 0x01),
    REG_SET(0xF500, 0x01), /* SDRAM init trigger */
    REG_END
};

void video_power_up(uint8_t f006_val) {
    if (!vid_dbg_pwr_gated) return;
    vid_dbg_pwr_gated = 0u;
    XREG(0xF003)  = pwr_saved_f003;           /* includes bit 6, SDRAM clock enable */
    XREG(0xF004) |= 0x01u;
    video_apply_pixel_clock(f006_val);        /* VPLL + output clock before the SDRAM */
    REG_CLK_USB1 |= 0x40u;                    /* SDRAM controller out of reset */
    XREG(0xF5ED) |= 0x01u;                    /* SDRAM power up */
    delay_ms(1u);                             /* stock: ~0.2. The tap map is the same after 0.1, 1 and 80 ms */
    run_table(power_up_table);
}

/*
 * FRC buffer mode. Tear-free (default) = stock double-buffer layout, Buffer 1 at
 * 0x100000..0x1FFFFF: the FRC writes them in turn and the output reads the newest frame
 * (video_apply_frc_drop). Low-latency, in some modes (video_one_buffer) =
 * Buffer 1 aliased onto Buffer 0: the output chases the input write pointer in a single
 * buffer (a tear can show where the read crosses the write).
 *
 * With > 1080p outputs (vid_dbg_frc_big) there is only one buffer in both modes, and the genlock keeps
 * the frames whole. Low-latency then allows a faster read (rd_*) and the search for the first copy of
 * 30 fps games (par_*).
 *
 * Switched live while streaming (llmon's stock-firmware tune has always written
 * F596/F589 mid-stream). The two bytes are ordered so the transient state is always
 * Buffer 1 = 0x000000..0x1FFFFF, never end < start.
 */
void video_frc_apply_buffers(void) {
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
    if (video_one_buffer()) {
        REG_SDRAM_BUF1_START_HI = 0x00; /* start first: 0x000000..0x1FFFFF */
        REG_SDRAM_BUF1_END_HI   = 0x0F; /* then end:    0x000000..0x0FFFFF */
    } else {
        REG_SDRAM_BUF1_END_HI   = 0x1F; /* end first:   0x000000..0x1FFFFF */
        REG_SDRAM_BUF1_START_HI = 0x10; /* then start:  0x100000..0x1FFFFF */
    }
}

/* SDRAM clock setting: takes effect at the next stream start. On needs a chip that passed the test, and that
 * only runs at boot with the setting saved (video_sdram_calibrate_fast) */
void video_set_fast_sdram(uint8_t enabled) {
    sdram_turbo = enabled ? 1u : 0u;
}

void video_set_fast_usb(uint8_t enabled) {
    usb_turbo = enabled ? 1u : 0u;
}


/* SDRAM clock now, + 0x40 = this boot tested the chip for 282 MHz, + 0x80 = and it passed */
uint8_t video_get_sdram_clock(void) {
    uint8_t v = vid_dbg_pll2_fast;
    if (sdram_dbg_cal[SDRAM_282].win != 0xFFu) v |= 0x40u;
    if (sdram_dbg_cal[SDRAM_282].tap != 0xFFu) v |= 0x80u;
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
 * starts. Blocks ~0.8 s at boot.
 */
static void sdram_tap_load(uint8_t tap) {
    XREG(0xF5C1) = (XREG(0xF5C1) & 0xE0u) | (tap & 0x1Fu);
    XREG(0xF5CF) |= 0x80u;
    delay_10us(40u);
    XREG(0xF5CF) &= (uint8_t)~0x80u;
}

/* Test one tap: 1 = pass. The result is there within 0.5 ms; stock waits ~12 ms, we have always waited 24 at its clock */
static uint8_t sdram_tap_test(uint8_t tap) {
    sdram_tap_load(tap);
    XREG(0xF5C0) |= 0x01u;
    delay_ms(vid_dbg_pll2_fast ? 8u : 24u);
    return XREG(0xF5C0) & 0x01u;
}

/* Stock's fallback at 180 MHz: defaults, tap 0 */
static const __code regop_t sdram_default_table[] = {
    REG_CLR(0xF5E0, 0x70),
    REG_WR (0xF5C2, 0x20),
    REG_CLR(0xF5C3, 0x0F),
    REG_WR (0xF5D6, 0x03),
    REG_MOD(0xF5CF, 0x0F, 0x02),
    REG_END
};

/* Sweep at the SDRAM clock that is set now (vid_dbg_pll2_fast) */
static void video_sdram_calibrate(void) {
    uint8_t tap, pass = 0u, lead = 0u, start = 0u, len = 0u, best_start = 0u, best_len = 0u;
    __xdata sdram_cal_t *cal = &sdram_dbg_cal[vid_dbg_pll2_fast];

    for (tap = 0u; tap < 32u; tap++) {
        pass >>= 1;
        if (sdram_tap_test(tap)) {
            pass |= 0x80u;
            if (start == 0u) lead++;               /* run that starts at tap 0 */
            len++;
        } else {
            if (len > best_len) { best_start = start; best_len = len; }
            start = tap + 1u;
            len = 0u;
        }
        if ((tap & 7u) == 7u) cal->pass[tap >> 3] = pass;
    }
    /* A run that reaches tap 31 continues at tap 0 */
    len += lead;
    if (len > best_len) { best_start = start; best_len = len; }
    if (best_len > 32u) best_len = 32u;            /* every tap passed */
    cal->win = best_len;

    tap = 0xFFu;
    if (best_len) {
        tap = (best_start + (best_len >> 1)) & 0x1Fu;
        sdram_tap_load(tap);
    } else if (vid_dbg_pll2_fast == SDRAM_180) {
        run_table(sdram_default_table);
        sdram_tap_load(0u);
    }
    cal->tap = tap;
}

/*
 * Which tap at 210 MHz, and with the fast-sdram setting saved, is this chip fit for 282 MHz?
 * Without the setting the SDRAM never runs above 210 MHz, not even for the test. (A later "on" can't make up
 * for it: with an HDMI input the test is noise.) Chips differ, so 282 MHz has to be earned: at least SDRAM_WIN_MIN taps in a row pass there, and the middle one and two to each side of
 * it still do at 306 MHz. On the UltraSemi stick 20 of 32 taps pass at 210 MHz, 10 at 282, 9 at 306
 * and the last ones fail at ~335; the picture agreed with the test within one tap at 282 MHz.
 * Tap map at 210 MHz, in the state every stream runs in (gated pipeline brought back by
 * video_power_up, VPLL running, FRC set up but no HDMI input yet, so no FRC traffic). Changing PLL2 with the SDRAM up but idle gives the same
 * map as a new power-up. Blocks ~0.4 s at boot.
 */
void video_sdram_calibrate_fast(void) {
    __xdata sdram_cal_t *cal = &sdram_dbg_cal[SDRAM_282];
    uint8_t i, tap;

    if (settings_get(SETTING_FAST_SDRAM) == 1u) sdram_turbo = 1u;
    if (sdram_turbo || settings_get(SETTING_LOW_LATENCY) == VID_LAT_EXTREME) {
        cal->win = 0u;                       /* tested */
        if (video_pll2_rate(SDRAM_282)) {
            video_power_up(0x02u);
            video_sdram_calibrate();
            tap = cal->tap;
            cal->tap = 0xFFu;
            if (cal->win >= SDRAM_WIN_MIN && video_pll2_rate(SDRAM_306)) {
                cal->tap = tap;
                for (i = 0u; i < 15u; i++) { /* three times each */
                    if (!sdram_tap_test(tap - 2u + i % 5u)) cal->tap = 0xFFu;
                }
            }
        }
    }
    if (video_pll2_rate(SDRAM_210)) {        /* else the sweep would say nothing: the tap stays 0xFF */
        video_power_up(0x02u);               /* unless the test did */
        video_sdram_calibrate();
    }
    if (!vid_dbg_pwr_gated) video_power_down_now();   /* gated already: it would save 0xF003 as 0 */
    video_pll2_rate(SDRAM_180);              /* not locked: the next stream start sees it and tries again */
}

/* After a PLL2 rate change: the read tap calibrated for that clock (the 180 MHz one if no
 * tap passed at 210 MHz). 273 MHz is tested here, at the first stream that needs it, so no chip runs that fast without
 * being asked to: right after a power-up the sweep gives the same map as at boot, also with an HDMI input
 * (11 of 11). Blocks ~0.3 s. 0 = the chip isn't fit for this clock */
uint8_t video_sdram_tap_for_clock(void) {
    uint8_t tap;
    if (vid_dbg_pll2_fast == SDRAM_273) {
        if (sdram_dbg_cal[SDRAM_273].win == 0xFFu) video_sdram_calibrate();
        if (sdram_dbg_cal[SDRAM_273].win < SDRAM_WIN_MIN) return 0u;
    }
    tap = sdram_dbg_cal[vid_dbg_pll2_fast].tap;
    if (tap == 0xFFu) tap = sdram_dbg_cal[SDRAM_180].tap;
    sdram_tap_load((tap == 0xFFu) ? 0u : tap);   /* 0xFF: stock's fallback tap 0 */
    return 1u;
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
    delay_ms(1u);
    run_table(frc_power_table);
    delay_ms(80u);
    XREG(0xF5CF) &= (uint8_t)~0x20;     /* release refresh/write inhibit */

    /* 4. Pick the SDRAM read-capture delay tap (stock's sweep, not the 0xF5E0 BIST) */
    video_sdram_calibrate();

    run_table(frc_map_table);
    /* Buffer 1: 0x100000..0x1FFFFF (tear-free) or aliased to Buffer 0 (low-latency) */
    video_frc_apply_buffers();
    run_table(frc_start_table);
}

static const __code regop_t video_init_table[] = {
    /* Enable video pipeline clocks & release soft resets (keep F00B bit 6 for SDRAM init) */
    REG_WR (0xF003, 0xBF),
    REG_SET(0xF004, 0x01),
    REG_WR (REG_PCLK_DIV, 0x02), /* Output clock divider (480/3 = 160 MHz -> 1080p60 / 720p120) */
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

/* The packetizer stamps the headers with half the USB bus clock (usb_dbg_pll1_n), measured with uvcvideo's metadata.
 * The host asks before the stream starts, or while another mode runs: so nothing here may stay changed */
static const __code uint32_t header_hz[3] = { 125333333uL, 160000000uL, 154666667uL };

uint32_t video_header_clock(uint16_t width, uint32_t frame_interval_100ns, uint8_t is_mjpeg) {
    uint16_t w = match_in.w;
    uint32_t ival = cur_ival;
    uint8_t mj = cur_is_mjpeg, sd = sd_level, usb = usb_level, off = big_60_off, r;
    match_in.w = width;
    cur_ival = frame_interval_100ns;
    cur_is_mjpeg = is_mjpeg;
    video_allow_60();                        /* as the start of that stream does */
    video_want_fast(width);
    r = usb_level;
    big_60_off = off;
    match_in.w = w;
    cur_ival = ival;
    cur_is_mjpeg = mj;
    sd_level = sd;
    usb_level = usb;
    return header_hz[r];
}

void video_clock_init(void) {
    uint8_t i;
    for (i = 0u; i < sizeof(sdram_dbg_cal); i++) ((__xdata uint8_t *)sdram_dbg_cal)[i] = 0xFFu;   /* not tested */

    /* 1. Bring up PLL2 (video/SDRAM clock) and VPLL (320 MHz for default 1080p60) */
    pll_start(0xD120u, 0x02u, 0x02u, pll2_cfg);
    REG_PLL_PWR0 |= 0x04;
    REG_PLL_PWR1 |= 0x04;
    REG_PLL_RST  &= (uint8_t)~0x04;
    video_vpll_set(2u);

    /* 2. Pipeline clocks, 3. SDRAM & FRC (tear-free double-buffer until a host selects low-latency) */
    run_table(video_init_table);
    video_sdram_frc_init();
}
