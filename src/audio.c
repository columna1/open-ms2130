/* SPDX-License-Identifier: MIT */
#include "audio.h"
#include "audio_clock.h"
#include "video.h"
#include "hw.h"
#include "hdmirx.h"
#include "dwc3.h"
#include "usb_hid.h"
#include "ms2130_regs.h"
#ifdef BOARD_MS2130S
#include "watchdog.h"
#endif

static __bit audio_muted;
static __xdata uint8_t  audio_blank_mute;   /* blank with its audio (hid_cmd.c): 1 = the USB capture only, 2 = the analogue output too */
__bit audio_streaming;
static __xdata uint32_t audio_last_rate = 48000uL;
static __xdata uint8_t  audio_vol_db;      /* attenuation in dB, 0..40 */
static __xdata uint8_t  aud_wedge_ticks;
static __xdata uint8_t  aud_recover_holdoff;
#ifndef BOARD_MS2130S
static __xdata uint8_t  aud_hi_tries;      /* wedge recoveries tried above 48 kHz since the FIFO last ran */
#endif
static __xdata uint8_t  aud_health;
__xdata uint8_t aud_dbg_recovers;          /* RX audio FIFO wedge recoveries */

/* 0xF0A3 gain for 0..40 dB attenuation: round(256 * 10^(-dB/20)), 0 dB = 0xFF (unity) */
static const __code uint8_t audio_vol_gain[41] = {
    255, 228, 203, 181, 162, 144, 128, 114, 102, 91,
    81, 72, 64, 57, 51, 46, 41, 36, 32, 29,
    26, 23, 20, 18, 16, 14, 13, 11, 10, 9,
    8, 7, 6, 6, 5, 5, 4, 4, 3, 3, 3
};


#define ASRC_OUT_RATE 192000uL

#ifdef BOARD_MS2130S
/* The S has no resampler at 0xF841 (stock never sets one up), and its receiver audio clock
 * comes from the 0xFC00 PLL, which the MS2130 uses for the TMDS clock. */
#else
static __xdata uint8_t asrc_bypassed;

/*
 * Program MS2130 hardware audio resampler (0xF841..0xF847).
 * Writes input rate (e.g. 48,000 Hz = 0x00BB80) to 0xF842..0xF844 and
 * 192,000 (0x02EE00 = 48 kHz * 4 B/frame) to 0xF845..0xF847.
 */
static void audio_asrc_configure(uint32_t in_rate_hz) {
    XREG16(REG_ASRC_IN_RATE)    = (uint16_t)in_rate_hz;
    XREG(REG_ASRC_IN_RATE + 2u) = (uint8_t)(in_rate_hz >> 16);

    XREG16(REG_ASRC_OUT_RATE)    = (uint16_t)ASRC_OUT_RATE;
    XREG(REG_ASRC_OUT_RATE + 2u) = (uint8_t)(ASRC_OUT_RATE >> 16);

    asrc_bypassed = 0u;
    XREG(REG_ASRC_CTRL) = (XREG(REG_ASRC_CTRL) | 0x01u) & (uint8_t)~0x08u; /* ASRC active */
}

/*
 * 48 kHz passes the ASRC unchanged (0xF841 bit 3) while the device clock follows the source's (src_*).
 * With the ASRC on, every quarter sample of drift between the two clocks is a burst of steps between
 * two output phases, up to -18 dB of an 8 kHz tone, 5 to 20 times a second: audible as crackling.
 * Without it and without the clock lock, a sample is lost or repeated with every sample of drift.
 */
void audio_asrc_bypass(uint8_t on) {
    if (on == asrc_bypassed) return;
    asrc_bypassed = on;
    if (on) XREG(REG_ASRC_CTRL) |= 0x08u;
    else    XREG(REG_ASRC_CTRL) &= (uint8_t)~0x08u;
}
#endif

/* Standard rates, each used below its limit (Hz). No smaller units: this runs in the 10 Hz poll, and one
 * more 32-bit division made it long enough for the 2560x1440 genlock to miss output VSYNCs */
static const __code struct { uint32_t below, rate; } audio_rates[] = {
    { 38000uL, 32000uL }, { 46000uL, 44100uL }, { 68000uL, 48000uL }, { 92000uL, 88200uL },
    { 136000uL, 96000uL }, { 184000uL, 176400uL }, { 0uL, 192000uL }
};
#define AUDIO_RATES_LAST (sizeof(audio_rates) / sizeof(audio_rates[0]) - 1u) /* anything above */

#ifndef BOARD_MS2130S
__xdata uint32_t acr_cts, acr_n, acr_khz;
#endif

/* HDMI_PDEC_ACR_CTS or _N: 20 bits */
static uint32_t audio_read_acr(uint16_t reg) {
    return dwc_hdmi_read32(reg) & 0x000FFFFFuL;
}

static uint32_t audio_detect_hdmi_rate(void) {
    static __xdata uint32_t n;               /* fixed: it would spill into internal RAM */
    uint32_t cts = audio_read_acr(HDMI_PDEC_ACR_CTS);
    uint32_t clk_rate;
    uint32_t tmds_khz;
    uint32_t cts_div16;
    uint32_t fs_hz;
    uint8_t  i = 0u;

    n = audio_read_acr(HDMI_PDEC_ACR_N);
    clk_rate = dwc_hdmi_read32(HDMI_CKM_RESULT) & 0xFFFFuL;
#ifndef BOARD_MS2130S
    acr_cts = 0uL;
#endif
    if (cts < 1000uL || n < 100uL || clk_rate < HDMI_CLK_RAW_MIN) {
        return 48000uL;
    }

    /*
     * Overflow-safe 32-bit HDMI ACR formula:
     *   tmds_khz = (clk_rate * 375) >> 6        (<= 300,000)
     *   fs_hz = (tmds_khz * 1000 * N) / (128 * CTS)
     *         = (((tmds_khz * 125) / (CTS >> 4)) * N) >> 8
     */
    tmds_khz  = (clk_rate * 375uL) >> 6;
#ifndef BOARD_MS2130S
    acr_cts   = cts;
    acr_n     = n;
    acr_khz   = tmds_khz;
#endif
    cts_div16 = cts >> 4;
    fs_hz     = (tmds_khz * 125uL) / cts_div16;
    video_genlock_poll();                    /* a 32-bit division takes ~0.3 ms */
    fs_hz     = (fs_hz * n) >> 8;

    while (i < AUDIO_RATES_LAST && fs_hz >= audio_rates[i].below) i++;
    return audio_rates[i].rate;
}

/* HDMI RX audio FIFO reset & audio wrapper clock */
static void audio_fifo_hold(void) {
    dwc_hdmi_mod32(HDMI_AUD_FIFO_CTRL, 0x00000001uL, 0x00000001uL);
    XREG(0xFC3B) &= (uint8_t)~0x01;
}

static void audio_fifo_release(void) {
    dwc_hdmi_mod32(HDMI_AUD_FIFO_CTRL, 0x00000001uL, 0x00000000uL);
    XREG(0xFC3B) |= 0x01;
}

#ifndef BOARD_MS2130S    /* it has audio_s_clock_set() */
/*
 * The receiver's PLL at 0xFC00..0xFC10 also clocks its audio FIFO, and what it needs depends on the
 * sample rate. Measured on an MS2131 with 1080p60 and 2560x1440p60 (148.5 and 241.5 MHz):
 *   32 / 44.1 / 48 kHz    0xFC05 = 06, 0xFC08 = 00, 0xFC00 = 6x
 *   88.2 / 96 kHz         0xFC05 = 05, 0xFC08 = 80, 0xFC00 = 3x
 *   176.4 / 192 kHz       0xFC05 = 04, 0xFC08 = 40, 0xFC00 = 1x   (not tried on hardware, and not
 *                         supported: nothing says the resampler takes them. Health b1 is set)
 * With the first row, 88.2 kHz and up wedge the FIFO (0xE27C = 0x1D, see audio_poll_rate()); with
 * the second, 96 kHz plays at the right pitch and level and the picture stays locked.
 * Up to 48 kHz the values used to follow the TMDS clock (04/40 below 50 MHz, 05/80 below 100 MHz).
 * Below 50 MHz that is wrong on both chips: with 04/40, 48 kHz at 480p was disturbed in every
 * recording on an MS2131 (0.5 to 3 s of 8 s) and distorted and off pitch on an MS2130 (with a
 * Raspberry Pi 5 as the source; another MS2130 with a laptop was clean), and clean with the first
 * row written in its place, picture and link error counters unchanged. So the first row is used
 * there on both. On the MS2131 it is used below 100 MHz as well (05/80 was no better at 720p60);
 * the MS2130 keeps 05/80 in that band, where its audio measured clean.
 * 0xFC16 reads 7 with a setting that fits the rate, 3 with the first row at 48 kHz and 1 when wedged.
 * The steps are the ones of every lock, and take as long (delay_ms_approx(10u): it serves USB, but
 * the genlock isn't polled meanwhile). A lock writes the setting for up to 48 kHz, where and as it
 * always did; a higher rate found after it, or later, brings its own (audio_update_rate()).
 */
static __xdata uint8_t aud_pll_cls;    /* what the PLL is set for: 0 = up to 48 kHz, 1 = 88.2 / 96, 2 = 176.4 / 192 */
static __xdata uint8_t aud_pll_band;   /* TMDS band of the last lock (0 < 50 MHz, 1 < 100 MHz, 2 above) */
static __xdata uint8_t aud_cls_seen;   /* class of the rate at the last poll */
static const __code uint8_t aud_pll_fc08[3] = { 0x40u, 0x80u, 0x00u };
static const __code uint8_t aud_pll_fc00[3] = { 0x67u, 0x37u, 0x17u };

static void audio_pll_set(void) {
    uint8_t k = aud_pll_band;

    if (aud_pll_cls) k = 2u - aud_pll_cls;
#ifdef BOARD_MS2131
    else k = 2u;                    /* by the rate alone: see above */
#else
    else if (k == 0u) k = 2u;       /* below 50 MHz 04/40 distorts 48 kHz here as well */
#endif
    XREG(0xFC01) &= (uint8_t)~0x40; /* Clear PHY powerdown bit 6 */
    XREG(0xFC00) |= 0x07;           /* Assert PHY PLL reset */
    XREG(0xF063) &= (uint8_t)~0x04;
    XREG(0xFC01) &= (uint8_t)~0x02;
    XREG(0xFC00)  = aud_pll_fc00[aud_pll_cls];
    XREG(0xFC02)  = 0xD0;
    XREG(0xFC03)  = 0x20;
    XREG(0xFC04)  = 0x10;
    XREG(0xFC05)  = 0x04u + k;
    XREG(0xFC06)  = 0x01;
    XREG(0xFC07)  = 0x20;
    XREG(0xFC08)  = aud_pll_fc08[k];
    XREG(0xFC0F)  = 0x00;
    XREG(0xFC00) &= (uint8_t)~0x07; /* Release PHY PLL reset */
    delay_ms_approx(10u);
    XREG(0xF063) |= 0x14;
    XREG(0xFC01) |= 0x02;
    XREG(0xFC10)  = 0x01;
}

/* First step of a lock or relock. The audio FIFO is in reset from here until audio_on_hdmi_lock(),
 * which follows every lock: a source that is at 88.2 kHz or more doesn't run it on this setting */
void audio_rx_pll_lock(uint8_t band) {
    audio_fifo_hold();
    aud_pll_band = band;
    aud_pll_cls = 0u;
    audio_pll_set();
}

/*
 * Follow the source's sample rate. held: the caller has the FIFO in reset, and it is released here.
 * A rate of another class gets its PLL setting with the FIFO in reset: written under a FIFO that
 * is already wedged, the setting alone doesn't get it going again. From the poll (!held) only once
 * two polls in a row found that class: a CTS left over from another video mode or one bad read is
 * no rate change, and nothing follows it. The FIFO runs that poll longer on the old setting.
 */
static uint32_t audio_update_rate(uint8_t held) {
    uint32_t rate = audio_detect_hdmi_rate();
    uint8_t  cls  = (uint8_t)(rate >> 16);   /* 0x00BB80, 0x017700, 0x02EE00: 0, 1, 2 */

    if (cls != aud_pll_cls) {
        if (!held) {
            if (cls != aud_cls_seen) {
                aud_cls_seen = cls;
                return audio_last_rate;
            }
            audio_fifo_hold();
        }
        aud_pll_cls = cls;
        aud_hi_tries = 0u;
        audio_pll_set();
        held = 1u;
    }
    aud_cls_seen = cls;
    if (held) {
        delay_ms_approx(2u);
        audio_fifo_release();
    }
    if (rate != audio_last_rate) {
        audio_last_rate = rate;
        audio_asrc_configure(rate);
    }
    return rate;
}
#endif

#ifdef BOARD_MS2130S
__xdata uint8_t  aud_dbg_clk;       /* receiver audio clock mode (audio_s_clock_mode), 0 = no audio packets yet */
__xdata uint8_t  aud_dbg_clk_sts;   /* 0xFC16 after that, 7 = locked */

/* Multiplier and range of the receiver audio clock for the current ACR packets, 0 = none yet
 * (stock 0x8DCB, 0x996C) */
static uint8_t audio_s_clock_mode(uint32_t rate) {
    static __xdata uint32_t cts, n;
    uint8_t mode;
    cts = audio_read_acr(HDMI_PDEC_ACR_CTS);
    n   = audio_read_acr(HDMI_PDEC_ACR_N);
    if (!cts || !n) return 0u;
    mode = (rate <= 48000uL) ? 0x80u : (rate <= 96000uL) ? 0x40u : 0x20u;
    if (2uL * (n + n / 100uL) < cts) mode |= 1u;
    return mode;
}

static void audio_s_clock_set(uint8_t mode) {
    uint16_t count = (uint16_t)(mode & 0xE0u) << ((mode & 1u) ? 1 : 2);

    if (mode & 1u) XREG(0xF062) &= (uint8_t)~0x10u;
    else           XREG(0xF062) |= 0x10u;
    XREG(0xFC01) &= (uint8_t)~0x40u;
    XREG(0xFC00) |= 0x07u;
    XREG(0xF063) &= (uint8_t)~0x04u;
    XREG(0xFC01) &= (uint8_t)~0x02u;
    XREG(0xFC08) = (uint8_t)count;
    XREG(0xFC00) = (XREG(0xFC00) & 0x0Fu) | ((count == 64u) ? 0x10u : (count == 128u) ? 0x30u : 0x60u);
    XREG(0xFC03) = 0x20u;
    XREG(0xFC05) = (mode & 0x80u) ? 6u : (mode & 0x40u) ? 5u : 4u;
    XREG(0xFC07) &= (uint8_t)~0x20u;
    XREG(0xFC0F) = 0u;
    XREG(0xFC00) &= (uint8_t)~0x07u;
    delay_ms_approx(1u);
    XREG(0xF063) |= 0x14u;
    XREG(0xFC01) |= 0x02u;
    XREG(0xFC10) = 0x01u;
}

/* Stock 0xB8E8, then the 48 kHz 16-bit stereo setup of its USB audio interface */
static const __code regop_t audio_init_table[] = {
    REG_SET(0xF061, 0x50),
    REG_WR (0xF084, 0x40),
    REG_WR (0xF085, 0x71),
    REG_WR (0xF086, 0x02),
    REG_CLR(0xF061, 0x30),
    REG_SET(0xF061, 0x20),
    REG_SET(0xF0B9, 0x10),
    REG_SET(0xF0BA, 0x32),
    REG_SET(0xF0BB, 0x54),
    REG_SET(0xF0B1, 0xF3),
    REG_WR (0xF0B2, 0x0F),
    REG_WR (0xF0B3, 0x00),
    REG_WR (0xF0B4, 0xFF),
    REG_WR (0xF0B5, 0x1F),
    REG_WR (0xF0B6, 0xDF),
    REG_WR (0xF0B8, 0x1F),
    REG_CLR(0xF0B1, 0x02),
    REG_MOD(0xF0B0, 0xF4, 0x01),    /* 16 bit, stereo, no mute from before a restart */
    REG_WR (0xD2A2, 0x08),          /* use the level in 0xD2A3 (09 = full, as stock) */
    REG_WR (0xD2A4, 0x09),
    REG_WR (0xD2A6, 0x09),
    REG_MOD(0xD28E, 0x03, 0x02),
    REG_CLR(0xF00D, 0x04),
    REG_WR (0xF025, 0x40),
    REG_WR (0xF026, 0x71),
    REG_WR (0xF027, 0x02),
    REG_SET(0xF00D, 0x04),
    REG_END
};
#endif

#ifndef BOARD_MS2130S
static const __code regop_t audio_init_table[] = {
    /* 1. Initialize MS2130 audio I2S/FIFO bridge (0xF0A0..0xF0B6) */
    REG_SET(0xF0B1, 0xF3),
    REG_WR (0xF0B2, 0x0F),
    REG_WR (0xF0B3, 0x00),
    REG_WR (0xF0B4, 0xFF),
    REG_WR (0xF0B5, 0x1F),
    REG_WR (0xF0B6, 0xDF),
    REG_CLR(0xF0B1, 0x02),
    REG_CLR(0xF0B0, 0x04),                  /* a blank's mute from before a restart (the register keeps it) */
    REG_SET(0xF0B0, 0x01),

    REG_WR (0xF0A0, 0x09),
    REG_WR (0xF0A1, 0x80),
    REG_WR (0xF0A2, 0x08),         /* bit 3 must stay set (0 = silent) */
    REG_WR (REG_AUD_GAIN, 0xFF),   /* 0 dB */
    REG_WR (0xF0A4, 0x08),
    REG_WR (0xF0A5, 0x00),

    /* 2. Enable audio clocks & HDMI->USB audio routing */
    REG_SET(0xF00D, 0x04),
    REG_SET(0xF061, 0x40),
    REG_SET(0xF098, 0x11),
    REG_WR (0xF084, 0x40),
    REG_WR (0xF085, 0x71),
    REG_WR (0xF086, 0x02),
    REG_END
};
#endif

/* What a stream leaves in the USB SRAM, the next one sends in its first two packets */
static void audio_clear(void) {
    static __xdata uint16_t a;
    a = DWC3_DMA_AUDIO_BUF;
    do {                                 /* 49 samples at most in a packet */
        dwc3_mem_write32(a, 0uL);
        dwc3_mem_write32(a + (DWC3_DMA_AUDIO_BUF1 - DWC3_DMA_AUDIO_BUF), 0uL);
        a += 4u;
    } while ((uint8_t)a != 200u);
}

void audio_init(void) {
    run_table(audio_init_table);
#ifdef BOARD_MS2130S
    XREG(0xD2A3) = (uint8_t)~audio_vol_gain[audio_vol_db];
#endif

    /* 3. Stop hardware audio packetizer and zero ping-pong SRAM */
    XREG(REG_AUD_PKT_CTRL) = AUD_PKT_STOP;
    audio_clear();

#ifndef BOARD_MS2130S
    /* 4. Configure default 48 kHz HDMI audio -> 48 kHz UAC ASRC */
    audio_asrc_configure(48000uL);
#endif

    /* 5. Timer tick */
    aclk_timer();
#ifdef BOARD_MS2130S
    wd_init();
    if (wd_rec[2] >= WD_MAX_RESTARTS) return;   /* keeps restarting: leave it to the user */
#endif
    TR0 = 1;
    ET0 = 1;
    EA = 1;
}

#ifdef BOARD_MS2130S
/* With the RX audio FIFO in reset: set the clock for the source's rate, then release the FIFO */
static void audio_s_rate_clock(void) {
    uint8_t mode = audio_s_clock_mode(audio_detect_hdmi_rate());
    audio_s_clock_set(mode ? mode : 0x81u);
    aud_dbg_clk = mode;
    delay_ms_approx(10u);
    aud_dbg_clk_sts = XREG(0xFC16) & 0x07u;
    audio_fifo_release();
    audio_last_rate = audio_detect_hdmi_rate();
}
#endif

static void audio_rx_mute(uint8_t on) {
    dwc_hdmi_mod32(HDMI_AUD_MUTE_CTRL, HDMI_AUD_MUTE_MASK, on ? HDMI_AUD_MUTE_MASK : 0uL);
}

void audio_on_hdmi_lock(void) {
    /* Mute HDMI RX audio during FIFO reset pulse to prevent clicks/pops on mode switches.
     * Keep the MS2130 ASRC (0xF841), I2S bridge (0xF0B1), and 0xF100 packetizer running
     * continuously so DWC3 Isoch IN EP 5 never starves or loses TRB ring phase. */
    audio_rx_mute(1u);

    /* Pulse HDMI RX audio FIFO reset & enable audio wrapper clock. Within the pulse: detect the
     * HDMI ACR sample rate and set the PLL for it if it needs another setting. After it: update
     * the ASRC, only if the rate actually changed */
    audio_fifo_hold();
#ifdef BOARD_MS2130S
    audio_s_rate_clock();
#else
    audio_update_rate(1u);
#endif

    /* Cleanly tear down EP 5 + 0xF100 so DWC3 re-arms with a fresh TRB ring & uframe
     * on the next XFERNOTREADY (~1 ms later), preventing silent 0-byte Isoch stalls
     * after cross-band TMDS PHY relocks (e.g. 1080p <-> 480p). */
    if (audio_streaming) {
        audio_stream_stop();
    }

    /* Release the RX mute bits again (UAC mute is the 0xF0A3 gain, see audio_set_mute) */
    audio_rx_mute(0u);
}

void audio_on_hdmi_unlock(void) {
#ifndef BOARD_MS2130S
    src_reset();
#endif
    /* Mute HDMI RX audio output while no signal so there is no static/noise */
    audio_rx_mute(1u);
}

#ifdef BOARD_MS2130S
/* The divisions behind the rate and clock mode take too long to do at every poll (see
 * hdmirx_poll): only when N changed, or CTS or the link clock moved by more than 1/128 */
static __xdata uint32_t rate_cts, rate_n, rate_clk;
static __xdata uint32_t rate_hz = 48000uL;
static __xdata uint8_t  rate_mode;

static uint8_t rate_near(uint32_t a, uint32_t b) {
    return u32_abs_diff(a, b) <= (b >> 7);
}

static void audio_rate_update(void) {
    static __xdata uint32_t cts, n, clk;
    cts = audio_read_acr(HDMI_PDEC_ACR_CTS);
    n   = audio_read_acr(HDMI_PDEC_ACR_N);
    clk = dwc_hdmi_read32(HDMI_CKM_RESULT) & 0xFFFFuL;
    if (n == rate_n && rate_near(cts, rate_cts) && rate_near(clk, rate_clk)) return;
    rate_cts = cts;
    rate_clk = clk;
    rate_n = n;
    rate_hz = audio_detect_hdmi_rate();
    rate_mode = audio_s_clock_mode(rate_hz);
}
#endif

uint8_t audio_poll_rate(void) {
#ifdef BOARD_MS2130S
    uint32_t rate;
#else
    uint32_t rate = audio_update_rate(0u);
#endif
    uint16_t fill;
    uint8_t  sts;

#ifdef BOARD_MS2130S
    audio_rate_update();
    rate = rate_hz;
    audio_last_rate = rate;
    /* the source's audio started or changed rate: the clock must follow */
    if (rate_mode && rate_mode != aud_dbg_clk) {
        audio_on_hdmi_lock();
        return 0u;
    }
#else
    video_genlock_poll();                    /* that took ~0.4 ms */
    src_measure(rate);
    video_genlock_poll();
#endif
    if (aud_recover_holdoff) aud_recover_holdoff--;
    fill = (uint16_t)(dwc_hdmi_read32(HDMI_AUD_FIFO_FILL) & 0xFFFFuL);
    sts  = XREG(HDMI_AUD_FIFO_STS);
#ifdef BOARD_MS2130S
    aud_health = (rate > 48000uL) ? 0x02u : 0u;
#else
    aud_health = (aud_pll_cls > 1u) ? 0x02u : 0u;
#endif

    /* If HDMI RX audio FIFO latched full/overflowed (e.g. cold boot into 480p),
     * pulse FIFO reset cleanly so audio recovers automatically within ~100 ms. */
    if (fill >= 0x01F0u) {
        aud_wedge_ticks = 0u;
        audio_on_hdmi_lock();
        return 0u;
    }

    /*
     * Wedged RX audio FIFO: sample packets arrive (PDEC_AUD_STS bit 7) but the FIFO stays
     * empty with its under/overflow flags latched (0xE27C = 0x1D instead of 0x06). A
     * rate the PLL setting doesn't fit does this (see audio_pll_set()), and it stays
     * wedged after the source goes back to 48 kHz. FIFO reset, DMI resets, mute and ASRC
     * toggles don't clear it; re-running the RX PHY CDR init does (it costs a video
     * glitch), so only try after ~0.5 s, at most every ~3 s. Above 48 kHz the rate was
     * running for up to two polls before the setting followed it, so the FIFO may be wedged
     * by then: twice at most there, until it has run (not tried on hardware).
     */
    if ((XREG(HDMI_PDEC_AUD_STS) & 0x80u) && fill == 0u && (sts & 0x18u)) {
        aud_health |= 0x01u;
#ifdef BOARD_MS2130S
        if (rate <= 48000uL && !aud_recover_holdoff && ++aud_wedge_ticks >= 5u) {
#else
        if ((!aud_pll_cls || aud_hi_tries < 2u) && !aud_recover_holdoff && ++aud_wedge_ticks >= 5u) {
#endif
            aud_wedge_ticks = 0u;
            aud_recover_holdoff = 30u;
            aud_dbg_recovers++;
#ifndef BOARD_MS2130S
            aud_hi_tries++;
#endif
            return 1u;
        }
    } else {
        aud_wedge_ticks = 0u;
#ifndef BOARD_MS2130S
        if (fill) aud_hi_tries = 0u;
#endif
    }
    return 0u;
}


__xdata uint8_t aud_dbg_end_timeouts; /* EP 5 End Transfers that never completed */
static __xdata uint8_t aud_ending_ticks;

#ifdef BOARD_MS2130S
/*
 * The stream can stop without any event: both TRBs ready, the last command an Update Transfer
 * from the packetizer, and no packet leaves. Seen under heavy control traffic, after minutes;
 * the cause is not known, and another Update Transfer did not help. The packetizer then no longer
 * writes its buffer, which it otherwise does every 2 ms. If a sample word is the same at two
 * polls, flip its lowest bit (a steady tone or silence can look the same too). If that is still
 * there at the next poll, nothing moves: restart the stream.
 */
__xdata uint8_t aud_dbg_stalls;        /* stalls found, each restarts the stream */
static __xdata uint32_t stall_word;
static __xdata uint8_t  stall_mark;    /* 1 = stall_word is our changed sample */

#define STALL_ADDR (DWC3_DMA_AUDIO_BUF + 0x40u)

void audio_stall_poll(void) {
    static __xdata uint32_t w;
    if (!audio_streaming || !dwc3_ep_isoch_in_is_active()) {
        stall_mark = 0u;
        return;
    }
    w = dwc3_mem_read32(STALL_ADDR);
    if (w != stall_word) {
        stall_word = w;
        stall_mark = 0u;
    } else if (stall_mark) {
        aud_dbg_stalls++;
        stall_mark = 0u;
        audio_stream_stop();        /* the next XferNotReady starts it again */
    } else {
        stall_mark = 1u;
        stall_word = w ^ 1uL;
        dwc3_mem_write32(STALL_ADDR, stall_word);
    }
}
#endif

void audio_watchdog_poll(void) {
#ifndef BOARD_MS2130S
    aclk_poll();
#endif
    /* EP 5 End Transfer is issued async (CmdIOC). If its EPCMDCMPLT never arrives
     * within ~500 ms, drop the pending state so audio can re-arm below. */
    if (dwc3_ep_isoch_in_is_ending()) {
        if (++aud_ending_ticks >= 5u) {
            aud_ending_ticks = 0u;
            aud_dbg_end_timeouts++;
            dwc3_ep_isoch_in_force_end_done();
        } else {
            return;
        }
    } else {
        aud_ending_ticks = 0u;
    }
    /* Self-healing safety net (runs at ~10 Hz regardless of HDMI lock): if host
     * has UAC alt 1 active but Isoch EP 5 is idle (e.g. missed XFERNOTREADY or
     * transient Bus Expiry), reset EP 5 via CLEARSTALL so DWC3 fires a fresh
     * 16-bit uFrame XFERNOTREADY on the next 1 ms poll. */
    if (usb_hid_audio_alt() == 1u && !dwc3_ep_isoch_in_is_active()) {
        dwc3_ep_cmd0(DWC3_EP_ISOCH_IN_PHYS, DWC3_DEPCMD_CLEARSTALL);
    }
}

void audio_stream_start(uint16_t cur_uframe) {
    if (audio_streaming) return;
    if (dwc3_ep_isoch_in_is_ending()) return;

    audio_streaming = 1u;
    aclk_restart();

    /* 1. Reset & configure Hardware Audio Packetizer (0xF100..0xF109) */
    XREG16(REG_PKT_EVT_BASE_L) = DWC3_DMA_EVT_BUF;
    XREG(REG_AUD_PKT_CTRL)     = AUD_PKT_STOP;

    XREG16(REG_AUD_PKT_BASE_L) = DWC3_DMA_AUDIO_BUF;
    XREG16(REG_AUD_PKT_SIZE_L) = DWC3_DMA_AUDIO_SIZE; /* two halves */
    XREG16(REG_AUD_PKT_LEN_L)  = AUDIO_PKT_LEN;
    XREG16(REG_AUD_PKT_TRB_L)  = DWC3_DMA_AUDIO_TRB;

    /* 2. Pre-populate circular 3-TRB Isochronous ring in DWC3 SRAM while 0xF100=0 */
    dwc3_ep_isoch_in_prepare_hw_ring();

    /* 3. Enable hardware audio packetizer & immediately kick Isoch DEPSTRTXFER */
#ifdef BOARD_MS2130S
    XREG(0xF0B1) |= 0x02u;               /* restart the FIFO, as stock at each start */
    XREG(0xF0B1) &= (uint8_t)~0x02u;
    XREG(0xF0B0) |= 0x09u;
#endif
    XREG(REG_AUD_PKT_CTRL) = AUD_PKT_RUN;
    dwc3_ep_isoch_in_kick_hw_ring(cur_uframe);
    if (!dwc3_ep_isoch_in_is_active()) {
        /* DEPSTRTXFER failed (e.g. Bus Expiry): reset state so next XFERNOTREADY retries */
        audio_streaming = 0u;
        XREG(REG_AUD_PKT_CTRL) = AUD_PKT_STOP;
    }
}

void audio_stream_stop(void) {
    audio_streaming = 0u;
    XREG(REG_AUD_PKT_CTRL) = AUD_PKT_STOP;
    dwc3_ep_isoch_in_stop();
    audio_clear();
}

void audio_on_xfer_complete(void) {
    /* Isoch IN transfer ended (e.g. missed microframe during TMDS band switch):
     * clear state so the next XFERNOTREADY cleanly re-arms EP 5 + 0xF100. */
    dwc3_ep_isoch_in_on_xfer_complete();
    audio_streaming = 0u;
    XREG(REG_AUD_PKT_CTRL) = AUD_PKT_STOP;
}

void audio_on_xfer_not_ready(uint16_t cur_uframe) {
    /*
     * A transfer starts up to 2 ms after its command, and the host's poll in between raises another event. That
     * is no starved stream: ending the transfer for it ended every restart before its first packet, until a
     * control request happened to shift the timing. Without one the sound was gone for minutes, or the recording
     * broke off (Linux waits 0.55 s for sound).
     */
    if (dwc3_ep_isoch_in_before_start(cur_uframe)) return;
    if (audio_streaming) {
        /* Active Isoch ring expired/starved (e.g. during 32 ms cross-band TMDS PHY relock):
         * cleanly issue DEPENDXFER so the next XFERNOTREADY (~1 ms later) re-arms EP 5
         * with a fresh TRB ring and current microframe. */
        audio_stream_stop();
    } else {
        audio_stream_start(cur_uframe);
    }
}

/* The hardware gain that belongs to the mute, blank and volume settings: 0 = silent, 0xFF = 0 dB */
#ifdef BOARD_MS2130S
#ifdef BOARD_MS2131S
#define BLANK_MUTES_GAIN 2u     /* the 3.5 mm output comes after this gain: a blanked capture alone leaves it on */
#else
#define BLANK_MUTES_GAIN 1u
#endif
uint8_t audio_get_gain(void) {
    return (audio_muted || audio_blank_mute >= BLANK_MUTES_GAIN) ? 0u : audio_vol_gain[audio_vol_db];
}
#endif

static void audio_apply_gain(void) {
#ifdef BOARD_MS2130S
    XREG(0xD2A3) = (uint8_t)~audio_get_gain();      /* attenuation: out = in x (256 - v) / 256 */
#ifdef BOARD_MS2131S
    /* That is the HDMI audio, before the mic and line-in are mixed in: this silences all that goes to USB */
    if (audio_muted || audio_blank_mute) XREG(0xF0B0) |= 0x04u;
    else XREG(0xF0B0) &= (uint8_t)~0x04u;
#endif
#else
    XREG(REG_AUD_GAIN) = (audio_muted || audio_blank_mute == 2u) ? 0u : audio_vol_gain[audio_vol_db];
#endif
}

void audio_set_mute(uint8_t muted) {
    /* The 0xE260 bits 10:1 "mute" doesn't silence the UAC path (audio passed unchanged
     * with 0xE260 = 0x7FF), so UAC mute zeroes the 0xF0A3 gain instead. */
    audio_muted = muted ? 1u : 0u;
    audio_apply_gain();
}

uint8_t audio_get_mute(void) {
    return audio_muted;
}

/*
 * Silence for a blanked capture, on top of the host's own mute. 0xF0B0 bit 2 zeroes the samples on their
 * way to USB and leaves the analogue output alone (measured: exact zeros in the capture, the jack unchanged).
 * mode 2 (HDMI OUT is blanked as well) also takes the gain to 0, which silences the analogue output too.
 * The S boards do both in audio_apply_gain(). The MS2130S has neither output and only uses its gain.
 */
void audio_set_blank_mute(uint8_t mode) {
    audio_blank_mute = mode;
#ifndef BOARD_MS2130S
    if (mode) XREG(0xF0B0) |= 0x04u;
    else XREG(0xF0B0) &= (uint8_t)~0x04u;
#endif
    audio_apply_gain();
}

#ifdef BOARD_MS2131      /* for its codec_tick(): on the MS2131S 0xF0B0 mutes the mic too */
uint8_t audio_is_silent(void) {
    return (audio_muted || audio_blank_mute == 2u) ? 1u : 0u;
}
#endif

void audio_set_volume(int16_t vol) {
    /* round to whole dB (vol is <= 0 in 1/256 dB) and clamp to 0..40 dB attenuation */
    if (vol >= 0) audio_vol_db = 0u;
    else if (vol <= AUDIO_VOL_MIN) audio_vol_db = (uint8_t)(-AUDIO_VOL_MIN / 256);
    else audio_vol_db = (uint8_t)((uint16_t)(128 - vol) >> 8);
    audio_apply_gain();
}

int16_t audio_get_volume(void) {
    return (int16_t)(-(int16_t)audio_vol_db * 256);
}

#ifndef BOARD_MS2130S
uint8_t audio_get_gain(void) {
    return XREG(REG_AUD_GAIN);
}
#endif

uint8_t audio_get_health(void) {
    return aud_health;
}

uint8_t audio_get_fifo_sts(void) {
    return XREG(HDMI_AUD_FIFO_STS);
}

uint32_t audio_get_rate(void) {
    return audio_last_rate;
}

uint8_t audio_is_streaming(void) {
    return audio_streaming;
}
