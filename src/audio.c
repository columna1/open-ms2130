/* SPDX-License-Identifier: MIT */
#include "audio.h"
#include "hdmirx.h"
#include "dwc3.h"
#include "usb_hid.h"
#include "ms2130_regs.h"
#ifdef BOARD_MS2130S
#include "watchdog.h"
#endif

#ifndef XREG
#define XREG(addr) (*((volatile __xdata uint8_t *)(addr)))
#endif

static __xdata uint8_t  audio_muted = 0;
static __xdata uint8_t  audio_streaming = 0;
static __xdata uint32_t audio_last_rate = 48000uL;
static __xdata uint8_t  audio_vol_db = 0u;      /* attenuation in dB, 0..40 */
static __xdata uint8_t  aud_wedge_ticks = 0u;
static __xdata uint8_t  aud_recover_holdoff = 0u;
static __xdata uint8_t  aud_health = 0u;
__xdata uint8_t aud_dbg_recovers = 0u;          /* RX audio FIFO wedge recoveries */

/* 0xF0A3 gain for 0..40 dB attenuation: round(256 * 10^(-dB/20)), 0 dB = 0xFF (unity) */
static const __code uint8_t audio_vol_gain[41] = {
    255, 228, 203, 181, 162, 144, 128, 114, 102, 91,
    81, 72, 64, 57, 51, 46, 41, 36, 32, 29,
    26, 23, 20, 18, 16, 14, 13, 11, 10, 9,
    8, 7, 6, 6, 5, 5, 4, 4, 3, 3, 3
};

static void delay_ms_approx(uint8_t ms) {
    while (ms--) {
        usb_hid_poll();
        for (uint16_t i = 0; i < 4000u; i++) {
            __asm nop __endasm;
        }
    }
}

#ifdef BOARD_MS2130S
/* The S has no resampler at 0xF841 (stock never sets one up), and its receiver audio clock
 * comes from the 0xFC00 PLL, which the MS2130 uses for the TMDS clock. */
#define audio_asrc_configure(rate) ((void)(rate))
#else
/*
 * Program MS2130 hardware audio resampler (0xF841..0xF847).
 * Writes input rate (e.g. 48,000 Hz = 0x00BB80) to 0xF842..0xF844 and
 * 192,000 (0x02EE00 = 48 kHz * 4 B/frame) to 0xF845..0xF847.
 */
static void audio_asrc_configure(uint32_t in_rate_hz) {
    const uint32_t out_rate = 192000uL; /* 0x02EE00 = 48 kHz * 4 B/frame */

    XREG(REG_ASRC_IN_RATE + 0u) = (uint8_t)(in_rate_hz & 0xFFu);
    XREG(REG_ASRC_IN_RATE + 1u) = (uint8_t)((in_rate_hz >> 8) & 0xFFu);
    XREG(REG_ASRC_IN_RATE + 2u) = (uint8_t)((in_rate_hz >> 16) & 0xFFu);

    XREG(REG_ASRC_OUT_RATE + 0u) = (uint8_t)(out_rate & 0xFFu);
    XREG(REG_ASRC_OUT_RATE + 1u) = (uint8_t)((out_rate >> 8) & 0xFFu);
    XREG(REG_ASRC_OUT_RATE + 2u) = (uint8_t)((out_rate >> 16) & 0xFFu);

    if (in_rate_hz == out_rate) {
        XREG(REG_ASRC_CTRL) |= 0x08u; /* bypass */
    } else {
        XREG(REG_ASRC_CTRL) = (XREG(REG_ASRC_CTRL) | 0x01u) & (uint8_t)~0x08u; /* ASRC active */
    }
}
#endif

static uint32_t audio_detect_hdmi_rate(void) {
    uint32_t cts = dwc_hdmi_read32(HDMI_PDEC_ACR_CTS) & 0x000FFFFFuL;
    uint32_t n   = dwc_hdmi_read32(HDMI_PDEC_ACR_N) & 0x000FFFFFuL;
    uint32_t ckm = dwc_hdmi_read32(HDMI_CKM_RESULT);
    uint32_t clk_rate = ckm & 0xFFFFuL;
    uint32_t tmds_khz;
    uint32_t cts_div16;
    uint32_t fs_hz;

    if (cts < 1000uL || n < 100uL || clk_rate < 800uL) {
        return 48000uL;
    }

    /*
     * Overflow-safe 32-bit HDMI ACR formula:
     *   tmds_khz = (clk_rate * 375) >> 6        (<= 300,000)
     *   fs_hz = (tmds_khz * 1000 * N) / (128 * CTS)
     *         = (((tmds_khz * 125) / (CTS >> 4)) * N) >> 8
     */
    tmds_khz  = (clk_rate * 375uL) >> 6;
    cts_div16 = cts >> 4;
    fs_hz     = (((tmds_khz * 125uL) / cts_div16) * n) >> 8;

    if (fs_hz < 38000uL)       return 32000uL;
    else if (fs_hz < 46000uL)  return 44100uL;
    else if (fs_hz < 68000uL)  return 48000uL;
    else if (fs_hz < 92000uL)  return 88200uL;
    else if (fs_hz < 136000uL) return 96000uL;
    else if (fs_hz < 184000uL) return 176400uL;
    else                       return 192000uL;
}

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
 */
__xdata uint32_t t0_ticks;  /* Timer0 interrupts; only the ISR writes it */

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

/* Jumped to from the interrupt: save the stack, then leave the interrupt to address 0 */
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
        mov     sp,#7
        clr     a
        push    acc
        push    acc
        reti
    __endasm;
#endif
}
#endif

/* The 0xF051..0xF054 timer raises the Timer0 interrupt; 0xF054 = 0 acknowledges it
 * (without that it re-fires at once). TL0/TH0 don't count on this core. */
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

/* N, M and q = ppm x 2^20 / 10^6 relative to 64/625 (used to choose), ascending */
static const __code uint8_t  aclk_n[] = { 43, 73, 30, 77, 47, 64, 81, 17, 89, 72 };
static const __code uint16_t aclk_m[] = { 420, 713, 293, 752, 459, 625, 791, 166, 869, 703 };
static const __code int16_t  aclk_q[] = { -195, -161, -112, -65, -36, 0, 21, 99, 170, 186 };
/* exact: N/M / (64/625) - 1 = k / (64 M), k = 625 N - 64 M */
static const __code int8_t   aclk_k[] = { -5, -7, -2, -3, -1, 0, 1, 1, 9, 8 };
#define ACLK_NOM 5u
#define ACLK_CNT 10u
/* Timer tick: (reload + 1) x 1024 + 1 crystal (24 MHz) clocks, measured against SOF at
 * reloads 0..23 (the +1 fits to 1.015 clocks). Reload 0 (42.7 us) loses ticks while
 * interrupts are masked (-12 ppm); 10 = 469 us = 11265 clocks. A uframe is 3000 clocks. */
#define ACLK_RELOAD 10u
#define ACLK_PER    ((ACLK_RELOAD + 1u) * 1024u + 1u)

__xdata uint8_t  aclk_dbg_on = 1u;      /* 0 nominal divider, 1 servo, 2 manual (aclk_dbg_idx) */
__xdata uint8_t  aclk_dbg_idx = ACLK_NOM; /* current / manual table index */
__xdata uint16_t aclk_dbg_per = ACLK_PER; /* tick period, crystal clocks (0 = no servo math) */
__xdata uint8_t  aclk_dbg_shift = 12u;  /* gain: target = -(errf >> shift) q (~1.05 ppm); ~2 ppm/sample */
__xdata uint8_t  aclk_dbg_fshift = 4u;  /* error low-pass: 1 / 2^fshift per poll */
__xdata int32_t  aclk_dbg_errf = 0;     /* filtered aclk_dbg_err */
__xdata int32_t  aclk_dbg_err = 0;      /* device - host, crystal clocks x 16 (8000 = 1 sample, + = FIFO filling) */
__xdata int32_t  aclk_dbg_d = 0;        /* last interval: crystal - host time, clocks */
__xdata uint32_t aclk_dbg_uf = 0uL;     /* sum of measured intervals: uframes (write 0 to reset) */
__xdata uint32_t aclk_dbg_tk = 0uL;     /*   ... and timer ticks */
__xdata uint8_t  aclk_dbg_skips = 0u;   /* intervals rejected (no SOF, wrap) */
__xdata uint8_t  aclk_dbg_edge = 0u;    /* polls spent waiting for the SOFFN edge (last) */
static __xdata uint8_t  aclk_valid = 0u;
static __xdata uint16_t aclk_uf;
static __xdata uint32_t aclk_t;
static __xdata int32_t  aclk_rem;
static __xdata uint8_t  aclk_cur = ACLK_NOM;

static uint32_t aclk_now(void) {
    uint8_t ea = EA;
    uint32_t t;
    EA = 0;
    t = t0_ticks;
    EA = ea;
    return t;
}

static void aclk_set(uint8_t i) {
    uint16_t m = aclk_m[i];
    if (i == aclk_cur) return;
    aclk_cur = i;
    XREG(0xF085) = (uint8_t)m;
    XREG(0xF086) = (uint8_t)(m >> 8);   /* M bits 9:8; bits 7:2 unused */
    XREG(0xF084) = aclk_n[i];
}

/* Call at stream start: the FIFO after the ASRC starts out centred */
static void aclk_restart(void) {
    aclk_dbg_err = 0;
    aclk_dbg_errf = 0;
    aclk_rem = 0;
}

static __xdata uint16_t aclk_duf;
static __xdata uint32_t aclk_dt;

#ifdef BOARD_MS2130S
static __xdata uint32_t aclk_c = 0uL;
/* 2^19 / (4 M), rounded */
static const __code uint16_t aclk_r[] = { 312, 184, 447, 174, 286, 210, 166, 790, 151, 186 };

/* num / (4 M) by multiplication, as a division keeps USB waiting too long. It is up to 0.4 % off,
 * but the remainder is exact, so the next interval makes up for it. */
static int32_t aclk_scale(void) __reentrant {
    int32_t num = (int32_t)aclk_c * aclk_k[aclk_cur] + aclk_rem;
    int32_t q = ((num >> 8) * (int32_t)aclk_r[aclk_cur]) >> 11;
    aclk_rem = num - q * (int32_t)((uint16_t)(aclk_m[aclk_cur] << 2));
    return q;
}

static void aclk_filter(void) {
    aclk_dbg_err += (aclk_dbg_d << 4) + aclk_scale();
    aclk_dbg_errf += (aclk_dbg_err - aclk_dbg_errf) >> aclk_dbg_fshift;
}
#endif

/* Integrate one interval (aclk_duf uframes, aclk_dt ticks), exactly, in crystal clocks */
static uint8_t aclk_integrate(void) __reentrant {
    uint32_t c, h;
    if (aclk_dbg_per) {
        c = aclk_dt * aclk_dbg_per;                       /* crystal clocks */
        aclk_dbg_d = (int32_t)(c - (uint32_t)aclk_duf * 3000u);
        /* > 2 ticks (readout) + 0.4 % off: SOFFN wrapped (> 2 s gap) or stopped (U1/U2) */
        h = 2uL * aclk_dbg_per + (c >> 8);
        if (aclk_dbg_d > (int32_t)h || aclk_dbg_d < -(int32_t)h) return 0u;
        /* the device clock runs k / (64 M) faster than the crystal: x 16 = c k / (4 M),
         * remainder carried so the sum stays exact */
#ifdef BOARD_MS2130S
        aclk_c = c;                                       /* the rest in aclk_filter() */
#else
        {
            int32_t num = (int32_t)c * aclk_k[aclk_cur] + aclk_rem;
            int32_t den = (int32_t)aclk_m[aclk_cur] << 2;
            int32_t q = num / den;
            aclk_rem = num - q * den;
            aclk_dbg_err += (aclk_dbg_d << 4) + q;
        }
        aclk_dbg_errf += (aclk_dbg_err - aclk_dbg_errf) >> aclk_dbg_fshift;
#endif
    }
    if (aclk_duf <= 4000u) {             /* calibration sums (no wrap check without per) */
        aclk_dbg_uf += aclk_duf;
        aclk_dbg_tk += aclk_dt;
    }
    return 1u;
}

/* Table index nearest to target ppm = -(err >> shift). Leaf. */
static uint8_t aclk_choose(void) {
    int32_t target = -(aclk_dbg_errf >> aclk_dbg_shift);  /* q units */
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

#ifdef BOARD_MS2130S
/* aclk_poll() in four parts for hdmirx_poll(), 0 first. Whole, it kept USB events waiting
 * long enough to cost audio packets. */
static uint8_t aclk_sample(void) {
    uint16_t uf;
    uint8_t  i;

    /* Timestamp the next SOFFN change (<= 125 us) */
    uf = (uint16_t)(dwc3_reg_read(DWC3_DSTS) >> 3) & 0x3FFFu;
    for (i = 0u; i < 200u; i++) {
        if (((uint16_t)(dwc3_reg_read(DWC3_DSTS) >> 3) & 0x3FFFu) != uf) break;
    }
    aclk_dt = aclk_now();
    aclk_dbg_edge = i;
    if (i == 200u) { aclk_valid = 0u; aclk_dbg_skips++; return 0u; }   /* no SOFs (suspend) */
    uf = (uf + 1u) & 0x3FFFu;
    aclk_duf = (uf - aclk_uf) & 0x3FFFu;
    aclk_uf = uf;
    {   /* aclk_dt: now -> interval */
        uint32_t t = aclk_dt;
        aclk_dt -= aclk_t;
        aclk_t = t;
    }
    if (!aclk_valid) { aclk_valid = 1u; return 0u; }
    return 1u;
}

void audio_clock_poll(uint8_t part) {
    static __xdata uint8_t go = 0u;
    uint8_t i;
    if (part == 0u) {
        go = aclk_sample();
        return;
    }
    if (!go) return;
    if (part == 1u) {
        if (aclk_duf == 0u || !aclk_integrate()) {
            aclk_dbg_skips++;
            go = 0u;
        }
        return;
    }
    if (part == 2u) {
        if (aclk_dbg_per) aclk_filter();
        return;
    }
    go = 0u;
    i = ACLK_NOM;
    if (aclk_dbg_on == 2u) {
        i = (aclk_dbg_idx < ACLK_CNT) ? aclk_dbg_idx : ACLK_NOM;
    } else if (aclk_dbg_on == 1u && aclk_dbg_per) {
        i = aclk_choose();
    }
    if (aclk_dbg_on != 2u) aclk_dbg_idx = i;
    aclk_set(i);
}
#else
static void aclk_poll(void) {
    uint16_t uf;
    uint8_t  i;

    /* Timestamp the next SOFFN change (<= 125 us) */
    uf = (uint16_t)(dwc3_reg_read(DWC3_DSTS) >> 3) & 0x3FFFu;
    for (i = 0u; i < 200u; i++) {
        if (((uint16_t)(dwc3_reg_read(DWC3_DSTS) >> 3) & 0x3FFFu) != uf) break;
    }
    aclk_dt = aclk_now();
    aclk_dbg_edge = i;
    if (i == 200u) { aclk_valid = 0u; aclk_dbg_skips++; return; }   /* no SOFs (suspend) */
    uf = (uf + 1u) & 0x3FFFu;
    aclk_duf = (uf - aclk_uf) & 0x3FFFu;
    aclk_uf = uf;
    {   /* aclk_dt: now -> interval */
        uint32_t t = aclk_dt;
        aclk_dt -= aclk_t;
        aclk_t = t;
    }
    if (!aclk_valid) { aclk_valid = 1u; return; }
    if (aclk_duf == 0u || !aclk_integrate()) { aclk_dbg_skips++; return; }

    i = ACLK_NOM;
    if (aclk_dbg_on == 2u) {
        i = (aclk_dbg_idx < ACLK_CNT) ? aclk_dbg_idx : ACLK_NOM;
    } else if (aclk_dbg_on == 1u && aclk_dbg_per) {
        i = aclk_choose();
    }
    if (aclk_dbg_on != 2u) aclk_dbg_idx = i;
    aclk_set(i);
}
#endif

#ifdef BOARD_MS2130S
__xdata uint8_t  aud_dbg_clk = 0u;       /* receiver audio clock mode (audio_s_clock_mode), 0 = no audio packets yet */
__xdata uint8_t  aud_dbg_clk_sts = 0u;   /* 0xFC16 after that, 7 = locked */

/* Multiplier and range of the receiver audio clock for the current ACR packets, 0 = none yet
 * (stock 0x8DCB, 0x996C) */
static uint8_t audio_s_clock_mode(uint32_t rate) {
    static __xdata uint32_t cts, n;
    uint8_t mode;
    cts = dwc_hdmi_read32(HDMI_PDEC_ACR_CTS) & 0x000FFFFFuL;
    n   = dwc_hdmi_read32(HDMI_PDEC_ACR_N) & 0x000FFFFFuL;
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
static void audio_s_path_init(void) {
    XREG(0xF061) |= 0x50u;
    XREG(0xF084) = 0x40u;
    XREG(0xF085) = 0x71u;
    XREG(0xF086) = 0x02u;
    XREG(0xF061) &= (uint8_t)~0x30u;
    XREG(0xF061) |= 0x20u;
    XREG(0xF0B9) |= 0x10u;
    XREG(0xF0BA) |= 0x32u;
    XREG(0xF0BB) |= 0x54u;
    XREG(0xF0B1) |= 0xF3u;
    XREG(0xF0B2) = 0x0Fu;
    XREG(0xF0B3) = 0x00u;
    XREG(0xF0B4) = 0xFFu;
    XREG(0xF0B5) = 0x1Fu;
    XREG(0xF0B6) = 0xDFu;
    XREG(0xF0B8) = 0x1Fu;
    XREG(0xF0B1) &= (uint8_t)~0x02u;
    XREG(0xF0B0) = (XREG(0xF0B0) & 0x0Fu) | 0x01u;     /* 16 bit, stereo */
    XREG(0xD2A2) = 0x08u;                    /* use the level in 0xD2A3 (09 = full, as stock) */
    XREG(0xD2A4) = 0x09u;
    XREG(0xD2A6) = 0x09u;
    XREG(0xD28E) = (XREG(0xD28E) & (uint8_t)~0x03u) | 0x02u;
    XREG(0xF00D) &= (uint8_t)~0x04u;
    XREG(0xF025) = 0x40u;
    XREG(0xF026) = 0x71u;
    XREG(0xF027) = 0x02u;
    XREG(0xF00D) |= 0x04u;
}
#endif

void audio_init(void) {
    audio_muted = 0u;
    audio_streaming = 0u;

#ifdef BOARD_MS2130S
    audio_s_path_init();
    XREG(0xD2A3) = (uint8_t)~audio_vol_gain[audio_vol_db];
#else
    /* 1. Initialize MS2130 audio I2S/FIFO bridge (0xF0A0..0xF0B6) */
    XREG(0xF0B1) |= 0xF3;
    XREG(0xF0B2)  = 0x0F;
    XREG(0xF0B3)  = 0x00;
    XREG(0xF0B4)  = 0xFF;
    XREG(0xF0B5)  = 0x1F;
    XREG(0xF0B6)  = 0xDF;
    XREG(0xF0B1) &= (uint8_t)~0x02;
    XREG(0xF0B0) |= 0x01;

    XREG(0xF0A0)  = 0x09;
    XREG(0xF0A1)  = 0x80;
    XREG(0xF0A2)  = 0x08;  /* bit 3 must stay set (0 = silent) */
    XREG(REG_AUD_GAIN) = audio_vol_gain[audio_vol_db]; /* 0xFF = unity, 0 = silent */
    XREG(0xF0A4)  = 0x08;
    XREG(0xF0A5)  = 0x00;

    /* 2. Enable audio clocks & HDMI->USB audio routing */
    XREG(0xF00D) |= 0x04;
    XREG(0xF061) |= 0x40;
    XREG(0xF098) |= 0x11;
    XREG(0xF084)  = 0x40;
    XREG(0xF085)  = 0x71;
    XREG(0xF086)  = 0x02;
#endif

    /* 3. Stop hardware audio packetizer and zero ping-pong SRAM */
    XREG(REG_AUD_PKT_CTRL) = AUD_PKT_STOP;
    for (uint16_t off = 0; off < DWC3_DMA_AUDIO_SIZE; off += 4u) {
        dwc3_mem_write32((uint16_t)(DWC3_DMA_AUDIO_BUF + off), 0uL);
    }

    /* 4. Configure default 48 kHz HDMI audio -> 48 kHz UAC ASRC */
    audio_asrc_configure(48000uL);

    /* 5. Timer tick (0xF051..0xF054, raises the Timer0 interrupt) as the audio clock
     * servo's crystal time base; set up like stock (0xF051 off, reload, ack, on) */
    XREG(0xF051) = 0x00u;
    XREG(0xF052) = (uint8_t)ACLK_RELOAD;
    XREG(0xF053) = (uint8_t)(ACLK_RELOAD >> 8);
    XREG(0xF054) = 0x00u;
    XREG(0xF051) = 0x01u;
#ifdef BOARD_MS2130S
    wd_init();
    if (wd_rec[2] >= WD_MAX_RESTARTS) return;   /* keeps restarting: leave it to the user */
#endif
    TR0 = 1;
    ET0 = 1;
    EA = 1;
}

void audio_on_hdmi_lock(void) {
    uint32_t rate;

    /* Mute HDMI RX audio during FIFO reset pulse to prevent clicks/pops on mode switches.
     * Keep the MS2130 ASRC (0xF841), I2S bridge (0xF0B1), and 0xF100 packetizer running
     * continuously so DWC3 Isoch IN EP 5 never starves or loses TRB ring phase. */
    dwc_hdmi_mod32(HDMI_AUD_MUTE_CTRL, HDMI_AUD_MUTE_MASK, HDMI_AUD_MUTE_MASK);

    /* Pulse HDMI RX audio FIFO reset & enable audio wrapper clock */
    dwc_hdmi_mod32(HDMI_AUD_FIFO_CTRL, 0x00000001uL, 0x00000001uL);
    XREG(0xFC3B) &= (uint8_t)~0x01;
#ifdef BOARD_MS2130S
    {
        uint8_t mode = audio_s_clock_mode(audio_detect_hdmi_rate());
        audio_s_clock_set(mode ? mode : 0x81u);
        aud_dbg_clk = mode;
    }
    delay_ms_approx(10u);
    aud_dbg_clk_sts = XREG(0xFC16) & 0x07u;
#else
    delay_ms_approx(2u);
#endif
    dwc_hdmi_mod32(HDMI_AUD_FIFO_CTRL, 0x00000001uL, 0x00000000uL);
    XREG(0xFC3B) |= 0x01;

    /* Detect HDMI ACR sample rate & update ASRC only if the rate actually changed */
    rate = audio_detect_hdmi_rate();
    if (rate != audio_last_rate) {
        audio_last_rate = rate;
        audio_asrc_configure(rate);
    }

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
    /* Mute HDMI RX audio output while no signal so there is no static/noise */
    dwc_hdmi_mod32(HDMI_AUD_MUTE_CTRL, HDMI_AUD_MUTE_MASK, HDMI_AUD_MUTE_MASK);
}

#ifdef BOARD_MS2130S
/* The divisions behind the rate and clock mode take too long to do at every poll (see
 * hdmirx_poll): only when N changed, or CTS or the link clock moved by more than 1/128 */
static __xdata uint32_t rate_cts = 0uL, rate_n = 0uL, rate_clk = 0uL;
static __xdata uint32_t rate_hz = 48000uL;
static __xdata uint8_t  rate_mode = 0u;

static uint8_t near(uint32_t a, uint32_t b) {
    return ((a > b) ? a - b : b - a) <= (b >> 7);
}

static void audio_rate_update(void) {
    static __xdata uint32_t cts, n, clk;
    cts = dwc_hdmi_read32(HDMI_PDEC_ACR_CTS) & 0x000FFFFFuL;
    n   = dwc_hdmi_read32(HDMI_PDEC_ACR_N) & 0x000FFFFFuL;
    clk = dwc_hdmi_read32(HDMI_CKM_RESULT) & 0xFFFFuL;
    if (n == rate_n && near(cts, rate_cts) && near(clk, rate_clk)) return;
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
    uint32_t rate = audio_detect_hdmi_rate();
#endif
    uint16_t fill;
    uint8_t  sts;

#ifdef BOARD_MS2130S
    audio_rate_update();
    rate = rate_hz;
#endif
    if (rate != audio_last_rate) {
        audio_last_rate = rate;
        audio_asrc_configure(rate);
    }
#ifdef BOARD_MS2130S
    {   /* the source's audio started or changed rate: the clock must follow */
        if (rate_mode && rate_mode != aud_dbg_clk) {
            audio_on_hdmi_lock();
            return 0u;
        }
    }
#endif
    if (aud_recover_holdoff) aud_recover_holdoff--;
    fill = (uint16_t)(dwc_hdmi_read32(HDMI_AUD_FIFO_FILL) & 0xFFFFuL);
    sts  = XREG(HDMI_AUD_FIFO_STS);
    aud_health = (rate > 48000uL) ? 0x02u : 0u;

    /* If HDMI RX audio FIFO latched full/overflowed (e.g. cold boot into 480p),
     * pulse FIFO reset cleanly so audio recovers automatically within ~100 ms. */
    if (fill >= 0x01F0u) {
        aud_wedge_ticks = 0u;
        audio_on_hdmi_lock();
        return 0u;
    }

    /*
     * Wedged RX audio FIFO: sample packets arrive (PDEC_AUD_STS bit 7) but the FIFO stays
     * empty with its under/overflow flags latched (0xE27C = 0x1D instead of 0x06). An
     * 88.2..192 kHz stream does this (the MS2130 audio path only handles <= 48 kHz; the
     * EDIDs don't offer more) and it stays wedged after the source goes back to 48 kHz.
     * FIFO reset, DMI resets, mute and ASRC toggles don't clear it; re-running the RX PHY
     * CDR init does (it costs a video glitch), so only try at <= 48 kHz, after ~0.5 s,
     * at most every ~3 s.
     */
    if ((XREG(HDMI_PDEC_AUD_STS) & 0x80u) && fill == 0u && (sts & 0x18u)) {
        aud_health |= 0x01u;
        if (rate <= 48000uL && !aud_recover_holdoff && ++aud_wedge_ticks >= 5u) {
            aud_wedge_ticks = 0u;
            aud_recover_holdoff = 30u;
            aud_dbg_recovers++;
            return 1u;
        }
    } else {
        aud_wedge_ticks = 0u;
    }
    return 0u;
}


__xdata uint8_t aud_dbg_end_timeouts = 0u; /* EP 5 End Transfers that never completed */
static __xdata uint8_t aud_ending_ticks = 0u;

#ifdef BOARD_MS2130S
/*
 * The stream can stop without any event: both TRBs ready, the last command an Update Transfer
 * from the packetizer, and no packet leaves. Seen under heavy control traffic, after minutes;
 * the cause is not known, and another Update Transfer did not help. The packetizer then no longer
 * writes its buffer, which it otherwise does every 2 ms. If a sample word is the same at two
 * polls, flip its lowest bit (a steady tone or silence can look the same too). If that is still
 * there at the next poll, nothing moves: restart the stream.
 */
__xdata uint8_t aud_dbg_stalls = 0u;        /* stalls found, each restarts the stream */
static __xdata uint32_t stall_word = 0uL;
static __xdata uint8_t  stall_mark = 0u;    /* 1 = stall_word is our changed sample */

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
    if (usb_hid_audio_alt() == 1u && !dwc3_ep_isoch_in_is_active() && !dwc3_ep_isoch_in_is_ending()) {
        dwc3_ep_cmd0(DWC3_EP_ISOCH_IN_PHYS, DWC3_DEPCMD_CLEARSTALL);
    }
}

void audio_stream_start(uint16_t cur_uframe) {
    if (audio_streaming) return;
    if (dwc3_ep_isoch_in_is_ending()) return;

    audio_streaming = 1u;
    aclk_restart();

    /* 1. Reset & configure Hardware Audio Packetizer (0xF100..0xF109) */
    XREG(REG_PKT_EVT_BASE_L) = (uint8_t)(DWC3_DMA_EVT_BUF & 0xFFu);
    XREG(REG_PKT_EVT_BASE_H) = (uint8_t)(DWC3_DMA_EVT_BUF >> 8);
    XREG(REG_AUD_PKT_CTRL)   = AUD_PKT_STOP;

    XREG(REG_AUD_PKT_BASE_L) = (uint8_t)(DWC3_DMA_AUDIO_BUF & 0xFFu);
    XREG(REG_AUD_PKT_BASE_H) = (uint8_t)(DWC3_DMA_AUDIO_BUF >> 8);
    XREG(REG_AUD_PKT_SIZE_L) = 0x00; /* Total ping-pong size, two halves */
    XREG(REG_AUD_PKT_SIZE_H) = (uint8_t)(DWC3_DMA_AUDIO_SIZE >> 8);
    XREG(REG_AUD_PKT_LEN_L)  = 0xC0; /* Isoch packet size = 0x00C0 (192 B = 1 ms @ 48 kHz 16b 2ch) */
    XREG(REG_AUD_PKT_LEN_H)  = 0x00;
    XREG(REG_AUD_PKT_TRB_L)  = (uint8_t)(DWC3_DMA_AUDIO_TRB & 0xFFu);
    XREG(REG_AUD_PKT_TRB_H)  = (uint8_t)(DWC3_DMA_AUDIO_TRB >> 8);

    /* 2. Pre-populate circular 3-TRB Isochronous ring in DWC3 SRAM while 0xF100=0 */
    dwc3_ep_isoch_in_prepare_hw_ring();

    /* 3. Enable hardware audio packetizer & immediately kick Isoch DEPSTRTXFER */
#ifdef BOARD_MS2130S
    XREG(0xF0B1) |= 0x02u;               /* restart the FIFO, as stock at each start */
    XREG(0xF0B1) &= (uint8_t)~0x02u;
    XREG(0xF0B0) |= 0x09u;
#endif
    XREG(REG_AUD_PKT_CTRL) = AUD_PKT_RUN;
    dwc3_ep_isoch_in_kick_hw_ring(DWC3_EP_ISOCH_IN_NUM, cur_uframe);
    if (!dwc3_ep_isoch_in_is_active()) {
        /* DEPSTRTXFER failed (e.g. Bus Expiry): reset state so next XFERNOTREADY retries */
        audio_streaming = 0u;
        XREG(REG_AUD_PKT_CTRL) = AUD_PKT_STOP;
    }
}

void audio_stream_stop(void) {
    audio_streaming = 0u;
    XREG(REG_AUD_PKT_CTRL) = AUD_PKT_STOP;
    dwc3_ep_isoch_in_stop(DWC3_EP_ISOCH_IN_NUM);
}

void audio_on_xfer_complete(void) {
    /* Isoch IN transfer ended (e.g. missed microframe during TMDS band switch):
     * clear state so the next XFERNOTREADY cleanly re-arms EP 5 + 0xF100. */
    dwc3_ep_isoch_in_on_xfer_complete();
    audio_streaming = 0u;
    XREG(REG_AUD_PKT_CTRL) = AUD_PKT_STOP;
}

void audio_on_xfer_not_ready(uint16_t cur_uframe) {
    if (audio_streaming) {
        /* Active Isoch ring expired/starved (e.g. during 32 ms cross-band TMDS PHY relock):
         * cleanly issue DEPENDXFER so the next XFERNOTREADY (~1 ms later) re-arms EP 5
         * with a fresh TRB ring and current microframe. */
        audio_stream_stop();
    } else {
        audio_stream_start(cur_uframe);
    }
}

static void audio_apply_gain(void) {
#ifdef BOARD_MS2130S
    /* attenuation: out = in x (256 - v) / 256, 0xFF = silent */
    XREG(0xD2A3) = audio_muted ? 0xFFu : (uint8_t)~audio_vol_gain[audio_vol_db];
#else
    XREG(REG_AUD_GAIN) = audio_muted ? 0u : audio_vol_gain[audio_vol_db];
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

void audio_set_volume(int16_t vol) {
    /* round to whole dB (vol is <= 0 in 1/256 dB) and clamp to 0..40 dB attenuation */
    int16_t db = (vol >= 0) ? 0 : (int16_t)((-(int32_t)vol + 128) >> 8);
    if (db > 40) db = 40;
    audio_vol_db = (uint8_t)db;
    audio_apply_gain();
}

int16_t audio_get_volume(void) {
    return (int16_t)(-(int16_t)audio_vol_db * 256);
}

uint8_t audio_get_gain(void) {
#ifdef BOARD_MS2130S
    return audio_muted ? 0u : audio_vol_gain[audio_vol_db];
#else
    return XREG(REG_AUD_GAIN);
#endif
}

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
