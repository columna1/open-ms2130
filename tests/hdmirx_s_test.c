/* SPDX-License-Identifier: MIT */
/* Runs the MS2130S receiver code of src/hdmirx.c against simulated registers. The simulated
 * link follows what the test card did live (docs/MS2130S.md). */
#include "test_common.h"


static uint8_t regs[0x10000];
static uint8_t *simreg(unsigned addr);
#define XREG(addr) (*simreg(addr)) /* lets the simulated hardware react before every access */
static uint8_t *simreg32(unsigned addr);
#define XREG16(addr) (*(uint16_t *)(void *)simreg(addr))
#define XREG32(addr) (*(uint32_t *)(void *)simreg32(addr))
#include "../src/ms2130_regs.h"
/* variables at an address for SDCC, here the simulated registers */
#define REG_CLK_USB0 XREG(0xF005)
#define REG_CLK_USB1 XREG(0xF00B)
#define REG_PLL_GATE XREG(0xF00E)
#include "../src/hw.c"
#include "../src/hdmirx.c"

/* --- the rest of the firmware --- */
static uint32_t frames;
static int usb_polls;
uint16_t dwc3_uframe(void) { return (uint16_t)(frames & 0x3FFFu); }
void usb_hid_poll(void) { usb_polls++; }
uint8_t uvc_is_streaming(void) { return 0; }
static int told_locked = 0;  /* what the video stream was told last */
static uint16_t told_w;      /* input width the picture was started with */
static uint8_t told_cs;      /* and the format */
void uvc_on_hdmi_locked(void);
void uvc_on_hdmi_unlocked(void) { CHECK(told_locked && !hdmirx_is_locked()); told_locked = 0; }
static uint8_t video_cs = 0, video_full;
void video_set_input_colorspace(uint8_t cs, uint8_t full) { video_cs = cs; video_full = full; }
void uvc_on_hdmi_locked(void) {
    uint16_t h;
    CHECK(!told_locked && hdmirx_is_locked() && hdmirx_get_input_size(&told_w, &h));
    told_locked = 1; told_cs = video_cs;
}
static int blanked;
uint8_t video_is_live(void) { return (uint8_t)told_locked; }
uint8_t video_receiver_clock(void) { return 7; }        /* locked; the clock itself is in video_s_test.c */
void video_blank(uint8_t on) { CHECK(told_locked); blanked = on; }
uint8_t audio_is_streaming(void) { return 0; }
static int audio_locked, audio_polls, audio_wedged;
void audio_on_hdmi_lock(void) { CHECK(hdmirx_is_locked()); audio_locked = 1; audio_wedged = 0; }
void audio_on_hdmi_unlock(void) { CHECK(!hdmirx_is_locked()); audio_locked = 0; }
uint8_t audio_poll_rate(void) { CHECK(audio_locked && hdmirx_is_locked()); return (uint8_t)audio_wedged; }
void audio_watchdog_poll(void) { audio_polls++; }
void uvc_stall_poll(void) { }
static int stall_polls;
void audio_stall_poll(void) { stall_polls++; }
static unsigned clock_part;
void audio_clock_poll(uint8_t part) { CHECK(part == clock_part); clock_part = (part + 1) % 4; }   /* all four, in turn */

/* --- source, cable, PHY and mode detector --- */
static struct { uint16_t clk, w, h, htot; uint8_t cd; } src;
static uint16_t phy[256];
static int phy_dead, phy_ops, bad_eq_mask, always_errors, no_timing, hcount;
static unsigned last_addr;
static int gcp_gone;              /* a core reset forgets the last General Control Packet: this many polls without one */

static uint32_t get32(unsigned a) { return regs[a] | regs[a+1] << 8 | regs[a+2] << 16 | (uint32_t)regs[a+3] << 24; }
static void put32(unsigned a, uint32_t v) { for (int i = 0; i < 4; i++) regs[a+i] = (uint8_t)(v >> (8 * i)); }

static int eq_is_bad(void) {
    int i = phy[0x31] == 0x111F ? 0 : phy[0x31] == 0x211F ? 1 : 2;
    return bad_eq_mask >> i & 1;
}

static void hardware(void) {
    /* A write to the last byte of a word completes it */
    if (last_addr == HDMI_ICLR + 3) { put32(HDMI_ISTS, get32(HDMI_ISTS) & ~get32(HDMI_ICLR)); put32(HDMI_ICLR, 0); }
    if (last_addr == HDMI_PHY_I2C_OP + 3 && get32(HDMI_PHY_I2C_OP)) {
        uint8_t r = regs[HDMI_PHY_I2C_ADDR];
        CHECK(!(regs[HDMI_ISTS + 3] & 0x70)); /* the last result must have been acknowledged */
        phy_ops++;
        if (!phy_dead) {
            if (regs[HDMI_PHY_I2C_OP] == 1) phy[r] = (uint16_t)get32(HDMI_PHY_I2C_DATAI);
            else put32(HDMI_PHY_I2C_DATAO, phy[r]);
            regs[HDMI_ISTS + 3] |= 0x10;
        }
        put32(HDMI_PHY_I2C_OP, 0);
    }
    if (last_addr == HDMI_CORE_SW_RST + 3) { gcp_gone = 2; regs[HDMI_STS + 3] &= 0x0F; }
    last_addr = 0;
}

static uint8_t *simreg(unsigned addr) {
    CHECK(addr >= 0xD1C0 && addr < 0x10000);
    CHECK(addr < 0xF900 || (addr < 0xFA00 ? regs[0xF062] & 0x80 : (addr & 0xFFC0) == 0xFC00));
    CHECK(addr < 0xFC00 || addr > 0xFC20); /* the MS2130's receiver PLL is not used on the S */
    hardware();
    last_addr = addr;
    return &regs[addr];
}

static uint8_t *simreg32(unsigned addr) {
    uint8_t *p = simreg(addr);
    last_addr = addr + 3;             /* its last byte is written, too */
    return p;
}

/* What the receiver shows after 100 ms */
static void settle(void) {
    int hpd = (regs[0xF063] & 8) && (regs[0xE000] & 1);
    int on = src.clk && hpd, live;
    hardware();
    if (!hpd) hcount++;
    regs[0xE003] = src.clk ? 0x0F : 0;
    put32(HDMI_CKM_RESULT, on ? 0x30000u | src.clk : 0x10000u);
    live = on && (regs[HDMI_VIDEO_CTRL + 3] & 0x30) == 0x10 && !phy_dead && !no_timing
        && phy[0x32] == (src.clk > 34125 ? 0x4445 : 0x4444);
    put32(HDMI_MD_STS, live ? 0x7F07 : 0);
    put32(HDMI_STS, 0x0F000040u | (uint32_t)(live && !gcp_gone ? src.cd : 0) << 28);
    if (gcp_gone) gcp_gone--;
    if (live) { /* otherwise the old size stays readable, as on the card */
        put32(0xE14C, (uint32_t)src.htot << 16);
        put32(HDMI_MD_HACT_PX, src.w);
        put32(HDMI_MD_VAL, src.h);
    }
    uint32_t e = !(regs[0xE800] & 0x10) ? 0 : live && (eq_is_bad() || always_errors) ? 0x8123 : 0x8000;
    put32(0xE824, e << 16);
    put32(0xE828, e << 16 | e);
}

static void run(int polls) {
    while (polls--) {
        settle();
        frames += 800;
        for (int i = 0; i < 16 + 8; i++) hdmirx_poll();   /* the gate, then a part per pass */
    }
    settle();
}

static void source(uint16_t clk, uint16_t w, uint16_t h, uint16_t htot, uint8_t cd) {
    src.clk = clk; src.w = w; src.h = h; src.htot = htot; src.cd = cd;
}

/* The start-up code clears the RAM, then the receiver is set up */
static void power_up(void) {
    hdmi_locked = 0;
    hdmi_dbg_hpd_hold = hdmi_dbg_edid_loads = hdmi_stable_cnt = hdmi_unlock_cnt = 0;
    hdmi_poll_div = 0;
    hdmi_last_cs = hdmi_last_full = hdmi_dbg_avi_q = hdmi_dbg_avi_vic = hdmi_dbg_hpd_idle = hdmi_dbg_hpd_raises = 0;
    hdmirx_init(NULL);
}

static void boot(void) {
    memset(regs, 0, sizeof(regs)); memset(phy, 0, sizeof(phy));
    memset(&src, 0, sizeof(src));
    regs[0xD1D6] = 7; phy[3] = 0x100; phy[0x32] = phy[0x52] = phy[0x72] = 0x4440;
    phy_dead = bad_eq_mask = always_errors = no_timing = hcount = 0;
    hdmi_dbg_rx_state = 0; hdmi_dbg_acquires = 0; hdmi_dbg_eq = 0; hdmi_unlock_cnt = 0; hdmi_s_tries = 0;
    power_up();
    hardware();
}

static void expect_size(uint16_t w, uint16_t h) {
    uint16_t gw = 0, gh = 0;
    CHECK(hdmirx_is_locked() && hdmirx_get_input_size(&gw, &gh));
    CHECK(gw == w && gh == h);
}

static void test_init(void) {
    uint8_t sum = 0;
    boot();
    CHECK(hdmi_dbg_rx_clk == 7 && regs[0xF014] == 0x33 && regs[0xF061] == 0x0D);
    CHECK(get32(0xE094) == 0x0112FFF0 && get32(0xE098) == 0xFFFF0800 && get32(0xE080) == 0x30150020);
    CHECK(get32(0xE084) == 0x3F18 && get32(0xE144) == 0x223A && get32(0xE16C) == 0xA92 && get32(0xE174) == 0x11000000);
    CHECK(get32(0xE240) == 0x20000 && get32(0xE800) == 0x4F10 && get32(0xE2C0) == 0x50 && get32(0xE090) == 0x20000000);
    CHECK(get32(0xEFF0) == 16);
    CHECK(phy[2] == 0x2260 && phy[0x2A] == 0x324A && phy[8] == 0x20 && phy[0x0D] == 2);
    CHECK(phy[0x31] == 0x111F && phy[0x32] == 0x4444 && phy[0x72] == 0x4444);
    for (int i = 0; i < 128; i++) sum = (uint8_t)(sum + regs[0xF900 + i]);
    CHECK(sum == 0 && regs[0xF901] == 0xFF && !(regs[0xF062] & 0x80));
    CHECK((regs[0xF063] & 8) && (regs[0xE000] & 1));
}

static void test_modes(void) {
    static const struct { uint16_t clk, w, h, htot; } m[] = {
        { 4296, 640, 480, 800 }, { 11093, 1024, 768, 1344 }, { 12658, 1280, 720, 1650 },
        { 25318, 1920, 1080, 2200 }, { 41214, 2560, 1440, 2720 }, { 50636, 3840, 2160, 4400 } };
    boot();
    run(5);
    CHECK(!hdmirx_is_locked() && hdmi_dbg_acquires == 0);
    for (unsigned i = 0; i < sizeof(m) / sizeof(m[0]); i++) { /* without a gap in the clock */
        source(m[i].clk, m[i].w, m[i].h, m[i].htot, 0);
        run(8);
        expect_size(m[i].w, m[i].h);
        CHECK(hdmirx_get_input_htot() == m[i].htot);
    }
    CHECK(hdmi_dbg_acquires == 6 && phy[0x32] == 0x4445 && hdmi_dbg_eq == 0);
    run(100);
    CHECK(hdmi_dbg_acquires == 6); /* a good link is left alone */
    audio_polls = 0; audio_wedged = 1; run(10);
    CHECK(audio_polls == 10 && !audio_wedged); /* ~10 Hz, and a wedged FIFO is restarted */
}

/* Constant control requests: a main loop pass takes 12 ms. Both the poll and the stall check go on. */
static void test_slow_loop(void) {
    boot(); audio_polls = stall_polls = 0;
    for (int i = 0; i < 1000; i++) { settle(); frames += 96; hdmirx_poll(); }    /* 12 s */
    CHECK(audio_polls >= 45 && stall_polls >= 240);
}

static void test_loss(void) {
    uint16_t w, h;
    boot();
    source(11093, 1024, 768, 1344, 0); run(6); expect_size(1024, 768);
    src.clk = 0; run(1);
    CHECK(!hdmirx_is_locked() && !hdmirx_get_input_size(&w, &h)); /* the old size is still in the registers */
    run(3);
    CHECK(get32(0xE090) == 0x20000000 && phy[3] == 0x100 && phy[0x31] == 0x111F);
    source(25318, 1920, 1080, 2200, 0); run(6); expect_size(1920, 1080);
    source(25318, 1280, 720, 1650, 0); run(4); expect_size(1280, 720); /* same clock */
    CHECK(hdmi_dbg_acquires == 2);
}

/* The first signal after a start is limited range RGB: the video side starts with full range */
static void test_first_range(void) {
    video_full = 1;
    boot();
    put32(HDMI_PDEC_AVI_HB, 0x0D02u); put32(HDMI_PDEC_AVI_PB, 0x40000u);
    source(25318, 1920, 1080, 2200, 0); run(6); expect_size(1920, 1080);
    CHECK(video_cs == HDMI_CS_RGB && !video_full);
    put32(HDMI_PDEC_AVI_PB, 0x80000u); run(6);
    CHECK(video_full);
}

/* 2160p60 as YCbCr 4:2:0, a gap, then RGB: the video side has to hear about it too */
static void test_colour_after_loss(void) {
    boot();
    put32(HDMI_PDEC_AVI_HB, 0x0D02u); put32(HDMI_PDEC_AVI_PB, 0x60u);
    source(50637, 1920, 2160, 2200, 0); run(6); expect_size(3840, 2160);
    CHECK(video_cs == HDMI_CS_YCBCR420);
    src.clk = 0; run(4);
    put32(HDMI_PDEC_AVI_PB, 0x40000u);   /* limited range: full range told it anyway */
    source(25318, 1920, 1080, 2200, 0); run(6); expect_size(1920, 1080);
    CHECK(video_cs == HDMI_CS_RGB);
}

/* The InfoFrame of the new signal comes in after the timing, or before the old signal ends. The
 * picture must be restarted, and never see a format other than the one it was started with */
static void test_late_infoframe(void) {
    boot();
    put32(HDMI_PDEC_AVI_HB, 0x0D02u); put32(HDMI_PDEC_AVI_PB, 0x40000u);
    source(25318, 1920, 1080, 2200, 0); run(6);
    CHECK(told_locked && told_w == 1920 && told_cs == HDMI_CS_RGB);
    source(50637, 1920, 2160, 2200, 0); run(8);
    CHECK(told_locked && told_w == 1920);                          /* nothing better is known yet */
    put32(HDMI_PDEC_AVI_PB, 0x60u); run(1);
    CHECK(!told_locked && video_cs == HDMI_CS_RGB);
    run(4);
    CHECK(told_locked && told_w == 3840 && told_cs == HDMI_CS_YCBCR420);
    put32(HDMI_PDEC_AVI_PB, 0x40000u); run(1);
    CHECK(!told_locked && video_cs == HDMI_CS_YCBCR420);
    source(25318, 1920, 1080, 2200, 0); run(8);
    CHECK(told_locked && told_w == 1920 && told_cs == HDMI_CS_RGB); expect_size(1920, 1080);
    put32(HDMI_PDEC_AVI_PB, 0x40020u); run(1);                     /* RGB to 4:2:2 goes on without a stop */
    CHECK(told_locked && video_cs == HDMI_CS_YCBCR422);
}

/* A DVI source sends no InfoFrame, and the registers keep the last HDMI source's */
static void test_dvi_after_hdmi(void) {
    boot(); source(25318, 1920, 1080, 2200, 0);
    put32(HDMI_PDEC_AVI_HB, 0x0D02u); put32(HDMI_PDEC_AVI_PB, 0x40040u); run(6);
    CHECK(video_cs == HDMI_CS_YCBCR444 && !hdmirx_is_dvi());
    put32(HDMI_PDEC_STS, 0x10000000u); run(3);
    CHECK(video_cs == HDMI_CS_RGB && hdmi_dbg_avi_q == 0xFF && hdmirx_is_dvi());
    put32(HDMI_PDEC_STS, 0); run(1);
    CHECK(video_cs == HDMI_CS_YCBCR444 && !hdmirx_is_dvi());
}

/* Between two 10 Hz polls: black within a few passes, then a normal restart */
static void test_watch(void) {
    int i;
    boot();
    put32(HDMI_PDEC_AVI_HB, 0x0D02u); put32(HDMI_PDEC_AVI_PB, 0x60u);
    source(50637, 1920, 2160, 2200, 0); run(6);
    CHECK(told_locked && told_cs == HDMI_CS_YCBCR420);
    hdmi_dbg_watch_hits = 0; blanked = 0;
    for (i = 0; i < 200; i++) hdmirx_poll();
    CHECK(!hdmi_dbg_watch_hits && !blanked);                       /* nothing changed */
    source(50637, 1920, 1080, 2200, 0); settle();                  /* no USB time passes */
    for (i = 0; i < 40 && !blanked; i++) hdmirx_poll();
    CHECK(blanked && hdmi_dbg_watch_why == 2);
    for (i = 0; i < 8; i++) hdmirx_poll();
    CHECK(!told_locked);
    put32(HDMI_PDEC_AVI_PB, 0x40000u); run(6);
    CHECK(told_locked && told_w == 1920 && told_cs == HDMI_CS_RGB);
    blanked = 0;
    put32(HDMI_PDEC_AVI_PB, 0x40020u);                             /* RGB to 4:2:2: black, new format, on */
    for (i = 0; i < 40 && !blanked; i++) hdmirx_poll();
    CHECK(blanked && hdmi_dbg_watch_why == 3 && video_cs == HDMI_CS_RGB);
    for (i = 0; i < 8; i++) hdmirx_poll();
    CHECK(!blanked && told_locked && video_cs == HDMI_CS_YCBCR422);
}

/* AVMUTE: black at once, until the new signal is started or 0.6 s after the mute without one */
static void test_avmute(void) {
    int i;
    boot();
    put32(HDMI_PDEC_AVI_HB, 0x0D02u); put32(HDMI_PDEC_AVI_PB, 0x60u); put32(0xE380, 1);
    source(50637, 1920, 2160, 2200, 0); run(6);
    CHECK(told_locked); blanked = 0;
    put32(0xE380, 2);
    for (i = 0; i < 48 && !blanked; i++) hdmirx_poll();
    CHECK(blanked && hdmi_dbg_watch_why == 4 && told_locked);
    run(3); CHECK(blanked && told_locked);
    put32(0xE380, 1); run(3); CHECK(blanked && told_locked);       /* a gap before the new signal */
    source(25318, 1920, 1080, 2200, 0); put32(HDMI_PDEC_AVI_PB, 0x40000u); run(1);
    CHECK(blanked && !told_locked);
    blanked = 0; run(6); CHECK(told_locked && told_cs == HDMI_CS_RGB && !blanked);
    put32(0xE380, 2); run(2); CHECK(blanked);                      /* muted, but the signal stays */
    put32(0xE380, 1); run(4); CHECK(blanked); run(4); CHECK(!blanked && told_locked);
    put32(0xE380, 2); run(20); CHECK(blanked); run(20); CHECK(!blanked);   /* never ends */
    run(20); CHECK(!blanked && told_locked);
    put32(0xE380, 1); run(2); put32(0xE380, 2); run(2); CHECK(blanked);    /* the next one counts again */
}

static void test_deep_colour(void) {
    boot();
    source(37977, 2880, 1080, 3300, 6); /* 1080p60 12-bit, sizes in TMDS clocks */
    run(10);
    expect_size(1920, 1080);
    CHECK(hdmirx_get_bpc() == 12 && phy[3] == 0x140 && hdmirx_get_input_htot() == 2200);
    int n = hdmi_dbg_acquires; run(60); CHECK(hdmi_dbg_acquires == n && hdmirx_is_locked());   /* and stays */
    source(25318, 1920, 1080, 2200, 0); run(10);
    expect_size(1920, 1080);
    CHECK(hdmirx_get_bpc() == 8 && phy[3] == 0x100);
}

static void test_equalizer(void) {
    boot(); bad_eq_mask = 1;
    source(50636, 3840, 2160, 4400, 0); run(40);
    expect_size(3840, 2160);
    CHECK(hdmi_dbg_eq == 1 && phy[0x31] == 0x211F && hdmi_dbg_link_err[0] == 0);
    boot(); always_errors = 1;       /* a bad cable: give up searching, keep the picture */
    source(50636, 3840, 2160, 4400, 0); run(200);
    expect_size(3840, 2160);
    CHECK(hdmi_dbg_acquires == 4 && phy[0x31] == 0x111F && hdmi_dbg_link_err[0] == 0x123);
}

/* A steady clock without timing for a long time: keep trying, slowly, and get the picture */
static void test_no_timing(void) {
    unsigned n;
    boot(); no_timing = 1;
    source(37092, 1920, 2160, 2200, 0); run(40);
    CHECK(!hdmirx_is_locked() && hdmi_dbg_acquires == 4);
    run(300); n = hdmi_dbg_acquires;
    CHECK(!hdmirx_is_locked() && n >= 20 && n <= 26);   /* 4 in 5.5 s */
    no_timing = 0; run(6);
    expect_size(1920, 2160);
    n = hdmi_dbg_acquires; run(200);
    CHECK(hdmi_dbg_acquires == n);
    /* Lost again without a clock change, and the default setting is now bad */
    no_timing = 1; run(100); no_timing = 0; bad_eq_mask = 1; run(60);
    expect_size(1920, 2160);
    CHECK(hdmi_dbg_eq == 1 && hdmi_dbg_link_err[0] == 0);
    /* A bad cable that also drops out for a moment: no new search each time */
    boot(); always_errors = 1; run(1);
    source(50636, 3840, 2160, 4400, 0); run(60); n = hdmi_dbg_acquires;
    for (int i = 0; i < 20; i++) { no_timing = 1; run(3); no_timing = 0; run(10); }
    CHECK(hdmi_dbg_acquires == n);
    expect_size(3840, 2160);
}

static void test_dead_phy(void) {
    int ops;
    boot(); phy_dead = 1; usb_polls = 0;
    power_up();
    CHECK(hdmi_dbg_phy_err == 1 && (regs[0xF063] & 8) && usb_polls > 0);
    ops = phy_ops; source(11093, 1024, 768, 1344, 0); run(100);
    CHECK(!hdmirx_is_locked() && phy_ops - ops <= 9); /* one bounded wait per attempt */
    phy_dead = 0; src.clk = 0; run(4); src.clk = 11093; run(6);
    CHECK(hdmi_dbg_phy_err == 0);
    expect_size(1024, 768);
}

static void test_edid(void) {
    static uint8_t e[256];
    boot();
    source(11093, 1024, 768, 1344, 0); run(6);
    memcpy(e, "\0\377\377\377\377\377\377\0", 8); e[20] = 0x5A;
    hcount = 0; hdmirx_set_edid(e);
    CHECK(regs[0xF900 + 20] == 0x5A && !(regs[0xF063] & 8) && hdmirx_hpd_pending());
    run(12);
    CHECK(hcount >= 5 && (regs[0xF063] & 8) && !hdmirx_hpd_pending());
    expect_size(1024, 768);
}

static unsigned trial_calls;
uint8_t usb_hid_is_configured(void) { return 1; }
void usb_hid_retry_tick(void) {}
void restart_tick(void) { }
void restart_usb_tick(uint8_t configured) { CHECK(configured == 1); trial_calls++; }

int main(void) {
    test_init(); test_modes(); test_slow_loop(); test_loss(); test_first_range(); test_colour_after_loss(); test_late_infoframe(); test_dvi_after_hdmi(); test_watch(); test_avmute(); test_deep_colour(); test_equalizer(); test_no_timing(); test_dead_phy(); test_edid();
    CHECK(trial_calls > 20);               /* the header restore gets its 10 Hz tick */
    puts("MS2130S HDMI receiver tests passed");
    return 0;
}
