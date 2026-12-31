/* SPDX-License-Identifier: MIT */
/*
 * The clock of the audio that goes to USB. The device's 48 kHz follow the source or the USB host, and what is left
 * between the source and the host is made up with longer and shorter USB packets. With it the timer tick that all of
 * this is measured with, and on the S boards the watchdog that counts it.
 */
#include "audio_clock.h"
#include "audio.h"
#include "video.h"
#include "hw.h"
#include "hdmirx.h"
#include "dwc3.h"
#include "ms2130_regs.h"
#ifdef BOARD_MS2130S
#include "watchdog.h"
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

/* Here and below one operation at a time, on XDATA variables: internal RAM has no room for temporaries */
static void aclk_count(uint32_t t) {
    static __xdata int32_t d, q;

    d = (int32_t)(t - aclk_adv_t);
    aclk_adv_t = t;
    q = aclk_q[aclk_cur];
    d *= q;
    aclk_adv += d;
}

/*
 * The divider's registers, back to back. The time between two writes counts: M and N don't belong together then, and
 * aclk_cost[] holds what that does to the clock. As volatile __data the values stay in internal RAM, and SDCC makes the
 * same instructions of the writes whatever its version and flags. With the values in XDATA they came at half the speed, the
 * phase was corrected 8 or 9 times in 50 s instead of 5 or 6, and the sound was disturbed for twice as long (MS2130).
 *
 * MS2131S: 0xF025 / 0xF026 are the clock of the I2S output (codec.c). The sound for it comes at the rate of the one
 * above: with the two apart, samples are lost or repeated and the 3.5 mm output is distorted. In turns, so
 * that both go through the same. 0xF086 and 0xF027 (M bits 9:8) keep what audio_init() wrote.
 */
static void aclk_write(uint8_t i) {
    volatile __data uint8_t n = aclk_n[i], ml = (uint8_t)aclk_m[i];
#ifndef BOARD_MS2131S
    volatile __data uint8_t mh = (uint8_t)(aclk_m[i] >> 8);
#endif
    uint8_t ea = EA;

    EA = 0;
    XREG(0xF085) = ml;
#ifdef BOARD_MS2131S
    XREG(0xF026) = ml;
    XREG(0xF084) = n;
    XREG(0xF025) = n;
#else
    XREG(0xF086) = mh;                      /* M bits 9:8, bits 7:2 are unused */
    XREG(0xF084) = n;
#endif
    EA = ea;
}

static void aclk_set(uint8_t i) {
    if (i == aclk_cur) return;
    aclk_count(aclk_now());
    if (i == aclk_cur + 1u) aclk_adv += aclk_cost[aclk_cur];
    aclk_cur = i;
    aclk_write(i);
}

/* Timer tick (0xF051..0xF054, raises the Timer0 interrupt) as the audio clock servo's crystal time base; set up like
 * stock (0xF051 off, reload, ack, on) */
void aclk_timer(void) {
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

#ifndef BOARD_MS2130S
static __xdata uint8_t pkt_state;    /* see pkt_poll() */
#endif

/* Call at stream start: the FIFO after the ASRC starts out centred */
void aclk_restart(void) {
    aclk_dbg_err = 0;
    aclk_dbg_errf = 0;
    aclk_rem1 = 0;
    aclk_rem2 = 0;
#ifndef BOARD_MS2130S
    pkt_state = 0u;
#endif
}

static __xdata uint16_t aclk_duf;
static __xdata uint32_t aclk_dt;
static __xdata int32_t  aclk_dev;    /* aclk_adv of the interval */

/* Check one interval (aclk_duf uframes, aclk_dt ticks) and take crystal minus host time from it. In two parts, because
 * every main loop pass has to be short: aclk_filter() follows */
static uint8_t aclk_integrate(void) {
    static __xdata uint32_t c, h;

    if (aclk_dbg_per) {
        c = aclk_dt * aclk_dbg_per;                       /* CPU clocks */
        h = aclk_duf;
        h *= ACLK_UF;
        h = c - h;
        aclk_dbg_d = (int32_t)h;
        if (aclk_dbg_d < 0) h = 0uL - h;
        /* > 2 ticks (readout) + 0.4 % off: SOFFN wrapped (> 2 s gap) or stopped (U1/U2) */
        c >>= 8;
        c += aclk_dbg_per;
        c += aclk_dbg_per;
        if (h > c) return 0u;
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

void src_reset(void) {
    src_dbg_n = 0u;
    src_cts = 0uL;
    src_dbg_lock = 0u;
}

/* a x b / src_cts without 64-bit library code: long division, one bit of b at a time (src_cts < 2^20) */
static uint32_t src_muldiv(uint32_t a, uint32_t b) {
    static __xdata uint32_t aq, ar, q, r;
    static __xdata uint8_t i;

    aq = a / src_cts;
    ar = a;
    if (aq) ar -= aq * src_cts;      /* a % src_cts: the library's 32-bit modulo would be 319 B for this one use */
    q = 0uL;
    r = 0uL;
    for (i = 32u; i; i--) {
        q <<= 1;
        r <<= 1;
        if (b & 0x80000000uL) {
            q += aq;
            r += ar;
        }
        while (r >= src_cts) { r -= src_cts; q++; }
        b <<= 1;
    }
    return q;
}

static void src_setup(uint32_t per) {
    static __xdata uint32_t v, n;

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
    n = acr_n * 250uL;
    video_genlock_poll();
    if (src_dbg_k4 < 2u || src_dbg_k4 > 8u) return;
    v = src_pix * src_dbg_k4;
    src_per = src_muldiv(v, n);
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
void src_measure(uint32_t rate) {
    static __xdata uint32_t per, pix;
    static __xdata int32_t  x, dc;
    uint8_t i;

    per = hdmirx_get_frame_ticks_now();
    if (rate != 48000uL || !acr_cts || !per) { src_reset(); return; }
    pix = hdmirx_get_input_htot();
    x = hdmirx_get_input_vtot();
    pix *= (uint32_t)x;
    dc = (int32_t)(acr_cts - src_cts);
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
    for (i = src_shift; i; i--) x >>= 1;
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
static __xdata uint8_t  pkt_len, pkt_seen;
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

void aclk_poll(void) {
    if (!aclk_sample()) return;
    if (src_dbg_lock || src_dbg_n) src_steer(aclk_dt);
    audio_asrc_bypass(src_dbg_lock);
    if (!aclk_valid) { aclk_valid = 1u; return; }
    /* The interval is measured, only math is left (~0.5 ms): don't keep the genlock waiting */
    video_genlock_poll();
    if (aclk_duf == 0u || !aclk_integrate()) { aclk_dbg_skips++; return; }
    video_genlock_poll();
    if (aclk_dbg_per) aclk_filter();
    video_genlock_poll();

    if (!src_dbg_lock) aclk_steer();         /* else audio_poll() */
}
#endif
