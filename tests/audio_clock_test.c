/* SPDX-License-Identifier: MIT */
/* Host test for the clock code in src/audio.c: a source, the device's divider and the USB host run at
 * their own rates, and the FIFO levels between them are followed exactly */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { printf("FAILED %s:%d: %s\n", __func__, __LINE__, #c); exit(1); } } while (0)
#define MS2130_REGS_H /* SFR declarations only SDCC understands */
#define AUDIO_TEST
#define __reentrant

static uint8_t regs[0x10001];
/* While wlog_on: every register access in order, with the value it left behind (reads too) */
static struct { uint16_t a; uint8_t v; } wlog[256];
static unsigned wlog_n, wlog_on;
static void wlog_add(uint16_t a) {
    if (wlog_n) wlog[wlog_n - 1].v = regs[wlog[wlog_n - 1].a];
    CHECK(wlog_n < 256);
    wlog[wlog_n++].a = a;
}
static uint8_t *xreg_at(uint16_t a) { if (wlog_on) wlog_add(a); return &regs[a]; }
#define XREG(a)   (*xreg_at(a))
#define XREG16(a) (*(uint16_t *)(void *)&regs[(a)])
#define REG_AUD_GAIN 0xF0A3u
#define REG_ASRC_CTRL 0xF841u
#define REG_ASRC_IN_RATE 0xF842u
#define REG_ASRC_OUT_RATE 0xF845u
#define REG_AUD_PKT_CTRL 0xF100u
#define REG_PKT_EVT_BASE_L 0xF10Cu
#define REG_AUD_PKT_BASE_L 0xF102u
#define REG_AUD_PKT_SIZE_L 0xF104u
#define REG_AUD_PKT_LEN_L 0xF106u
#define REG_AUD_PKT_TRB_L 0xF108u
#define AUD_PKT_STOP 0u
#define AUD_PKT_RUN 5u
#define HDMI_PDEC_ACR_CTS 0xE390u
#define HDMI_PDEC_ACR_N 0xE394u
#define HDMI_CKM_RESULT 0xE09Cu
#define HDMI_AUD_MUTE_CTRL 0xE260u
#define HDMI_AUD_MUTE_MASK 0x7FEuL
#define HDMI_AUD_FIFO_CTRL 0xE240u
#define HDMI_AUD_FIFO_FILL 0xE25Cu
#define HDMI_AUD_FIFO_STS 0xE27Cu
#define HDMI_PDEC_AUD_STS 0xE364u
static uint8_t EA, TR0, ET0;

/* --- the simulated world; t in seconds of the crystal --- */
static unsigned pkt_state_now(void);
static double t, host_ppm, src_ppm, tmds;      /* rates against the crystal */
static unsigned htot, vtot, acr_n_, acr_cts_, cts_dither;
static double k_px;                            /* TMDS clocks per pixel */
static double dev, src, sent, dev_max, dev_min, usb_max, usb_min;
static uint32_t trb[2]; static unsigned trb_i; static double next_pkt;
static unsigned active, polls;
static unsigned fifo_fill = 0x100;             /* RX audio FIFO, healthy */
static double frame_t(void) { return htot * (double)vtot * k_px / (tmds * (1 + src_ppm * 1e-6)); }

static int asleep;                             /* no SOFs */
static int uf_glitch;                          /* the next readings that are off by 220 ms */
uint16_t dwc3_uframe(void) { t += 8e-6; if (asleep) return 77; if (uf_glitch && pkt_state_now() == 1 && trb[0] + trb[1] != 384 && !--uf_glitch) return (uint16_t)(((uint64_t)(t * 8000 * (1 + host_ppm * 1e-6)) + 1760) & 0x3FFF); return (uint16_t)((uint64_t)(t * 8000 * (1 + host_ppm * 1e-6)) & 0x3FFF); }
static double fresh = 1;                       /* new values per sample: below 1 the audio itself repeats some */
static int right_only;                         /* the left channel doesn't change */
static double edge_at = -1, in_edge;           /* where the clocks meet, as a fraction of a sample (-1: nowhere) */
static int at_edge(void) { double f = dev - src - edge_at; f -= floor(f); return edge_at >= 0 && (f < 0.02 || f > 0.98); }
uint32_t dwc3_mem_read32(uint16_t a) {
    static uint16_t v;
    if (a == 0xF868 || a == 0xF878) return trb[a == 0xF878];
    CHECK((a >= 0xF000 && a < 0xF0C0) || (a >= 0xF200 && a < 0xF2C0));
    /* loud noise; at an edge one sample in ten is the one before */
    static double acc;
    if ((acc += fresh) < 1) return v * 0x10001u;
    acc -= 1;
    if (!at_edge() || rand() % 10) v = (uint16_t)(rand() & 0x7FFF);
    return right_only ? (uint32_t)v << 16 | 0x1234u : v * 0x10001u;
}
void dwc3_mem_write32(uint16_t a, uint32_t v) { (void)a; (void)v; }
uint32_t dwc_hdmi_read32(uint16_t a) {
    if (a == HDMI_PDEC_ACR_CTS) return acr_cts_ + (cts_dither ? polls % 3u : 0u);
    if (a == HDMI_PDEC_ACR_N) return acr_n_;
    if (a == HDMI_CKM_RESULT) return (uint32_t)(tmds / 1000 * 64 / 375);
    return a == HDMI_AUD_FIFO_FILL ? fifo_fill : 0;
}
void dwc_hdmi_mod32(uint16_t a, uint32_t m, uint32_t v) { *xreg_at(a) = (uint8_t)((regs[a] & ~m) | (v & m)); }
uint32_t hdmirx_get_frame_ticks_now(void) { double f = frame_t(); return (uint32_t)(floor((floor(t / f) + 1) * f * 24e6) - floor(floor(t / f) * f * 24e6)); }
uint16_t hdmirx_get_input_htot(void) { return (uint16_t)htot; }
uint16_t hdmirx_get_input_vtot(void) { return (uint16_t)vtot; }
void video_genlock_poll(void) {}
void delay_ms_approx(uint8_t ms) { t += ms / 1000.0; }
uint8_t dwc3_ep_isoch_in_is_ending(void) { return 0; }
uint8_t dwc3_ep_isoch_in_is_active(void) { return (uint8_t)active; }
void dwc3_ep_isoch_in_force_end_done(void) {}
void dwc3_ep_isoch_in_prepare_hw_ring(void) { trb[0] = trb[1] = 192; }
void dwc3_ep_isoch_in_kick_hw_ring(uint16_t u) { (void)u; active = 1; }
void dwc3_ep_isoch_in_stop(void) { active = 0; }
void dwc3_ep_isoch_in_on_xfer_complete(void) { active = 0; }
void dwc3_ep_cmd0(uint8_t e, uint8_t c) { (void)e; (void)c; }
uint8_t usb_hid_audio_alt(void) { return 1; }

#include "../src/hw.h"
#include "../src/audio.c"
static unsigned pkt_state_now(void) { return pkt_state; }
void run_table(const regop_t *p) { (void)p; regs[0xF084] = 64; regs[0xF085] = 0x71; regs[0xF086] = 2; }

static const unsigned sim_n[10] = { 86, 73, 60, 77, 94, 64, 81, 68, 89, 72 };
static const double sim_cost[9] = { 1099, 739, 1202, 833, 1308, 1175, 1271, 975, 952 };
static void step(double dt) {                  /* the hardware, between two main loop passes */
    static double last;
    double nm = regs[0xF084] / (double)(regs[0xF085] | (regs[0xF086] & 3) << 8) * 625 / 64;
    t += dt;
    dev += (t - last) * 48000 * nm;
    src += (t - last) * 48000 * (1 + src_ppm * 1e-6);
    {                                          /* what a change of the divider costs the real clock */
        static unsigned n_old = 64; unsigned i;
        for (i = 0; i + 1 < 10; i++) if (n_old == sim_n[i] && regs[0xF084] == sim_n[i + 1]) dev += sim_cost[i] / 744661.0;
        n_old = regs[0xF084];
    }
    if (at_edge()) in_edge += t - last;
    last = t;
    t0_ticks = (uint32_t)(t * 24e6 / 11265);
    while (active && t >= next_pkt) {
        trb[trb_i ^= 1] = regs[0xF106]; sent += regs[0xF106] / 4;
        next_pkt += 1e-3 / (1 + host_ppm * 1e-6);
    }
}

static void run(double secs, double settle, double pass) {
    double end = t + secs, go = t + settle, p10 = t, base_src = 0, base_usb = 0; int on = 0;
    dev_max = usb_max = -1e9; dev_min = usb_min = 1e9;
    while (t < end) {
        step(pass * (0.5 + rand() / (double)RAND_MAX));
        if (t >= p10) { p10 = t + 0.104; polls++; audio_watchdog_poll(); audio_poll_rate(); }
        audio_poll();
        if (t > go) {
            double a = dev - src, b = dev - sent;
            if (!on) { on = 1; base_src = a; base_usb = b; }
            a -= base_src; b -= base_usb;
            if (a > dev_max) dev_max = a;
            if (a < dev_min) dev_min = a;
            if (b > usb_max) usb_max = b;
            if (b < usb_min) usb_min = b;
        }
    }
}

static void mode(double khz, unsigned h, unsigned v, double k, unsigned n, unsigned cts, double sppm, double hppm) {
    tmds = khz * 1000; htot = h; vtot = v; k_px = k; acr_n_ = n; acr_cts_ = cts; src_ppm = sppm; host_ppm = hppm;
    next_pkt = t; audio_on_hdmi_unlock();
    audio_stream_stop(); audio_stream_start(0);
}

static void locks(const char *name, double secs, double pass) {
    double q;
    run(secs, 12, pass);
    q = src_dbg_q / 16.777216;
    printf("%-34s source %+7.2f ppm, measured %+7.2f; device-source %.3f samples, USB FIFO %.1f, packets +%u -%u missed %u\n",
           name, src_ppm, q, dev_max - dev_min, usb_max - usb_min, pkt_dbg_long, pkt_dbg_short, pkt_dbg_miss);
    CHECK(src_dbg_lock && (regs[0xF841] & 8));
    CHECK(fabs(q - src_ppm) < 0.4);
    CHECK(dev_max - dev_min < 0.8);            /* a sample is lost or repeated once in minutes at most */
    CHECK(usb_max - usb_min < (pass > 1e-3 ? 150 : 75)); /* 48 is one packet; the FIFO has ~180 to both sides. Slow
                                                * passes count packets by time, not exactly */
    CHECK(pkt_dbg_miss == 0);
}

/* The receiver PLL setting for the audio rate (audio_rx_pll_lock()), and that a change of it is
 * written with the audio FIFO in reset. want: FC05, FC08, FC00 as written, with the PLL in reset */
static void pll_writes(unsigned *i, uint8_t fc05, uint8_t fc08, uint8_t fc00) {
    static const uint16_t seq[] = { 0xFC01, 0xFC00, 0xF063, 0xFC01, 0xFC00, 0xFC02, 0xFC03, 0xFC04, 0xFC05,
                                    0xFC06, 0xFC07, 0xFC08, 0xFC0F, 0xFC00, 0xF063, 0xFC01, 0xFC10 };
    const uint8_t val[] = { 0x00, 0x07, 0x00, 0x00, fc00, 0xD0, 0x20, 0x10, fc05,
                            0x01, 0x20, fc08, 0x00, (uint8_t)(fc00 & 0xF0), 0x14, 0x02, 0x01 };
    static const uint8_t mask[] = { 0x40, 0x07, 0x04, 0x02, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x14, 0x02, 0xFF };
    for (unsigned k = 0; k < 17; k++, ++*i) {
        CHECK(*i < wlog_n && wlog[*i].a == seq[k]);
        CHECK((wlog[*i].v & mask[k]) == val[k]);
    }
}
static void wlog_start(void) { wlog_n = 0; wlog_on = 1; }
static void wlog_end(void) {                   /* keep the accesses the checks are about */
    unsigned n = 0;
    wlog_add(0); wlog_on = 0;
    for (unsigned i = 0; i + 1 < wlog_n; i++) {
        uint16_t a = wlog[i].a;
        if ((a >= 0xFC00 && a <= 0xFC10) || a == 0xF063 || a == 0xFC3B || a == HDMI_AUD_FIFO_CTRL) wlog[n++] = wlog[i];
    }
    wlog_n = n;
}
/* The first step of a lock: FIFO into reset, then the setting for up to 48 kHz, whatever the rate was */
static void pll_lock_is(uint8_t band, uint8_t fc05, uint8_t fc08) {
    unsigned i = 2;
    wlog_start(); audio_rx_pll_lock(band); wlog_end();
    CHECK(wlog_n == 19 && wlog[0].a == HDMI_AUD_FIFO_CTRL && (wlog[0].v & 1) && wlog[1].a == 0xFC3B && !(wlog[1].v & 1));
    pll_writes(&i, fc05, fc08, 0x67);
}
/* A poll or a lock (with the FIFO reset it starts with) that finds this N at 148.5 MHz */
static void pll_rate_is(int lock, unsigned n, int changes, uint8_t fc05, uint8_t fc08, uint8_t fc00, uint32_t asrc_in) {
    unsigned i = 0;
    acr_n_ = n;
    wlog_start(); if (lock) audio_on_hdmi_lock(); else audio_poll_rate(); wlog_end();
    if (changes) {
        CHECK(i + 2 < wlog_n && wlog[i].a == HDMI_AUD_FIFO_CTRL && (wlog[i].v & 1) && wlog[i + 1].a == 0xFC3B && !(wlog[i + 1].v & 1));
        i += 2;
        pll_writes(&i, fc05, fc08, fc00);
    } else if (lock) {
        CHECK(wlog_n == 4 && (wlog[0].v & 1) && !(wlog[1].v & 1)); i = 2;
    }
    if (changes || lock) {
        CHECK(i + 2 == wlog_n && wlog[i].a == HDMI_AUD_FIFO_CTRL && !(wlog[i].v & 1) && wlog[i + 1].a == 0xFC3B && (wlog[i + 1].v & 1));
    } else CHECK(wlog_n == 0);
    CHECK((regs[0xF842] | regs[0xF843] << 8 | (uint32_t)regs[0xF844] << 16) == asrc_in);
    CHECK(audio_get_rate() == asrc_in);
}
/* The first poll that finds a rate of another class: nothing is written, the rate stays */
static void pll_poll_waits(unsigned n, uint32_t rate_was) { pll_rate_is(0, n, 0, 0, 0, 0, rate_was); }
/* Polls with the FIFO wedged, each recovery followed by what hdmirx_poll() does then: how many? */
static unsigned wedged_polls(unsigned n) {
    unsigned r = 0;
    while (n--) if (audio_poll_rate()) { r++; audio_on_hdmi_lock(); }
    return r;
}
static void pll_test(void) {
    double t_was = t;
    tmds = 148500e3; htot = 2200; vtot = 1125; k_px = 1; acr_cts_ = 148500; acr_n_ = 6144;
#ifdef BOARD_MS2131
    /* up to 48 kHz: one setting in every TMDS band (04/40 disturbed the audio at 480p) */
#define LOW_BAND_05 0x06
#define LOW_BAND_08 0x00
#define MID_BAND_05 0x06
#define MID_BAND_08 0x00
#else
    /* up to 48 kHz: 05/80 from 50 to 100 MHz as before, and not 04/40 below it any more */
#define LOW_BAND_05 0x06
#define LOW_BAND_08 0x00
#define MID_BAND_05 0x05
#define MID_BAND_08 0x80
#endif
    pll_lock_is(0, LOW_BAND_05, LOW_BAND_08); pll_lock_is(1, MID_BAND_05, MID_BAND_08); pll_lock_is(2, 0x06, 0x00);
    pll_rate_is(1, 6144, 0, 0, 0, 0, 48000);
    pll_rate_is(0, 6144, 0, 0, 0, 0, 48000);
    pll_rate_is(0, 5645, 0, 0, 0, 0, 44100);   /* 44.1 kHz: the resampler only */
    /* a higher rate has to be there at two polls in a row: one reading (a CTS left from another mode) is none */
    pll_poll_waits(12288, 44100);
    pll_rate_is(0, 5645, 0, 0, 0, 0, 44100);
    pll_poll_waits(12288, 44100);              /* the reading before the last doesn't count */
    pll_rate_is(0, 12288, 1, 0x05, 0x80, 0x37, 96000); CHECK(!(audio_get_health() & 2) && !(regs[0xF841] & 8));
    pll_rate_is(0, 12288, 0, 0, 0, 0, 96000);
    pll_rate_is(0, 11290, 0, 0, 0, 0, 88200);
    acr_cts_ = 0; pll_poll_waits(11290, 88200); acr_cts_ = 148500; /* nor is one poll without ACR values */
    pll_rate_is(0, 11290, 0, 0, 0, 0, 88200);
    /* a relock writes what it always did, in any band, and the lock after it finds the rate again */
    pll_lock_is(0, LOW_BAND_05, LOW_BAND_08); pll_lock_is(2, 0x06, 0x00);
    pll_rate_is(1, 11290, 1, 0x05, 0x80, 0x37, 88200);
    pll_rate_is(1, 11290, 0, 0, 0, 0, 88200);  /* a FIFO reset without a relock keeps it */
    /* above 96 kHz: not supported. The setting is a guess, the resampler stays on, health says so */
    pll_poll_waits(24576, 88200);
    pll_rate_is(0, 24576, 1, 0x04, 0x40, 0x17, 192000); CHECK((audio_get_health() & 2) && !(regs[0xF841] & 8));
    pll_rate_is(0, 22579, 0, 0, 0, 0, 176400); CHECK((audio_get_health() & 2) && !(regs[0xF841] & 8));
    pll_poll_waits(6144, 176400);
    pll_rate_is(0, 6144, 1, 0x06, 0x00, 0x67, 48000); CHECK(!audio_get_health());  /* back to the band of the last lock */
    /* a source that is there with 96 kHz: the lock starts from the 48 kHz setting, and the rate found
     * while the FIFO is in reset brings its own. Signal loss in between changes nothing about that */
    pll_lock_is(1, MID_BAND_05, MID_BAND_08);
    pll_rate_is(1, 12288, 1, 0x05, 0x80, 0x37, 96000);
    audio_on_hdmi_unlock();
    pll_lock_is(2, 0x06, 0x00);
    pll_rate_is(1, 12288, 1, 0x05, 0x80, 0x37, 96000);
    /* a wedged FIFO above 48 kHz: two recoveries, then no more until the FIFO has run */
    regs[HDMI_PDEC_AUD_STS] = 0x80; regs[HDMI_AUD_FIFO_STS] = 0x1D; fifo_fill = 0;
    CHECK(wedged_polls(200) == 2 && (audio_get_health() & 1));
    CHECK(wedged_polls(200) == 0);
    fifo_fill = 0x100; CHECK(wedged_polls(1) == 0 && !audio_get_health()); fifo_fill = 0;
    CHECK(wedged_polls(200) == 2);
    /* up to 48 kHz: every 3 s, as before */
    pll_lock_is(2, 0x06, 0x00);
    pll_rate_is(1, 6144, 0, 0, 0, 0, 48000);
    CHECK(wedged_polls(200) >= 5);
    regs[HDMI_PDEC_AUD_STS] = 0; regs[HDMI_AUD_FIFO_STS] = 0; fifo_fill = 0x100;
    pll_rate_is(0, 6144, 0, 0, 0, 0, 48000);
    audio_stream_stop();
    t = t_was;
    printf("receiver PLL follows the audio rate: ok\n");
}

int main(void) {
    srand(1);
    audio_init(); CHECK(!(regs[0xF841] & 8));
    pll_test();
    mode(65000, 1344, 806, 1, 6144, 65000, -30.6, -36);        locks("1024x768, Pi 5", 120, 3e-4);
    mode(148500, 2200, 1125, 1, 6144, 148500, 35, 60);         locks("1080p60", 120, 3e-4);
    mode(148351.648, 2200, 1125, 1, 5824, 140625, -90, 40);    locks("1080p59.94", 120, 3e-4);
    mode(297000, 2640, 2250, 1, 6144, 297000, 120, -100);      locks("2160p50 as 297 MHz", 120, 3e-4);
    mode(222750, 2200, 1125, 1.5, 6144, 222750, 5, -5);        locks("1080p60, 12-bit", 120, 3e-4);
    mode(27000, 858, 525, 1, 6144, 27000, 0, 0);               locks("480p", 120, 3e-4);
    cts_dither = 1;
    mode(148500, 2200, 1125, 1, 6144, 148499, 0, 20);          run(60, 12, 3e-4); CHECK(src_dbg_lock);
    cts_dither = 0;
    mode(148500, 2200, 1125, 1, 6144, 148500, 50, -50);        locks("slow main loop (4 ms passes)", 120, 4e-3);

    /* Wherever the clocks meet, the phase ends up away from there and is only moved for that */
    CHECK(edge_dbg_moves == 0);
    for (int i = 0; i < 10; i++) {
        uint8_t m;
        edge_at = i / 10.0;
        mode(148500, 2200, 1125, 1, 6144, 148500, 22, -14); run(20, 10, 3e-4);
        m = edge_dbg_moves; in_edge = 0; run(60, 1, 3e-4);
        printf("clocks meet at %.1f: %u moves at first, %u in a minute, %.0f ms there\n", edge_at, m, (uint8_t)(edge_dbg_moves - m), in_edge * 1e3);
        CHECK(in_edge < 0.15);
        edge_dbg_moves = 0;
        right_only = 1;
    }
    right_only = 0;
    edge_at = -1;

    /* Audio that repeats samples itself (24, 32 and 44.1 kHz as 48, nearest neighbour) is no crossing */
    {
        static const double f[] = { 0.5, 2 / 3.0, 0.91875 };
        for (int i = 0; i < 3; i++) {
            uint8_t m = edge_dbg_moves;
            mode(148500, 2200, 1125, 1, 6144, 148500, 18, 18); fresh = f[i]; run(120, 10, 3e-4); fresh = 1;
            m = (uint8_t)(edge_dbg_moves - m);
            printf("%.1f kHz sent as 48: %u moves in 2 minutes\n", 48 * f[i], m);
            CHECK(m <= 6);
            /* and a crossing is noticed again soon after it */
            run(3, 1, 3e-4); m = edge_dbg_moves; edge_at = dev - src - floor(dev - src);
            run(10, 1, 3e-4); CHECK(edge_dbg_moves != m); edge_at = -1; run(10, 1, 3e-4);
        }
    }

    /* The clocks drift apart while USB sleeps: no walk back over whole samples after it */
    for (int s = 60; s <= 1800; s *= 5) {
        double d;
        mode(148500, 2200, 1125, 1, 6144, 148500, 18, 18); run(60, 30, 3e-4);
        audio_stream_stop(); asleep = 1; run(s, 0, 3e-4); asleep = 0; next_pkt = t; audio_stream_start(0);
        d = dev - src; run(20, 0, 3e-4); d -= dev - src;
        printf("%d s without SOFs: device moved %.2f samples after it\n", s, fabs(d));
        CHECK(fabs(d) < 0.5);
    }

    /* One wrong USB time while a changed packet is counted must not start a long row of changed packets */
    {
        unsigned n;
        mode(148500, 2200, 1125, 1, 6144, 148500, -30, 36); run(20, 10, 3e-4);
        n = pkt_dbg_long + pkt_dbg_short; uf_glitch = 1; run(10, 0, 3e-4);
        n = pkt_dbg_long + pkt_dbg_short - n;
        printf("wrong USB time: %s, %u changed packets in 10 s, USB FIFO moved %.0f samples\n", uf_glitch ? "NOT REACHED" : "reached", n, usb_max - usb_min);
        CHECK(!uf_glitch); CHECK(usb_max - usb_min < 100);
    }

    /* 32 / 44.1 kHz, a rate that is too far off, and switching the lock off: ASRC on, the servo as before */
    mode(148500, 2200, 1125, 1, 6272, 165000, 0, 20);          run(60, 30, 3e-4);
    CHECK(!src_dbg_lock && !(regs[0xF841] & 8) && audio_get_rate() == 44100 && regs[0xF106] == 192);
    mode(148500, 2200, 1125, 1, 6144, 148500, 400, 20);        run(30, 10, 3e-4);
    CHECK(!src_dbg_lock && !(regs[0xF841] & 8));
    mode(148500, 2200, 1125, 1, 6144, 148500, 20, 36);         run(20, 10, 3e-4); CHECK(src_dbg_lock);
    aclk_dbg_on = 3; run(200, 150, 3e-4);
    printf("servo only: USB FIFO %.1f\n", usb_max - usb_min);
    CHECK(!src_dbg_lock && !(regs[0xF841] & 8) && usb_max - usb_min < 75);
    aclk_dbg_on = 1; run(3, 1, 3e-4); CHECK(src_dbg_lock);
    audio_on_hdmi_unlock(); CHECK(!src_dbg_lock);
    puts("audio clock tests passed");
    return 0;
}
