/* SPDX-License-Identifier: MIT */
#include "audio.h"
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
static __bit audio_streaming;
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
static void audio_asrc_bypass(uint8_t on) {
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
static __xdata uint32_t acr_cts, acr_n;      /* as last read by audio_detect_hdmi_rate() */
static __xdata uint32_t acr_khz;             /* TMDS clock */
#endif

/* HDMI_PDEC_ACR_CTS or _N: 20 bits */
static uint32_t audio_read_acr(uint16_t reg) {
    return dwc_hdmi_read32(reg) & 0x000FFFFFuL;
}

static uint32_t audio_detect_hdmi_rate(void) {
    uint32_t cts = audio_read_acr(HDMI_PDEC_ACR_CTS);
    uint32_t n   = audio_read_acr(HDMI_PDEC_ACR_N);
    uint32_t ckm = dwc_hdmi_read32(HDMI_CKM_RESULT);
    uint32_t clk_rate = ckm & 0xFFFFuL;
    uint32_t tmds_khz;
    uint32_t cts_div16;
    uint32_t fs_hz;
    uint8_t  i = 0u;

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

/*
 * Audio clock servo. The device's 48 kHz audio clock (0xF084..0xF086 divider, N/M with
 * N = 0xF084, M = 0xF086[1:0]:0xF085, 64/625 nominal) is crystal derived and runs a few
 * ppm off the host's USB frame clock (+36 ppm on the test rig). Nothing in the audio path
 * absorbs that: a FIFO after the ASRC fills from the stream start (~181 samples of slack)
 * and then drops one sample every 1 / (48000 x offset). The servo measures crystal time
 * (the 0xF051 tick) against DSTS.SOFFN, integrates samples produced minus samples consumed
 * since the stream start, and picks the N/M pair nearest to -gain x (low-passed error), so
 * the FIFO settles a few dozen samples from its start level. The SOFFN edge is timestamped,
 * so readings are exact to one tick (~22 samples), which the low-pass averages out; the
 * error itself is a difference of absolute counts and doesn't accumulate readout error.
 *
 * That moves the device clock away from the source's, which costs quality in the ASRC. So with 48 kHz
 * input the device clock follows the source instead (src_*), the ASRC is bypassed, and single USB
 * packets of 47 or 49 samples take up the difference to the host (pkt_*). The servo above remains for
 * 32 / 44.1 kHz, and while the source's rate can't be measured.
 */
static __xdata uint32_t t0_ticks;  /* Timer0 interrupts; only the ISR writes it */

#ifdef BOARD_MS2130S
volatile __xdata uint8_t wd_ticks[2];

void wd_init(void) {
    if (wd_rec[0] != 0xA5u || wd_rec[1] != 0x5Au) {   /* power-up: SRAM is random */
        for (uint8_t i = 0u; i < 36u; i++) wd_rec[i] = 0u;
        wd_rec[0] = 0xA5u;
        wd_rec[1] = 0x5Au;
    }
    wd_ticks[0] = 0u;
    wd_ticks[1] = 0u;
}

/* Jumped to from the interrupt: save the stack, then leave the interrupt to address 0 (restart.c) */
void wd_restart(void) __naked {
#ifdef __SDCC
    __asm
        clr     ea
        mov     psw,#0
        mov     dptr,#(0x1FC0 + 2)
        movx    a,@dptr
        inc     a
        movx    @dptr,a
        inc     dptr
        mov     a,sp
        movx    @dptr,a
        inc     dptr
        mov     r0,sp
        mov     r1,#32
00001$:
        mov     a,@r0
        movx    @dptr,a
        inc     dptr
        dec     r0
        djnz    r1,00001$
        mov     dptr,#(0x1FE4 + 3)  ; RESTART_WATCHDOG
        mov     a,#0x80
        movx    @dptr,a
        ljmp    _restart_go
    __endasm;
#endif
}
#endif

/* The 0xF051..0xF054 timer raises the Timer0 interrupt; 0xF054 = 0 acknowledges it
 * (without that it re-fires at once). TL0/TH0 don't count on this core. */
#ifndef AUDIO_TEST
void aclk_t0_isr(void) __interrupt(1) __naked {
#ifdef __SDCC
    __asm
        push    acc
        push    psw
        push    dpl
        push    dph
        mov     dptr,#0xF054
        clr     a
        movx    @dptr,a
        mov     dptr,#_t0_ticks
        movx    a,@dptr
        add     a,#1
        movx    @dptr,a
        inc     dptr
        movx    a,@dptr
        addc    a,#0
        movx    @dptr,a
        inc     dptr
        movx    a,@dptr
        addc    a,#0
        movx    @dptr,a
        inc     dptr
        movx    a,@dptr
        addc    a,#0
        movx    @dptr,a
#ifdef BOARD_MS2130S
        mov     dptr,#_wd_ticks
        movx    a,@dptr
        inc     a
        movx    @dptr,a
        jnz     00001$
        inc     dptr
        movx    a,@dptr
        inc     a
        movx    @dptr,a
        cjne    a,#0x22,00001$      ; 0x2200 ticks of 469 us = 4.1 s
        ljmp    _wd_restart
00001$:
#endif
        pop     dph
        pop     dpl
        pop     psw
        pop     acc
        reti
    __endasm;
#endif
}
#endif

/* N, M and q = the exact offset from 64/625 (625 N / (64 M) - 1) x 2^24, ascending */
#ifdef BOARD_MS2131S
/* The clock of the I2S output needs small steps: between the writes of M and N its rate is wrong, and the 3.5 mm
 * output went silent for ~0.5 ms in 21 of 132 changes with the table below (M bits 9:8 written too, up to 47 %
 * off), and in 7 of 987 with M bits 9:8 = 2 throughout, all where M moved by 127 or more. Here it moves by 39,
 * at most 7 % off, and aclk_poll() goes to neighbours only. */
static const __code uint8_t  aclk_n[] = { 56, 60, 64, 68, 72 };
static const __code uint16_t aclk_m[] = { 547, 586, 625, 664, 703 };
static const __code int16_t  aclk_q[] = { -3834, -1789, 0, 1579, 2983 };
/* As below, for the one state between the writes of M and N, two write times long */
static const __code int16_t  aclk_cost[] = { 86, 79, 73, 69 };
#define ACLK_NOM 2u
#define ACLK_CNT 5u
#else
static const __code uint8_t  aclk_n[] = { 86, 73, 60, 77, 94, 64, 81, 68, 89, 72 };
static const __code uint16_t aclk_m[] = { 840, 713, 586, 752, 918, 625, 791, 664, 869, 703 };
#define ACLK_Q_MIN (-3121)
#define ACLK_Q_MAX 2983
static const __code int16_t  aclk_q[] = { ACLK_Q_MIN, -2574, -1789, -1046, -571, 0, 331, 1579, 2715, ACLK_Q_MAX };
/* What one change from pair i to i + 1 and back adds to aclk_adv: between the three register writes N and M
 * don't belong together (multiples are chosen so that the clock is at most 47 % off then). Calculated for
 * equal times between the writes, scaled to 0.0028 samples measured with 47/459 <-> 64/625. */
static const __code int16_t  aclk_cost[] = { 1099, 739, 1202, 833, 1308, 1175, 1271, 975, 952 };
#define ACLK_NOM 5u
#define ACLK_CNT 10u
#endif
/* Timer tick: (reload + 1) x 1024 + 1 CPU clocks (all from the crystal), measured against SOF at 24 MHz and
 * reloads 0..23 (the +1 fits to 1.015 clocks). Reload 0 (42.7 us) loses ticks while
 * interrupts are masked (-12 ppm); 10 at 24 MHz = 469 us = 11265 clocks. */
#define ACLK_RELOAD (11u * CPU_X - 1u)
#define ACLK_UF     (3000u * CPU_X)        /* CPU clocks per uframe */
#define ACLK_PER    ((ACLK_RELOAD + 1u) * 1024u + 1u)

__xdata uint8_t  aclk_dbg_on = 1u;      /* 0 nominal divider, 1 source lock or servo, 2 manual (aclk_dbg_idx),
                                         * 3 servo only */
__xdata uint8_t  aclk_dbg_idx = ACLK_NOM; /* current / manual table index */
__xdata uint16_t aclk_dbg_per = ACLK_PER; /* tick period, clocks of the fastest CPU clock (0 = no servo math) */
__xdata uint8_t  aclk_dbg_shift = 11u + CPU_X;  /* gain: target = -(errf >> shift) q (~1.05 ppm); ~2 ppm/sample */
__xdata uint8_t  aclk_dbg_fshift = 4u;  /* error low-pass: 1 / 2^fshift per poll */
__xdata int32_t  aclk_dbg_errf;     /* filtered aclk_dbg_err */
__xdata int32_t  aclk_dbg_err;      /* device - host, CPU clocks x 16 (PKT_SAMPLE = 1 sample, + = FIFO filling) */
__xdata int32_t  aclk_dbg_d;        /* last interval: crystal - host time, clocks */
__xdata uint32_t aclk_dbg_uf;     /* sum of measured intervals: uframes (write 0 to reset) */
__xdata uint32_t aclk_dbg_tk;     /*   ... and timer ticks */
__xdata uint8_t  aclk_dbg_skips;   /* intervals rejected (no SOF, wrap) */
__xdata uint8_t  aclk_dbg_edge;    /* polls spent waiting for the SOFFN edge (last) */
static __bit aclk_valid;
static __xdata uint16_t aclk_uf;
static __xdata uint32_t aclk_t;
static __xdata uint8_t  aclk_cur = ACLK_NOM;
static __xdata int32_t  aclk_adv;    /* sum of ticks x aclk_q[] of the pair in use: device minus crystal */
static __xdata uint32_t aclk_adv_t;  /* aclk_adv counts up to this tick */
static __xdata uint8_t  aclk_rem1;       /* what aclk_filter() carries over */
static __xdata uint16_t aclk_rem2;
/* 1 sample = 2^24 / 22.53 ticks in units of aclk_adv */
#define ADV_SAMPLE 744661L

static uint32_t aclk_now(void) {
    uint8_t ea = EA;
    uint32_t t;
    EA = 0;
    t = t0_ticks;
    EA = ea;
    return t;
}

/* __reentrant here and below: spilled registers go to the stack, internal RAM has no room */
static void aclk_count(uint32_t t) __reentrant {
    static __xdata int32_t d, q;             /* one operation at a time: no temporaries in internal RAM */
    d = (int32_t)t;
    d -= (int32_t)aclk_adv_t;
    aclk_adv_t = t;
    q = aclk_q[aclk_cur];
    d *= q;
    aclk_adv += d;
}

static void aclk_set(uint8_t i) {
    uint8_t n = aclk_n[i], ml = (uint8_t)aclk_m[i], ea = EA;
#ifndef BOARD_MS2131S
    uint8_t mh = (uint8_t)(aclk_m[i] >> 8);
#endif
    if (i == aclk_cur) return;
    aclk_count(aclk_now());
    if (i == aclk_cur + 1u) aclk_adv += aclk_cost[aclk_cur];
    aclk_cur = i;
    /* Back to back, see aclk_cost[] */
    EA = 0;
#ifdef BOARD_MS2131S
    /* 0xF025 / 0xF026: the clock of the I2S output (codec.c). The sound for it comes at the rate of the one
     * above: with the two apart, samples are lost or repeated and the 3.5 mm output is distorted. In turns, so
     * that both go through the same. 0xF086 and 0xF027 (M bits 9:8) keep what audio_init() wrote. */
    XREG(0xF085) = ml;
    XREG(0xF026) = ml;
    XREG(0xF084) = n;
    XREG(0xF025) = n;
#else
    XREG(0xF085) = ml;
    XREG(0xF086) = mh;                  /* M bits 9:8; bits 7:2 unused */
    XREG(0xF084) = n;
#endif
    EA = ea;
}

/* Timer tick (0xF051..0xF054, raises the Timer0 interrupt) as the audio clock servo's crystal time base; set up like
 * stock (0xF051 off, reload, ack, on) */
static void aclk_timer(void) {
    uint16_t reload = ACLK_RELOAD;
#if CPU_X > 1u
    aclk_dbg_per = ACLK_PER;
    if (cpu_x == 1u) {                       /* the same time at 24 MHz, but for one clock */
        reload = 10u;
        aclk_dbg_per = CPU_X * 11265u;
    }
#endif
    XREG(0xF051) = 0x00u;
    XREG(0xF052) = (uint8_t)reload;
    XREG(0xF053) = (uint8_t)(reload >> 8);
    XREG(0xF054) = 0x00u;
    XREG(0xF051) = 0x01u;
}

#if CPU_X > 1u
void audio_cpu_clock_changed(void) {
    aclk_timer();
    aclk_valid = 0u;                         /* the interval with the change in it can't be used */
}
#endif

/* Call at stream start: the FIFO after the ASRC starts out centred */
static void aclk_restart(void) {
    aclk_dbg_err = 0;
    aclk_dbg_errf = 0;
    aclk_rem1 = 0;
    aclk_rem2 = 0;
}

static __xdata uint16_t aclk_duf;
static __xdata uint32_t aclk_dt;
static __xdata int32_t  aclk_dev;    /* aclk_adv of the interval */

/* Check one interval (aclk_duf uframes, aclk_dt ticks) and take crystal minus host time from it. In two parts, because
 * every main loop pass has to be short: aclk_filter() follows */
static uint8_t aclk_integrate(void) __reentrant {
    uint32_t c, h;
    if (aclk_dbg_per) {
        c = aclk_dt * aclk_dbg_per;                       /* CPU clocks */
        aclk_dbg_d = (int32_t)(c - (uint32_t)aclk_duf * ACLK_UF);
        /* > 2 ticks (readout) + 0.4 % off: SOFFN wrapped (> 2 s gap) or stopped (U1/U2) */
        h = 2uL * aclk_dbg_per + (c >> 8);
        if (aclk_dbg_d > (int32_t)h || aclk_dbg_d < -(int32_t)h) return 0u;
    }
    if (aclk_duf <= 4000u) {             /* calibration sums (no wrap check without per) */
        aclk_dbg_uf += aclk_duf;
        aclk_dbg_tk += aclk_dt;
    }
    return 1u;
}

/* Integrate it, exactly, in CPU clocks. aclk_dev x per / 2^20 = what the device clock gained on the crystal, in
 * clocks x 16. Remainders are carried, so the sum stays exact */
static void aclk_filter(void) {
    static __xdata int32_t v;                /* one operation at a time, as in aclk_count() */
    uint8_t i;
    v = aclk_dev;
    v += aclk_rem1;
    aclk_rem1 = (uint8_t)v;
    v >>= 8;
    v *= (int32_t)aclk_dbg_per;
    v += aclk_rem2;
    aclk_rem2 = (uint16_t)v & 0x0FFFu;
    v >>= 12;
    aclk_dbg_err += v;
    v = aclk_dbg_d;
    v <<= 4;
    aclk_dbg_err += v;
    v = aclk_dbg_err;
    v -= aclk_dbg_errf;
    for (i = aclk_dbg_fshift; i; i--) v >>= 1;
    aclk_dbg_errf += v;
}

/* Table index nearest to target ppm = -(err >> shift). Leaf. */
static uint8_t aclk_choose(void) {
    int32_t target = -((aclk_dbg_errf >> aclk_dbg_shift) << 4);  /* q units */
    int16_t best = 0x7FFF, dd;
    uint8_t k, i = ACLK_NOM;
    if (target > 4000) target = 4000;
    else if (target < -4000) target = -4000;
    for (k = 0u; k < ACLK_CNT; k++) {
        dd = (int16_t)target - aclk_q[k];
        if (dd < 0) dd = -dd;
        if (dd < best) { best = dd; i = k; }
    }
    return i;
}

/* Measure an interval: up to the next SOFFN change (<= 125 us). 0 = no SOFs (suspend) */
static uint8_t aclk_sample(void) {
    uint16_t uf;
    uint32_t t;
    uint8_t  i;

    uf = dwc3_uframe();
    for (i = 0u; i < 200u; i++) {
        if (dwc3_uframe() != uf) break;
    }
    t = aclk_now();
    aclk_dbg_edge = i;
    if (i == 200u) {
        aclk_valid = 0u;
        aclk_dbg_skips++;
        return 0u;
    }
    uf = (uf + 1u) & 0x3FFFu;
    aclk_duf = (uf - aclk_uf) & 0x3FFFu;
    aclk_uf = uf;
    aclk_dt = t - aclk_t;
    aclk_t = t;
    aclk_count(t);
    aclk_dev = aclk_adv;
    aclk_adv = 0;
    return 1u;
}

/* The pair for the next interval */
static void aclk_steer(void) {
    uint8_t i = ACLK_NOM;
    if (aclk_dbg_on == 2u) {
        i = (aclk_dbg_idx < ACLK_CNT) ? aclk_dbg_idx : ACLK_NOM;
    } else if (aclk_dbg_on && aclk_dbg_per) {
        i = aclk_choose();
    }
#ifdef BOARD_MS2131S
    if (i > aclk_cur) i = aclk_cur + 1u;    /* small steps, see aclk_n[] */
    else if (i < aclk_cur) i = aclk_cur - 1u;
#endif
    if (aclk_dbg_on != 2u) aclk_dbg_idx = i;
    aclk_set(i);
}

#ifdef BOARD_MS2130S
/* aclk_poll() in four parts for hdmirx_poll(), 0 first. Whole, it kept USB events waiting
 * long enough to cost audio packets. */
void audio_clock_poll(uint8_t part) {
    static __xdata uint8_t go;
    if (part == 0u) {
        go = aclk_sample();
        if (!aclk_valid) {               /* nothing to compare the first one with */
            aclk_valid = go;
            go = 0u;
        }
        return;
    }
    if (!go) return;
    if (part == 1u) {
        if (aclk_duf == 0u || !aclk_integrate()) {
            aclk_dbg_skips++;
            go = 0u;
        }
    } else if (part == 2u) {
        if (aclk_dbg_per) aclk_filter();
    } else {
        go = 0u;
        aclk_steer();
    }
}
#else
/*
 * The source's sample clock against the crystal. HDMI sends N and CTS: fs = TMDS clock x N / (128 CTS).
 * A frame of htot x vtot pixels takes a whole number of quarter TMDS clocks per pixel (k4 = 4 for 8-bit,
 * 5 / 6 for 10 / 12-bit, 2 for YCbCr 4:2:0), so at exactly 48 kHz a frame would last
 *   src_per = 125 k4 htot vtot N / (128 CTS)   ticks of the 24 MHz crystal,
 * and 0xE160 has the length it really took. Averaged over 13 s that is good to ~0.1 ppm. The source's
 * audio and video clocks may differ, then CTS moves; a few steps are followed, more start again.
 */
#define SRC_CTS_STEP 15
#define SRC_MIN      16u            /* readings (0.1 s) before it is used */
#define SRC_BAD      5u             /* readings in a row off by more than 160 ppm: not measurable */
__xdata int16_t  src_dbg_q;         /* source against the crystal, x 2^24 (16.8 = 1 ppm) */
__xdata int32_t  src_dbg_phase;     /* device minus source since the lock, ADV_SAMPLE = 1 sample */
__xdata uint8_t  src_dbg_n;         /* readings so far (0 = none), 255 = enough */
__xdata uint8_t  src_dbg_k4;
__xdata uint8_t  src_dbg_resets;    /* measurements started */
__xdata uint8_t  src_dbg_lock;      /* 1 = device clock follows the source, ASRC bypassed */
static __xdata uint32_t src_per;    /* x 256 */
static __xdata uint32_t src_cts, src_n_acr, src_pix;
static __xdata uint16_t src_inv, src_slope, src_lim;
static __xdata int32_t  src_avg;    /* mean of src_per - 0xE160, 1/256 ticks x 32 */
static __xdata uint8_t  src_shift, src_bad;
static __xdata uint8_t  src_lo = ACLK_NOM, src_duty;    /* pair src_lo + 1 for src_duty / 256 of the time */

static __xdata uint16_t edge_hold;   /* polls (0.1 s) until the next move, see edge_poll() */
static __xdata uint8_t edge_calm;    /* polls since repeated samples were last seen */
#define EDGE_CALM  20u               /* 2 s: they are over, and so is the wait for the next move */

static void src_reset(void) {
    src_dbg_n = 0u;
    src_cts = 0uL;
    src_dbg_lock = 0u;
}

/* a x b / c without 64-bit library code: long division, one bit of b at a time (c < 2^31) */
static uint32_t src_muldiv(uint32_t a, uint32_t b, uint32_t c) __reentrant {
    static __xdata uint32_t aq, ar, q, r;
    static __xdata uint8_t i;
    aq = a / c;
    ar = a - aq * c;                 /* a % c: the library's 32-bit modulo would be 319 B for this one use */
    q = 0uL;
    r = 0uL;
    for (i = 32u; i; i--) {
        q <<= 1;
        r <<= 1;
        if (r >= c) { r -= c; q++; }
        if (b & 0x80000000uL) {
            q += aq;
            r += ar;
            if (r >= c) { r -= c; q++; }
        }
        b <<= 1;
    }
    return q;
}

static void src_setup(uint32_t per) __reentrant {
    static __xdata uint32_t v;
    src_cts = acr_cts;
    src_n_acr = acr_n;
    src_dbg_n = 0u;
    src_bad = 0u;
    src_dbg_resets++;
    /* TMDS clocks per frame x 10, then per pixel */
    v = acr_khz / 100uL;
    per /= 24uL;
    v *= per;
    v /= 5uL;
    v <<= 1;
    v += src_pix >> 1;
    video_genlock_poll();
    v /= src_pix;
    src_dbg_k4 = (v > 255uL) ? 0u : (uint8_t)v;
    video_genlock_poll();
    if (src_dbg_k4 < 2u || src_dbg_k4 > 8u) return;
    src_per = src_muldiv(src_pix * src_dbg_k4, acr_n * 250uL, src_cts);
    video_genlock_poll();
    v = src_per >> 8;
    if (v < HDMI_FRAME_TICKS_MIN || v > HDMI_FRAME_TICKS_MAX) return;
    src_inv = (uint16_t)((1uL << 29) / v);
    src_lim = (uint16_t)(v / 6250uL);                 /* 160 ppm */
    v <<= 4;
    v /= src_cts;
    src_slope = (uint16_t)v;
    src_avg = 0;
    src_shift = 0u;
    src_dbg_n = 1u;
}

/* 10 Hz, after the rate was read */
static void src_measure(uint32_t rate) __reentrant {
    static __xdata uint32_t per, pix;
    static __xdata int32_t  x, dc;
    per = hdmirx_get_frame_ticks_now();
    if (rate != 48000uL || !acr_cts || !per) { src_reset(); return; }
    pix = hdmirx_get_input_htot();
    x = hdmirx_get_input_vtot();
    pix *= (uint32_t)x;
    dc = (int32_t)acr_cts;
    dc -= (int32_t)src_cts;
    if (!src_cts || pix != src_pix || acr_n != src_n_acr || dc > SRC_CTS_STEP || dc < -SRC_CTS_STEP) {
        src_dbg_lock = 0u;
        src_pix = pix;
        if (pix < 100000uL) { src_reset(); return; }
        src_setup(per);
        return;
    }
    if (!src_dbg_n) {                                 /* not measurable with these: again after 25 s */
        if (++src_bad == 0u) src_cts = 0uL;
        return;
    }
    x = src_slope;
    dc *= x;
    dc <<= 4;
    x = (int32_t)src_per;
    per <<= 8;
    x -= (int32_t)per;
    x -= dc;
    dc = (x < 0) ? -x : x;
    dc >>= 8;
    if (dc >= (int32_t)src_lim) {
        if (++src_bad >= SRC_BAD) { src_dbg_n = 0u; src_dbg_lock = 0u; src_bad = 0u; }
        return;
    }
    src_bad = 0u;
    x <<= 5;
    x -= src_avg;
    x >>= src_shift;
    src_avg += x;                                     /* plain mean at first, then over 128 readings */
    if (src_shift < 7u && src_dbg_n >= (uint8_t)(1u << src_shift)) src_shift++;
    if (src_dbg_n != 255u) src_dbg_n++;
    x = src_inv;
    x *= src_avg;
    x >>= 18;
    src_dbg_q = (int16_t)x;
}

/* 10 Hz: choose the two pairs around the source's rate and how long to use each */
static void src_steer(uint32_t ticks) {
    static __xdata int32_t want;
    static __xdata uint8_t i;
    if (edge_hold) edge_hold--;
    if (edge_calm < EDGE_CALM) edge_calm++;
    else edge_hold = 0u;
    if (aclk_dbg_on != 1u) { src_dbg_lock = 0u; return; }
    if (!src_dbg_lock) {
        if (src_dbg_n < SRC_MIN) return;
        src_dbg_lock = 1u;
        src_dbg_phase = 0;
    } else {
        want = src_dbg_q;
        want *= (int32_t)ticks;
        src_dbg_phase -= want;
        src_dbg_phase += aclk_dev;
        /* No SOFs for a while (USB asleep): the clocks have drifted apart by some samples. Any phase is as good
         * as the old one, and going back there would cross the edge (edge_poll) once per sample. */
        if (!aclk_valid) src_dbg_phase = 0;
    }
    /* back to the phase of the lock within ~0.5 s */
    want = src_dbg_q - (src_dbg_phase >> 10);
    if (want >= ACLK_Q_MAX) want = ACLK_Q_MAX - 1;
    else if (want < ACLK_Q_MIN) want = ACLK_Q_MIN;
    for (i = 0u; i < ACLK_CNT - 2u; i++) {
        if ((int16_t)want < aclk_q[i + 1u]) break;
    }
    {
        uint16_t duty = ((uint16_t)((int16_t)want - aclk_q[i]) << 5) / ((uint16_t)(aclk_q[i + 1u] - aclk_q[i]) >> 3);
        src_duty = (duty > 255u) ? 255u : (uint8_t)duty;
    }
    src_lo = i;
    aclk_dbg_idx = i;
}

/*
 * USB packets of 47 or 49 samples. 0xF106 (packet length) applies to the packets that end after the
 * write. The length of each one stays readable in its TRB until the next but one, so what was really
 * sent is counted there; after a long main loop pass, by USB time.
 */
#define PKT_SAMPLE (8000L * CPU_X)            /* one sample in the units of aclk_dbg_err */
#define PKT_ERR (8L * PKT_SAMPLE)   /* samples of error before a packet changes */
#define PKT_WILD (48L * PKT_SAMPLE)
#define PKT_LONG  (AUDIO_PKT_LEN + AUDIO_SAMPLE_LEN)
#define PKT_SHORT (AUDIO_PKT_LEN - AUDIO_SAMPLE_LEN)
__xdata uint16_t pkt_dbg_long, pkt_dbg_short;   /* packets of 49 / 47 samples */
__xdata uint8_t  pkt_dbg_miss;      /* lengths that never appeared */
static __xdata uint8_t  pkt_state, pkt_len, pkt_seen;
static __xdata uint16_t pkt_uf, pkt_tk;      /* when the length was written: USB time and timer ticks */
__xdata uint8_t  pkt_dbg_wild;      /* errors too large to be corrected with packets */

static uint8_t pkt_slots(void) {
    uint8_t m = 0u;
    if ((uint8_t)dwc3_mem_read32(DWC3_DMA_AUDIO_TRB + 8u) == pkt_len) m = 1u;
    if ((uint8_t)dwc3_mem_read32(DWC3_DMA_AUDIO_TRB + 24u) == pkt_len) m |= 2u;
    return m;
}

static void pkt_start(void) {
    if (!audio_streaming || !src_dbg_lock) return;
    /* More than a packet: either not true, or the samples are lost already. Going after it would lose more. */
    if (aclk_dbg_errf > PKT_WILD || aclk_dbg_errf < -PKT_WILD) {
        aclk_restart();
        pkt_dbg_wild++;
        return;
    }
    if (aclk_dbg_errf > PKT_ERR) pkt_len = PKT_LONG;
    else if (aclk_dbg_errf < -PKT_ERR) pkt_len = PKT_SHORT;
    else return;
    pkt_seen = 0u;
    pkt_state = 1u;
    pkt_uf = dwc3_uframe();
    pkt_tk = (uint16_t)aclk_now();
    XREG(REG_AUD_PKT_LEN_L) = pkt_len;
}

static void pkt_poll(void) {
    static __xdata uint16_t dt;
    static __xdata uint8_t  m;
    static __xdata int32_t  e;
    dt = (dwc3_uframe() - pkt_uf) & 0x3FFFu;
    m = pkt_slots();
    if (pkt_state == 1u) {
        if (!m && dt < 160u) return;
        XREG(REG_AUD_PKT_LEN_L) = AUDIO_PKT_LEN;
        pkt_seen = m;
        if (!m) { pkt_dbg_miss++; pkt_state = 0u; return; }
        pkt_state = 2u;
        /* 3 ms or more until noticed: the TRBs only show the last two */
        if (dt >= 24u) {
            pkt_state = 3u;
            /* A wrong USB time here became up to 250 packets that never were, and as many more to make up
             * for them. The timer (0.47 ms) has to agree. */
            pkt_tk = (uint16_t)((uint16_t)aclk_now() - pkt_tk);
            pkt_tk = (pkt_tk > 500u) ? 252u : (pkt_tk >> 1) + 2u;
            pkt_seen = (uint8_t)((dt > 2000u ? 2004u : dt + 4u) >> 3);
            if (pkt_seen > (uint8_t)pkt_tk) pkt_seen = (uint8_t)pkt_tk;
        }
        pkt_uf = dwc3_uframe();
        return;
    }
    if (pkt_state == 2u) pkt_seen |= m;               /* one more may have ended before the write */
    if (dt < 24u) return;                             /* the last one has left the TRBs after 3 ms */
    if (pkt_state == 2u) pkt_seen = (pkt_seen == 3u) ? 2u : 1u;
    pkt_state = 0u;
    e = (int32_t)pkt_seen * PKT_SAMPLE;
    if (pkt_len == PKT_LONG) { e = -e; pkt_dbg_long += pkt_seen; }
    else                 pkt_dbg_short += pkt_seen;
    aclk_dbg_err += e;
    aclk_dbg_errf += e;
}

/*
 * Where the source's and the device's sample clocks meet, single samples are repeated and lost at random. The
 * phase between the two is not readable, but this shows in the samples in the USB SRAM: a stereo sample
 * that is exactly the one before, with steps of 64 or more to both sides. Four of those in 30 ms (a crossing
 * has 3..26 in 10 ms, noise and music mostly none), and the device clock moves on by half a sample.
 * That ends a crossing. If the repeats go on, they are in the audio (24 kHz sent as 48, nearest-neighbour
 * resampling), and every two moves cost a sample: after EDGE_ROW moves without calm in between, only one a minute, until
 * they stop.
 */
#define EDGE_WORDS 6u               /* samples read per main loop pass */
#define EDGE_HITS  4u
#define EDGE_ROW   3u
#define EDGE_WAIT  600u
__xdata uint8_t  edge_dbg_moves;    /* times the phase was moved (wrap-around) */
__xdata uint8_t  edge_dbg_row;      /* moves without calm in between; EDGE_ROW = the audio repeats samples */
static __xdata uint8_t  edge_i, edge_hits, edge_win, edge_eq;
static __xdata uint32_t edge_w, edge_p1;
static __xdata uint32_t edge_p2;    /* the sample before edge_p1 */

static __xdata uint32_t edge_a;     /* the sample to compare with */
static uint8_t edge_far(int16_t a, int16_t b) {
    int16_t d = (a >> 1) - (b >> 1);
    return (d >= 32 || d <= -32) ? 1u : 0u;
}
/* A step from edge_a to edge_w in either channel (one alone can be silent, or have pairs of equal samples) */
static uint8_t edge_step(void) {
    if (edge_far((int16_t)edge_w, (int16_t)edge_a)) return 1u;
    return edge_far((int16_t)(edge_w >> 16), (int16_t)(edge_a >> 16));
}

static void edge_poll(void) {
    static __xdata uint8_t k;
    static __xdata uint16_t at;
    k = (uint8_t)t0_ticks >> 6;
    if (k != edge_win) { edge_win = k; edge_hits = 0u; }
    at = (edge_i & 0x40u) ? DWC3_DMA_AUDIO_BUF1 : DWC3_DMA_AUDIO_BUF;
    at += (uint16_t)(edge_i & 0x3Fu) << 2;
    for (k = EDGE_WORDS; k; k--) {
        if (k == EDGE_WORDS / 2u) video_genlock_poll();   /* all six in one go take longer than the 250 us it can wait */
        edge_w = dwc3_mem_read32(at);
        at += 4u;
        if ((edge_i & 0x3Fu) >= 2u) {
            if (edge_w == edge_p1) {
                edge_a = edge_p2;
                edge_eq = edge_step();
            } else {
                edge_a = edge_p1;
                if (edge_eq && edge_step()) edge_hits++;
                edge_eq = 0u;
            }
        } else {
            edge_eq = 0u;
        }
        edge_p2 = edge_p1;
        edge_p1 = edge_w;
        edge_i++;
    }
    if ((edge_i & 0x3Fu) >= 47u) edge_i = (edge_i & 0x40u) ^ 0x40u;     /* the other half; 47 samples are always there */
    if (edge_hits >= EDGE_HITS) {
        edge_hits = 0u;
        if (edge_calm >= EDGE_CALM) edge_dbg_row = 0u;
        edge_calm = 0u;
        if (edge_hold) return;
        if (edge_dbg_row < EDGE_ROW) edge_dbg_row++;
        edge_hold = (edge_dbg_row < EDGE_ROW) ? 5u : EDGE_WAIT;     /* 0.5 s to get there */
        edge_dbg_moves++;
        src_dbg_phase += ADV_SAMPLE / 2;
    }
}

/* Every main loop pass: alternate between the two pairs every 120 ms, so that the device clock stays
 * within ~0.1 samples of the source's */
void audio_poll(void) {
    if (src_dbg_lock) {
        uint8_t i = src_lo;
        if ((uint8_t)t0_ticks < src_duty) i++;
        if (i != aclk_cur) aclk_set(i);
        if (audio_streaming) edge_poll();
    }
    if (pkt_state) pkt_poll();
    else pkt_start();
}

static void aclk_poll(void) {
    if (!aclk_sample()) return;
    if (src_dbg_lock || src_dbg_n) src_steer(aclk_dt);
    audio_asrc_bypass(src_dbg_lock);
    if (!aclk_valid) { aclk_valid = 1u; return; }
    /* The interval is measured, only math is left (~0.5 ms): don't keep the genlock waiting */
    video_genlock_poll();
    if (aclk_duf == 0u || !aclk_integrate()) { aclk_dbg_skips++; return; }
    if (aclk_dbg_per) aclk_filter();
    video_genlock_poll();

    if (!src_dbg_lock) aclk_steer();         /* else audio_poll() */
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
    audio_muted = 0u;
    audio_streaming = 0u;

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

void audio_on_hdmi_lock(void) {
    /* Mute HDMI RX audio during FIFO reset pulse to prevent clicks/pops on mode switches.
     * Keep the MS2130 ASRC (0xF841), I2S bridge (0xF0B1), and 0xF100 packetizer running
     * continuously so DWC3 Isoch IN EP 5 never starves or loses TRB ring phase. */
    dwc_hdmi_mod32(HDMI_AUD_MUTE_CTRL, HDMI_AUD_MUTE_MASK, HDMI_AUD_MUTE_MASK);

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
    dwc_hdmi_mod32(HDMI_AUD_MUTE_CTRL, HDMI_AUD_MUTE_MASK, 0x00000000uL);
}

void audio_on_hdmi_unlock(void) {
#ifndef BOARD_MS2130S
    src_reset();
#endif
    /* Mute HDMI RX audio output while no signal so there is no static/noise */
    dwc_hdmi_mod32(HDMI_AUD_MUTE_CTRL, HDMI_AUD_MUTE_MASK, HDMI_AUD_MUTE_MASK);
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
#ifndef BOARD_MS2130S
    pkt_state = 0u;
#endif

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
