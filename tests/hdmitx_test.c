/* SPDX-License-Identifier: MIT */
/*
 * Runs src/hdmitx.c on the host against simulated MS2131 registers and a simulated monitor.
 *   make BOARD=ms2131 test
 *   build-ms2131/hdmitx_test monitor.edid [source.edid]   show what a real EDID turns into
 */
#include "test_common.h"

static uint8_t regs[0x10000];
static uint8_t *simreg(unsigned addr);
#define XREG(addr) (*simreg(addr)) /* lets the simulated hardware react before every access */
#include "../src/ms2130_regs.h"
#define REG_PLL_GATE XREG(0xF00E)
#define REG_PLL_PWR0 XREG(0xF026)
#define REG_PLL_PWR1 XREG(0xF027)
#define REG_PLL_RST  XREG(0xF028)
#include "../src/hw.c"

#ifdef BOARD_MS2131
/* P2.6: our latch and direction against what the board does with the pin */
uint8_t codec_dbg_present;
static int led_driven, led_board_high;      /* driven = low, the only way the code can drive it */
#define LED_LOW()     (led_driven = 1)
#define LED_RELEASE() (led_driven = 0)
#define LED_LINE()    (led_driven ? 0 : led_board_high)
#endif
#include "../src/hdmitx.c"

/* --- stand-ins for edid.c / settings.c --- */
static uint8_t applied[256], live_src;
static int applies;
void edid_apply_monitor(const uint8_t *src) { memcpy(applied, src, 256); applies++; live_src = EDID_SRC_MONITOR; }
void hdmirx_read_edid(uint8_t off, uint8_t *dst, uint8_t n) { memcpy(dst, applied + off, n); } /* the EDID RAM */
uint8_t edid_live_source(void) { return live_src; }
uint16_t settings_crc16(uint16_t crc, const uint8_t *p, uint8_t n) {
    while (n--) {
        crc ^= (uint16_t)(*p++ << 8);
        for (int i = 0; i < 8; i++) crc = (uint16_t)((crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1);
    }
    return crc;
}

/* --- stand-ins for hdmirx.c --- */
static uint8_t locked, cs_now, dvi_now, bpc_now = 8;
static uint16_t clk_now;
static void sim_write32(unsigned addr, uint32_t v);
void dwc_hdmi_write32(uint16_t addr, uint32_t v) { sim_write32(addr, v); }
uint8_t hdmirx_is_dvi(void) { return dvi_now || !regs[HDMI_PDEC_AVI_HB]; }
uint8_t hdmirx_is_locked(void) { return locked; }
uint8_t hdmirx_get_colorspace(void) { return cs_now; }
uint8_t hdmirx_get_bpc(void) { return bpc_now; }
uint16_t hdmirx_get_clk_raw(void) { return clk_now; }

/* --- the simulated monitor, PHY and packet memory --- */
static uint16_t phy[256];
static uint8_t packet[3][32], fifo[64];   /* AVI, audio, DRM */
static int fifo_n, phy_dead, phy_on_writes, drm_sends;
static unsigned last_addr;

static uint8_t monitor[256];
static int nack, dead, flip, bursts;   /* bursts left to fail with NACK / no answer / a wrong bit */

static void hardware(void) {
    if (last_addr == HDMI_PDEC_ICLR + 3)          /* write 1 to clear, the last byte writes the word */
        for (int k = 0; k < 4; k++) regs[HDMI_PDEC_ISTS + k] &= (uint8_t)~regs[HDMI_PDEC_ICLR + k];
    if (last_addr == TX_PACKET_DATA && fifo_n < 64) fifo[fifo_n++] = regs[TX_PACKET_DATA];
    if (last_addr == TX_PACKET) fifo_n = 0;
    if (last_addr == TX_PACKET_DATA && fifo_n == regs[TX_PACKET + 2] + 1) {
        uint8_t type = regs[TX_PACKET + 1], *p = packet[type == 0x84 ? 1 : type == 0x87 ? 2 : 0];
        drm_sends += type == 0x87;
        memcpy(p, &regs[TX_PACKET], 3); memcpy(p + 3, fifo, (size_t)fifo_n);
    }
    last_addr = 0;
    if (regs[TX_STAT_CLR] & 0x03) regs[TX_PHY_STAT] = 0;
    if (regs[TX_PHY_OP] == 0x10) {
        regs[TX_PHY_OP] = 0;
        if (!phy_dead) { phy[regs[TX_PHY_REG]] = (uint16_t)(regs[TX_PHY_DATA] << 8 | regs[TX_PHY_DATA + 1]); regs[TX_PHY_STAT] = 2; }
        if (regs[TX_PHY_CONF] & 2) phy_on_writes++; /* must only be written while it is off */
    }
    if (regs[TX_STAT_CLR] & 0x0C) regs[TX_DDC_STAT] = 0;
    regs[TX_STAT_CLR] = 0;
    if (regs[TX_DDC_OP] != 4) return;
    regs[TX_DDC_OP] = 0;
    bursts++;
    if (!(regs[TX_CLK_EN] & 0x40) || regs[TX_INT_EN] != 0x0F || regs[TX_DDC_SLAVE] != 0x50) return;
    if (dead) { dead--; return; }
    if (nack) { nack--; regs[TX_DDC_STAT] = 1; return; }
    for (int i = 0; i < 8; i++) regs[TX_DDC_BUF + i] = monitor[(regs[TX_DDC_OFFSET] + i) & 255];
    if (flip) { flip--; regs[TX_DDC_BUF + 3] ^= 0x10; }
    regs[TX_DDC_STAT] = 2;
}

/* Reading byte 0 of a receiver register latches the word, the other bytes come from the latch */
static uint8_t *simreg(unsigned addr) {
    static uint8_t latch[4];
    hardware();
    last_addr = addr;
    if (addr < HDMI_PDEC_AVI_HB || addr >= HDMI_PDEC_AVI_HB + 20) return &regs[addr];
    if (!(addr & 3)) memcpy(latch, &regs[addr], 4);
    return &latch[addr & 3];
}
static void sim_write32(unsigned addr, uint32_t v) { for (unsigned i = 0; i < 4; i++) XREG(addr + i) = (uint8_t)(v >> (8 * i)); }

static void run(int ticks) {
    while (ticks--) {
        hdmitx_tick();
        hardware();
        for (int i = 0; i < 25000 && tx_reading; i++) { hdmitx_poll(); hardware(); }
    }
}

static void plug(int on) { regs[TX_STAT] = on && (regs[TX_PHY_CONF] & 4) ? 0xC5 : 0xC4; }

static void reset(void) {
    memset(regs, 0, sizeof regs);
    regs[TX_DDC_DIV] = 0x0B;
    nack = dead = flip = bursts = applies = 0;
    live_src = EDID_SRC_BUILTIN;
    tx_crc = 0;
    locked = cs_now = 0; bpc_now = 8; clk_now = 0; phy_dead = phy_on_writes = fifo_n = drm_sends = 0; last_addr = 0;
    /* The start-up code clears the RAM */
    tx_monitor = tx_hpd_cnt = tx_reading = tx_tries = tx_clk_wait = 0; hdmitx_dbg_out = OUT_OFF;
    hdmitx_dbg_reads = hdmitx_dbg_errors = hdmitx_dbg_starts = hdmitx_dbg_resyncs = 0;
#ifdef BOARD_MS2131
    hdmitx_dbg_led_low = 0;
#endif
    tx_hdr = 0; tx_held = 0; rx_drm_left = 0; memset(tx_drm, 0, sizeof tx_drm);
    memset(phy, 0, sizeof phy); memset(packet, 0, sizeof packet);
    hdmitx_init();
    plug(0);
}


static void fix_sums(uint8_t *e) {
    for (int b = 0; b < 256; b += 128) {
        uint8_t s = 0;
        for (int i = 0; i < 127; i++) s = (uint8_t)(s + e[b + i]);
        e[b + 127] = (uint8_t)-s;
    }
}

static uint8_t *put(uint8_t *p, const char *hex) {
    unsigned v; int n;
    while (sscanf(hex, "%2x%n", &v, &n) == 1) { *p++ = (uint8_t)v; hex += n; while (*hex == ' ') hex++; }
    return p;
}

static void dtd(uint8_t *p, unsigned clk_10khz) {
    put(p, "00 00 00 a0 a0 a0 29 50 30 20 35 00 54 4f 21 00 00 1a");
    p[0] = (uint8_t)clk_10khz; p[1] = (uint8_t)(clk_10khz >> 8);
}

/* A made-up 1440p144 / 4K60 monitor with about everything in its extension block */
static void make_monitor(void) {
    uint8_t *p;
    memset(monitor, 0, sizeof monitor);
    put(monitor, "00 ff ff ff ff ff ff 00 4d d9 01 02 03 04 05 06 01 20 01 04");
    dtd(&monitor[54], 24150);
    dtd(&monitor[72], 59400);
    put(&monitor[90], "00 00 00 fc 00 54 45 53 54 0a 20 20 20 20 20 20 20 20");
    monitor[126] = 1;
    put(&monitor[128], "02 03 00 f1");
    p = put(&monitor[132], "49 90 04 1f 5d 61 66 5f 76 c1");       /* VIC 16 native, 4, 31, 93, 97, 102, 95, 118, 193 */
    p = put(p, "23 09 7f 07 83 01 00 00");                          /* 7.1 audio, speakers */
    p = put(p, "67 03 0c 00 10 00 b8 44");                          /* HDMI 1.4: deep colour, 340 MHz */
    p = put(p, "67 d8 5d c4 01 78 88 00");                          /* HDMI 2.0 */
    p = put(p, "e2 00 ea e3 05 c0 00 e6 06 05 01 63 63 39 e2 0f 03"); /* VCDB, colorimetry, HDR, 4:2:0 map */
    monitor[130] = (uint8_t)(p - &monitor[128]);
    dtd(p, 59130); dtd(p + 18, 17325);
    fix_sums(monitor);
}

static void test_forward(void) {
    uint8_t want[256] = {0}, *p;
    reset(); make_monitor();
    run(5);
    CHECK(!hdmitx_has_monitor() && bursts == 0);
    plug(1);
    run(2);
    CHECK(!hdmitx_has_monitor());
    run(4);
    CHECK(hdmitx_has_monitor() && applies == 1 && bursts == 32 && hdmitx_dbg_errors == 0);

    memcpy(want, monitor, 128);
    dtd(&want[72], 29700);
    put(&want[128], "02 03 00 f1");
    p = put(&want[132], "45 90 04 1f 5d 5f 23 09 07 01 67 03 0c 00 10 00 80 3c e2 00 ea e3 05 c0 00");
    want[130] = (uint8_t)(p - &want[128]);
    dtd(p, 29565); dtd(p + 18, 17325);
    want[127] = applied[127]; want[255] = applied[255]; /* hdmirx_set_edid() redoes the checksums */
    for (int i = 0; i < 256; i++) if (applied[i] != want[i]) { printf("byte %d: %02x, want %02x\n", i, applied[i], want[i]); CHECK(0); }
}

static void test_bad_links(void) {
    reset(); make_monitor(); plug(1); nack = 2; run(25);  CHECK(applies == 1 && hdmitx_dbg_errors == 2);
    reset(); make_monitor(); plug(1); dead = 2; run(25);  CHECK(applies == 1 && hdmitx_dbg_errors == 2);
    reset(); make_monitor(); plug(1); flip = 1; run(25);  CHECK(applies == 1 && hdmitx_dbg_errors == 1);
    reset(); make_monitor(); plug(1); nack = 999; run(80); CHECK(applies == 0 && hdmitx_dbg_errors == READ_TRIES); /* gives up */
    nack = 0; plug(0); run(5); plug(1); run(10); CHECK(applies == 1); /* until the next plug */
}

static void test_replug(void) {
    reset(); make_monitor(); plug(1); run(6); CHECK(applies == 1);
    plug(0); run(6); CHECK(!hdmitx_has_monitor() && applies == 1);  /* unplugged: EDID stays */
    plug(1); run(6); CHECK(applies == 1 && bursts == 64);           /* same monitor: no reconnect */
    for (int i = 0; i < 20; i++) { plug(i & 1); run(1); }           /* flapping */
    CHECK(applies == 1 && bursts == 64);
    plug(0); run(6); monitor[12] ^= 1; fix_sums(monitor); plug(1); run(6);
    CHECK(applies == 2);                                            /* another monitor */
}

/* A monitor with these CTA data blocks (hex) and n DTDs (clocks 7425, 7426...), filtered */
static void filter_cta(const char *blocks, int n) {
    uint8_t *p;
    reset(); make_monitor();
    memset(&monitor[128], 0, 128);
    put(&monitor[128], "02 03 00 f1");
    p = put(&monitor[132], blocks);
    monitor[130] = (uint8_t)(p - &monitor[128]);
    for (int i = 0; i < n; i++) dtd(p + 18 * i, 7425u + (unsigned)i);
    fix_sums(monitor);
    memcpy(hdmitx_edid, monitor, 256);
    CHECK(hdmitx_limit_edid());
}

/* Audio blocks in hdmitx_edid; checks the blocks end where the n DTDs (7425, 7426...) start */
static int audio_blocks(int n, const char *want_blocks) {
    uint8_t want[128];
    int count = 0, d = 128 + hdmitx_edid[130], r;
    for (r = 132; r < d; r += (hdmitx_edid[r] & 31) + 1) count += (hdmitx_edid[r] >> 5) == 1;
    CHECK(r == d && (hdmitx_edid[r] | hdmitx_edid[r + 1]) != 0);
    for (int i = 0; i < n; i++) CHECK((hdmitx_edid[d + 18 * i] | hdmitx_edid[d + 18 * i + 1] << 8) == 7425 + i);
    for (int i = d + 18 * n; i < 255; i++) CHECK(hdmitx_edid[i] == 0);
    CHECK(!memcmp(&hdmitx_edid[132], want, (size_t)(put(want, want_blocks) - want)));
    return count;
}

/* One 2-channel LPCM format, as the built-in EDID: Linux on Intel graphics sends no sound with
 * only the basic audio flag. Replaced in place, added when there was none, unless it can't fit. */
static void test_audio_block(void) {
    filter_cta("43 10 04 1f 23 09 7f 07 23 11 07 07 67 03 0c 00 10 00 80 3c", 2);   /* LPCM 8 ch + AC-3 */
    CHECK(audio_blocks(2, "43 10 04 1f 23 09 07 01 67 03 0c 00 10 00 80 3c") == 1);
    filter_cta("43 10 04 1f 67 03 0c 00 10 00 80 3c", 2);                           /* no speakers */
    CHECK(audio_blocks(2, "43 10 04 1f 67 03 0c 00 10 00 80 3c 23 09 07 01") == 1);
    filter_cta("42 10 04 67 03 0c 00 10 00 80 3c", 6);                              /* just fits: 255 */
    CHECK(audio_blocks(6, "42 10 04 67 03 0c 00 10 00 80 3c 23 09 07 01") == 1 && hdmitx_edid[130] == 19);
    filter_cta("43 10 04 1f 67 03 0c 00 10 00 80 3c", 6);                           /* one byte short */
    CHECK(audio_blocks(6, "43 10 04 1f 67 03 0c 00 10 00 80 3c") == 0 && hdmitx_edid[130] == 16);
    CHECK(hdmitx_edid[131] & 0x40);                                                 /* basic audio */
    /* only modes over 300 MHz: no empty block stays behind */
    filter_cta("42 75 76 67 03 0c 00 10 00 80 3c", 2);
    CHECK(audio_blocks(2, "67 03 0c 00 10 00 80 3c 23 09 07 01") == 1);
}

static void source(uint16_t clk, const char *hb, const char *pb) {
    memset(&regs[HDMI_PDEC_AVI_HB], 0, 20);
    put(&regs[HDMI_PDEC_AVI_HB], hb); put(&regs[HDMI_PDEC_AVI_PB], pb);
    clk_now = clk; locked = clk != 0;
}
#define AVI_1440P60 "02 0d cd", "12 08 88 00 00 00 00 00 00 00 00 00 00" /* as sent by a laptop */
#define RAW(khz) ((uint16_t)((khz) * 64L / 375))

static int plain_cta_with_audio(uint8_t max_tmds) {
    const uint8_t want[] = { 2, 3, 19, 0xC0, 0x67, 3, 0x0C, 0, 0x10, 0, 0, max_tmds, 0xE2, 0, 0x4A, 0x23, 9, 7, 1, 0, 0 };
    return applied[126] == 1 && !memcmp(&applied[128], want, sizeof want);
}

/* 4K60 as 4:2:0 fits into 300 MHz: offered if the monitor takes it, and passed on. MS2131S only */
static void test_420(void) {
#ifdef BOARD_MS2130S
    static const struct { const char *blocks, *want; int dtds; } m[] = {
        { "45 90 61 60 66 04 e2 0f 06", "42 90 04 23 09 07 01 e3 0e 61 60", 2 },             /* map: 97 and 96, not 102 */
        { "43 90 61 04 e1 0f", "42 90 04 23 09 07 01 e2 0e 61", 1 },                         /* map without bits: all */
        { "49 90 04 1f 13 05 14 02 03 61 e3 0f 00 01", "48 90 04 1f 13 05 14 02 03 23 09 07 01 e2 0e 61", 1 }, /* bit 8 */
        { "41 90 42 04 65 e2 0f 04", "41 90 41 04 23 09 07 01 e2 0e 65", 1 },                /* two video blocks */
        { "42 90 04 e4 0e 60 5f 66", "42 90 04 23 09 07 01 e3 0e 60 66", 1 },                /* only as 4:2:0 */
        { "43 90 61 04", "42 90 04 23 09 07 01", 1 },                                        /* not at all */
        { "42 90 61 e1 0f 67 03 0c 00 10 00 80 3c", "41 90 67 03 0c 00 10 00 80 3c 23 09 07 01", 6 } }; /* no room */
    for (unsigned i = 0; i < sizeof m / sizeof *m; i++) {
        filter_cta(m[i].blocks, m[i].dtds);
        CHECK(audio_blocks(m[i].dtds, m[i].want) == 1 && hdmitx_edid[130] == 4 + (strlen(m[i].want) + 1) / 3);
        uint8_t once[256]; memcpy(once, hdmitx_edid, 256);                /* again, as "hdr off" does */
        CHECK(hdmitx_limit_edid() && !memcmp(once, hdmitx_edid, 256));
    }
    reset(); make_monitor(); plug(1); run(6); cs_now = HDMI_CS_YCBCR420; source(RAW(297000), AVI_1440P60); run(4);
    CHECK(hdmitx_dbg_out == OUT_ON && regs[0xF03C] == 0 && (regs[0xFB08] & 0xC7) == 0xC0);
    hdmitx_set_blank(1, 0); CHECK(regs[0xFB10] == 0x10 && regs[0xFB11] == 0x10 && regs[0xFB12] == 0x80);   /* Y, Y, C */
    hdmitx_set_blank(2, 0); CHECK(regs[0xFB10] == 0xEB && regs[0xFB11] == 0xEB && regs[0xFB12] == 0x80); hdmitx_set_blank(0, 0);
    cs_now = HDMI_CS_RGB; run(4); CHECK(hdmitx_dbg_out == OUT_ON && !(regs[0xFB08] & 0xC0));
#endif
}

static void test_simple_monitors(void) {
    reset(); make_monitor(); monitor[126] = 0; memset(&monitor[128], 0xFF, 128); fix_sums(monitor); monitor[255] = 0; plug(1); run(6);
    CHECK(applies == 1 && plain_cta_with_audio(33));                  /* DVI: the source sends sound, the monitor gets DVI */
    source(RAW(148500), AVI_1440P60); run(3);
    CHECK(hdmitx_dbg_out == OUT_ON && (regs[0xFB03] & 1) && !(regs[0xFB0E] & 0x60));
    plug(0); run(5); make_monitor(); plug(1); run(8);               /* then an HDMI one */
    CHECK(applies == 2 && hdmitx_dbg_out == OUT_ON && !(regs[0xFB03] & 1) && (regs[0xFB0E] & 0x60) == 0x60);
    reset(); make_monitor(); monitor[126] = 3; put(&monitor[128], "f0 02 02 02"); fix_sums(monitor); plug(1); run(6);
    CHECK(applies == 1 && plain_cta_with_audio(60));                  /* block map: the CTA block is out of reach */
    source(RAW(148500), AVI_1440P60); run(3); CHECK(hdmitx_dbg_out == OUT_ON && !(regs[0xFB03] & 1));
    reset(); make_monitor(); monitor[126] = 3; fix_sums(monitor); plug(1); run(6);
    CHECK(applies == 1 && applied[126] == 1);
    reset(); make_monitor(); monitor[1] = 0; fix_sums(monitor); plug(1); run(6);
    CHECK(applies == 0);                                            /* not an EDID */
}

/* Whatever a monitor sends, the result has to be a well-formed EDID within the limits */
static void test_random(void) {
    srand(1);
    for (int n = 0; n < 300000; n++) {
        make_monitor();
        for (int i = rand() % 40; i >= 0; i--) monitor[8 + rand() % 247] = (uint8_t)rand();
        if (n & 1) for (int i = 128; i < 255; i++) monitor[i] = (uint8_t)rand();
        if (n & 1) monitor[128] = 2;
        memcpy(hdmitx_edid, monitor, 256);
        CHECK(hdmitx_limit_edid());
        for (int i = 54; i < 126; i += 18) CHECK((hdmitx_edid[i] | hdmitx_edid[i + 1] << 8) <= 30000);
        if (!hdmitx_edid[126]) continue;
        int end = 128 + hdmitx_edid[130], r = 132, audio = 0;
        CHECK(hdmitx_edid[126] == 1 && end >= 132 && end <= 255);
        while (r < end) {
            int tag = hdmitx_edid[r] >> 5, len = hdmitx_edid[r] & 31;
            CHECK(len || tag != 2);
            if (tag == 1) CHECK(len == 3 && !memcmp(&hdmitx_edid[r + 1], "\x09\x07\x01", 3) && !audio++);
            else CHECK(tag == 2 || tag == 3 || tag == 7);
            if (tag == 2) for (int i = 1; i <= len; i++) CHECK(!vic_too_fast(hdmitx_edid[r + i]));
            r += len + 1;
        }
        CHECK(r == end);
        for (r = end; r <= 237 && (hdmitx_edid[r] | hdmitx_edid[r + 1]); r += 18) CHECK((hdmitx_edid[r] | hdmitx_edid[r + 1] << 8) <= 30000);
        CHECK(audio || r + 4 > 255);                                  /* missing only if it can't fit */
    }
}

/* Register values read from an MS2131 with stock firmware and a picture on HDMI OUT */
static void check_running(const char *name, uint16_t p06, uint16_t p10, uint16_t p15) {
    static const struct { uint16_t reg; uint8_t mask, val; } on[] = {
        { 0xF005, 0x24, 0x24 }, { 0xF00D, 0x20, 0x20 }, { 0xF016, 0x40, 0x40 }, { 0xF03D, 0xFF, 0x08 },
        { 0xFB03, 0xFF, 0x00 }, { 0xFB05, 0xFF, 0x01 }, { 0xFB0E, 0xFF, 0x60 }, { 0xFB30, 0x01, 0x00 },
        { 0xFB31, 0xFF, 0x84 }, { 0xFB32, 0x0F, 0x01 }, { 0xFB35, 0x30, 0x00 }, { 0xFB70, 0x01, 0x01 },
        { 0xFD00, 0xFF, 0x05 }, { 0xFD01, 0xFF, 0x03 }, { 0xFD02, 0xFF, 0x10 }, { 0xFD04, 0xFF, 0x06 },
        { 0xFD05, 0x0F, 0x0F }, { 0xFD06, 0xFF, 0x55 }, { 0xFD1F, 0xFF, 0x0F },
    };
    for (unsigned i = 0; i < sizeof on / sizeof *on; i++)
        if ((regs[on[i].reg] & on[i].mask) != on[i].val) { printf("%s: %04x = %02x, want %02x\n", name, on[i].reg, regs[on[i].reg], on[i].val); CHECK(0); }
    CHECK(hdmitx_dbg_out == OUT_ON && phy_on_writes == 0);
    CHECK(phy[0x17] == 0x0006 && phy[0x0E] == 0x018C && phy[0x09] == 0x8039 && phy[0x19] == 0x0003);
    if (phy[0x06] != p06 || phy[0x10] != p10 || phy[0x15] != p15) { printf("%s: PHY %04x %04x %04x\n", name, phy[0x06], phy[0x10], phy[0x15]); CHECK(0); }
}

/* blank on HDMI OUT: fill colour + enable + picture mute together; kept across a restart; off = picture back */
static void test_blank(void) {
    reset(); make_monitor(); plug(1); locked = 1; source(RAW(148500), AVI_1440P60); run(4);
    CHECK(hdmitx_dbg_out == OUT_ON && !(regs[0xFB07] & 0x06) && !(regs[0xFB13] & 0x01) && tx_blank == 0);
    hdmitx_set_blank(3, 0);                                                  /* red, audio stays */
    CHECK(regs[0xFB10] == 0xFF && regs[0xFB11] == 0x00 && regs[0xFB12] == 0x00 && (regs[0xFB13] & 0x01) && (regs[0xFB07] & 0x06) == 0x02);
    uint8_t starts = hdmitx_dbg_starts;
    source(RAW(241500), AVI_1440P60); run(4);                                /* new mode: the output restarts */
    CHECK(hdmitx_dbg_out == OUT_ON && hdmitx_dbg_starts == starts + 1 && (regs[0xFB13] & 0x01) && (regs[0xFB07] & 0x06) == 0x02);
    hdmitx_set_blank(3, 1); CHECK((regs[0xFB07] & 0x06) == 0x06);            /* and no audio */
    source(RAW(148500), AVI_1440P60); run(4);
    CHECK(hdmitx_dbg_out == OUT_ON && hdmitx_dbg_starts == starts + 2 && (regs[0xFB13] & 0x01) && (regs[0xFB07] & 0x06) == 0x06);
    hdmitx_set_blank(5, 0); CHECK((regs[0xFB07] & 0x06) == 0x02 && regs[0xFB10] == 0x00 && regs[0xFB12] == 0xFF); /* audio back, blue */
    hdmitx_set_blank(0, 1);                                                  /* off: the mute flag means nothing */
    CHECK(!(regs[0xFB13] & 0x01) && !(regs[0xFB07] & 0x06) && tx_blank == 0);
    locked = 0; run(3); CHECK(hdmitx_dbg_out == OUT_OFF);
    uint8_t muted = regs[0xFB07];
    hdmitx_set_blank(1, 1); CHECK(regs[0xFB07] == muted && (regs[0xFB13] & 0x01));        /* off output: mutes left alone */
    hdmitx_set_blank(0, 0); CHECK(regs[0xFB07] == muted && !(regs[0xFB13] & 0x01));
    hdmitx_set_blank(2, 0); locked = 1; source(RAW(148500), AVI_1440P60); run(1);         /* set while off... */
    CHECK(hdmitx_dbg_out != OUT_ON); hdmitx_set_blank(2, 1); CHECK(regs[0xFB07] == muted); /* ...or powering up: not yet */
    run(3);                                                                               /* there from the first frame */
    CHECK(hdmitx_dbg_out == OUT_ON && (regs[0xFB13] & 0x01) && (regs[0xFB07] & 0x06) == 0x06 && regs[0xFB10] == 0xFF && regs[0xFB12] == 0xFF);
    hdmitx_set_blank(9, 0); CHECK(tx_blank == 1); hdmitx_set_blank(0, 0);
    CHECK(!(regs[0xFB07] & 0x06));
    /* YCbCr source: Cr, Y, Cb. The blank stays when the source changes its format */
    hdmitx_set_blank(1, 0); cs_now = HDMI_CS_YCBCR444; run(4);
    CHECK(hdmitx_dbg_out == OUT_ON && regs[0xFB10] == 0x80 && regs[0xFB11] == 0x10 && regs[0xFB12] == 0x80);
    hdmitx_set_blank(3, 0); CHECK(regs[0xFB10] == 0xF0 && regs[0xFB11] == 0x3F && regs[0xFB12] == 0x66);
    cs_now = HDMI_CS_YCBCR422; run(4);                                       /* no red there */
    CHECK(hdmitx_dbg_out == OUT_ON && regs[0xFB10] == 0x80 && regs[0xFB11] == 0x10);
    hdmitx_set_blank(2, 0); CHECK(regs[0xFB10] == 0x80 && regs[0xFB11] == 0xEB);
    cs_now = HDMI_CS_RGB; run(4); CHECK(regs[0xFB10] == 0xFF && regs[0xFB12] == 0xFF); hdmitx_set_blank(0, 0);
    CHECK(!(regs[0xFB07] & 0x06));
}

static int is_off(void) { return hdmitx_dbg_out == OUT_OFF && !(regs[0xFD00] & 5) && !(regs[0xFD01] & 3) && (regs[0xFD04] & 7) == 5 && !(regs[0xFB0E] & 0x60); }

static void test_output(void) {
    static const struct { const char *name; long khz; uint8_t bpc, fb08; uint16_t p06, p10, p15; } m[] = { /* link rates */
        { "480p60 10-bit", 33750, 10, 5, 0x01E0, 0x0210, 0x0000 }, { "600p60 10-bit", 50000, 10, 5, 0x0140, 0x0410, 0x0005 },
        { "768p60 10-bit", 81250, 10, 5, 0x0140, 0x0410, 0x0005 }, { "720p60 10-bit", 92813, 10, 5, 0x00A0, 0x0410, 0x000A },
        { "1024p60 10-bit", 135000, 10, 5, 0x00A0, 0x0410, 0x000A }, { "1080p60 10-bit", 185625, 10, 5, 0x0000, 0x0210, 0x000F },
        { "1440p60", 248875, 8, 0, 0x0000, 0x0210, 0x000F }, { "1080p120", 297000, 8, 0, 0x0000, 0x0210, 0x000F },
    };
    for (unsigned i = 0; i < sizeof m / sizeof *m; i++) {
        reset(); make_monitor();
        regs[0xFB32] = 0x8F; regs[0xFB35] = 0x72; regs[0xFB08] = 7; regs[0xFB30] = 0x31;
        source(RAW(m[i].khz), AVI_1440P60); bpc_now = m[i].bpc;
        run(3); CHECK(is_off());                 /* no monitor */
        plug(1); run(6); check_running(m[i].name, m[i].p06, m[i].p10, m[i].p15);
        CHECK(hdmitx_dbg_starts == 1 && (regs[0xFB08] & 7) == m[i].fb08);
    }
}

static void test_output_changes(void) {
    static const uint8_t avi[] = { 2, 0x82, 13, 0xCD, 0x12, 0x08, 0x88 }, aud[] = { 1, 0x84, 10, 0x70, 1, 0 };
    int starts;
    reset(); make_monitor(); plug(1); run(6); CHECK(is_off());              /* no input */
    source(RAW(248875), AVI_1440P60); run(3); check_running("start", 0, 0x0210, 0x000F);
    CHECK(!memcmp(packet[0], avi, sizeof avi) && !memcmp(packet[1], aud, sizeof aud));
    for (int k = 0; k < 2; k++) { uint8_t s = (uint8_t)(k ? 0x84 + 1 + 10 : 0x82 + 2 + 13); for (int i = 0; i <= (k ? 10 : 13); i++) s = (uint8_t)(s + packet[k][3 + i]); CHECK(s == 0); }
    starts = hdmitx_dbg_starts;
    for (int i = 0; i < 50; i++) { clk_now = (uint16_t)(RAW(248875) + (i % 5) * 60 - 120); run(1); CHECK(hdmitx_dbg_out == OUT_ON); }
    CHECK(hdmitx_dbg_starts == starts);                                     /* jitter: no restart */
    source(RAW(248875), "02 0d cb", "12 08 88 02"); run(1);
    CHECK(hdmitx_dbg_starts == starts && packet[0][3] == 0xCB && packet[0][7] == 2 && (regs[0xFB0E] & 0x60) == 0x60); /* new AVI only */
    source(RAW(148500), AVI_1440P60); run(1); CHECK(is_off()); run(2); check_running("1080p60", 0x00A0, 0x0410, 0x000A);
    CHECK(hdmitx_dbg_starts == starts + 1);
    cs_now = HDMI_CS_YCBCR444; run(3); check_running("444", 0x00A0, 0x0410, 0x000A); CHECK(regs[0xF03C] == 5);
    cs_now = HDMI_CS_YCBCR422; run(3); CHECK(regs[0xF03C] == 0x0A); cs_now = HDMI_CS_YCBCR420; run(3);
#ifdef BOARD_MS2130S
    CHECK(hdmitx_dbg_out == OUT_ON && regs[0xF03C] == 0 && (regs[0xFB08] & 0xC0) == 0xC0);
#else
    CHECK(is_off());
#endif
    cs_now = 0; run(3); CHECK(hdmitx_dbg_out == OUT_ON);
    source(RAW(340000), AVI_1440P60); run(3); CHECK(is_off());              /* too fast for the link */
    source(RAW(148500), "00", "00"); run(3);                                /* DVI source */
    CHECK(hdmitx_dbg_out == OUT_ON && (regs[0xFB03] & 1) && !(regs[0xFB0E] & 0x60));
    source(RAW(148500), "02 0d 00", "12 08 88 00"); run(1);                 /* AVI after the start, checksum 0 */
    CHECK(!(regs[0xFB03] & 1) && (regs[0xFB0E] & 0x60) == 0x60);
    dvi_now = 1; run(1); CHECK((regs[0xFB03] & 1) && !(regs[0xFB0E] & 0x60));      /* DVI, the old AVI still in the registers */
    dvi_now = 0; run(1); CHECK(!(regs[0xFB03] & 1) && (regs[0xFB0E] & 0x60) == 0x60);
    locked = 0; run(1); CHECK(is_off()); locked = 1; run(3); CHECK(hdmitx_dbg_out == OUT_ON);
    plug(0); run(5); CHECK(is_off());
    memset(phy, 0, sizeof phy);
    phy_dead = 1; plug(1); run(8);                                          /* PHY never answers: no hang ... */
    CHECK(!phy[0x06] && hdmitx_has_monitor());                              /* ... and nothing got into it */
}

/* 1 = the CTA data blocks of e contain the bytes b */
static int has_block(const uint8_t *e, const uint8_t *b, size_t n) {
    for (int r = 132, end = 128 + e[130]; r + (int)n <= end; r++) if (!memcmp(&e[r], b, n)) return 1;
    return 0;
}

/* Byte off of the HDMI 1.4 VSDB in an EDID (6 = deep colour flags, 7 = max TMDS in 5 MHz), or -1 */
static int vsdb_byte(const uint8_t *e, int off) {
    for (int r = 132; r < 128 + e[130]; r += (e[r] & 0x1F) + 1)
        if ((e[r] >> 5) == 3 && e[r + 1] == 0x03 && e[r + 2] == 0x0C && e[r + 3] == 0x00) return e[r + off];
    return -1;
}

/* HDR on: the monitor's HDR static metadata block and 10-bit deep colour go to the source too. A
 * switch re-reads the EDID and passes it on although the monitor is the same; without a monitor it
 * waits for one. */
static void test_hdr_edid(void) {
    static const uint8_t blk[] = { 0xe6, 0x06, 0x05, 0x01, 0x63, 0x63, 0x39 };
    reset(); make_monitor(); plug(1); run(6);
    CHECK(applies == 1 && !has_block(applied, blk, sizeof blk) && !hdmitx_get_hdr());
    CHECK(vsdb_byte(applied, 6) == 0x80 && vsdb_byte(applied, 7) == 60);  /* no deep colour, 300 MHz */
    hdmitx_set_hdr(1); run(3);
    CHECK(applies == 2 && has_block(applied, blk, sizeof blk) && hdmitx_get_hdr());
    CHECK(vsdb_byte(applied, 6) == 0x98 && vsdb_byte(applied, 7) == 60);  /* 10-bit (and 4:4:4), no 12-bit */
    hdmitx_set_hdr(5); run(3); CHECK(applies == 2);                        /* still on: nothing to do */
    hdmitx_set_hdr(0); run(3); CHECK(applies == 3 && !has_block(applied, blk, sizeof blk) && vsdb_byte(applied, 6) == 0x80);
    CHECK(bursts == 64);                                                   /* off needs no read */
    plug(0); run(5); hdmitx_set_hdr(1); run(3); CHECK(applies == 3 && bursts == 64);
    plug(1); run(6); CHECK(applies == 4 && has_block(applied, blk, sizeof blk));
    memcpy(hdmitx_edid, monitor, 256); CHECK(hdmitx_limit_edid() && has_block(hdmitx_edid, blk, sizeof blk));
}

static int same_but_sums(const uint8_t *a, const uint8_t *b) { return !memcmp(a, b, 127) && !memcmp(a + 128, b + 128, 127); }

/* hdr off must reach the source whatever the monitor does: the setting saying off while the EDID
 * still offers HDR would switch a console to HDR against the user's choice. */
static void test_hdr_off_sticks(void) {
    static const uint8_t blk[] = { 0xe6, 0x06, 0x05, 0x01, 0x63, 0x63, 0x39 };
    uint8_t off[256];
    int n;
    reset(); make_monitor(); plug(1); run(6);
    memcpy(off, applied, 256);                                             /* what a source gets with hdr off */
    hdmitx_set_hdr(1); run(3); CHECK(has_block(applied, blk, sizeof blk));
    /* the monitor is unplugged, then hdr off: taken out of the EDID kept from it, with no monitor to read */
    plug(0); run(5); n = bursts;
    hdmitx_set_hdr(0); run(3);
    CHECK(!hdmitx_get_hdr() && !has_block(applied, blk, sizeof blk) && vsdb_byte(applied, 6) == 0x80 && bursts == n);
    CHECK(!memcmp(applied, off, 256));                                     /* the same as a fresh read gives */
    n = applies; plug(1); run(6); CHECK(applies == n);                     /* same monitor back: nothing new */
    /* the same after the monitor woke up in between (a read that changed nothing) */
    hdmitx_set_hdr(1); run(3); plug(0); run(5); plug(1); run(6); plug(0); run(5);
    CHECK(has_block(applied, blk, sizeof blk));
    hdmitx_set_hdr(0); run(3); CHECK(!memcmp(applied, off, 256));
    /* hdr off while the monitor doesn't answer: the failed reads overwrote the copy, so it is
     * taken out of the EDID the source has */
    plug(1); run(6); hdmitx_set_hdr(1); run(3); CHECK(has_block(applied, blk, sizeof blk));
    plug(0); run(5); plug(1); dead = 1000; run(40);                        /* back, but its DDC is dead */
    CHECK(has_block(applied, blk, sizeof blk) && hdmitx_dbg_errors);
    hdmitx_set_hdr(0); run(1);
    CHECK(!hdmitx_get_hdr() && !has_block(applied, blk, sizeof blk) && same_but_sums(applied, off));
    n = applies; dead = 0; plug(0); run(5); plug(1); run(6); CHECK(applies == n);   /* it answers again: nothing new */
    /* the same with the monitor gone again after the failed reads */
    hdmitx_set_hdr(1); run(3); CHECK(has_block(applied, blk, sizeof blk));
    plug(0); run(5); plug(1); dead = 1000; run(40); plug(0); run(5); dead = 0;
    hdmitx_set_hdr(0); run(3);
    CHECK(!has_block(applied, blk, sizeof blk) && vsdb_byte(applied, 6) == 0x80 && same_but_sums(applied, off));
    plug(1); run(6);
    /* and hdr off sent while a read is failing */
    hdmitx_set_hdr(1); run(3); CHECK(has_block(applied, blk, sizeof blk));
    /* run() only returns between reads, so make one hang: the flag is set by hand, and with the
     * DDC dead the read then times out in the next run() */
    plug(0); run(5); plug(1); dead = 1000; run(4);
    tx_reading = 1; hdmitx_set_hdr(0); CHECK(has_block(applied, blk, sizeof blk));
    run(40); CHECK(!has_block(applied, blk, sizeof blk) && same_but_sums(applied, off));
    dead = 0; plug(0); run(5); plug(1); run(6);
    /* and hdr on with no monitor waits for one, then stays put */
    plug(0); run(5); hdmitx_set_hdr(1); run(3); CHECK(!has_block(applied, blk, sizeof blk));
    plug(1); run(6); CHECK(has_block(applied, blk, sizeof blk));
    n = applies; hdmitx_set_hdr(1); run(3); CHECK(applies == n);
}

/* PB1.. (hex) of a DRM InfoFrame from the source, with version, length and checksum, "received" set */
static void drm_source(const char *pb) {
    uint8_t b[27] = {0}, s = 0x87 + 1 + 26;
    put(b + 1, pb);
    for (int i = 1; i < 27; i++) s = (uint8_t)(s + b[i]);
    b[0] = (uint8_t)-s;
    regs[RX_DRM_HB] = 1; regs[RX_DRM_HB + 1] = 26;
    memcpy(&regs[RX_DRM_PB], b, 27);
    regs[HDMI_PDEC_ISTS + 3] |= 0x40;
}
/* PQ, BT.2020 primaries, D65, 1000 / 0.005 nits, MaxCLL 1000, MaxFALL 400 */
#define DRM_PQ "02 00 c2 33 c4 86 4c 1d b8 0b d0 84 80 3e 13 3d 42 40 e8 03 32 00 e8 03 90 01"

static void run_hdr(int ticks) { while (ticks--) { regs[HDMI_PDEC_ISTS + 3] |= 0x40; run(1); } } /* the source keeps sending */
static int drm_out(void) { return (regs[0xFB0E] & 0x04) != 0; }
static int drm_is_rx(void) { return packet[2][0] == 1 && packet[2][1] == 0x87 && packet[2][2] == 26 && !memcmp(&packet[2][3], &regs[RX_DRM_PB], 27); }

/* The source's DRM InfoFrame goes out while it keeps coming, and stops when it stops */
static void test_drm(void) {
    int sends;
    reset(); make_monitor(); plug(1); source(RAW(248875), AVI_1440P60); run(8);
    CHECK(hdmitx_dbg_out == OUT_ON && !drm_out() && drm_sends == 0);      /* SDR source */
    drm_source(DRM_PQ); run(1);
    CHECK(drm_out() && drm_is_rx() && drm_sends == 1 && (regs[0xFB0E] & 0x60) == 0x60);
    CHECK(!(regs[HDMI_PDEC_ISTS + 3] & 0x40));                                 /* "received" cleared */
    for (int i = 0; i < 20; i++) { regs[HDMI_PDEC_ISTS + 3] |= 0x40; run(1); CHECK(drm_out()); }
    CHECK(drm_sends == 1);                                                 /* the same one: sent once */
    regs[RX_DRM_PB + 5] ^= 0x10; regs[HDMI_PDEC_ISTS + 3] |= 0x40; run(1);     /* bad checksum: keep the last */
    CHECK(drm_out() && drm_sends == 1 && packet[2][3 + 5] != regs[RX_DRM_PB + 5]);
    drm_source("03 00"); run(1); CHECK(drm_out() && drm_is_rx() && drm_sends == 2); /* HLG */
    run(5); CHECK(drm_out());                                              /* the source stopped... */
    run(1); CHECK(!drm_out());                                             /* ...~0.6 s later it's off */
    run(10); CHECK(!drm_out() && drm_sends == 2);                          /* the stale copy stays unsent */
    drm_source(DRM_PQ); run(1); CHECK(drm_out() && drm_sends == 3);
    regs[RX_DRM_HB + 1] = 13; regs[HDMI_PDEC_ISTS + 3] |= 0x40; run(1);        /* wrong length: keep the last */
    CHECK(drm_out() && drm_sends == 3);
    source(RAW(148500), "00", "00"); run(1); drm_source(DRM_PQ); run(3);   /* DVI output: no InfoFrames */
    CHECK(hdmitx_dbg_out == OUT_ON && (regs[0xFB03] & 1) && !drm_out());
    source(RAW(248875), AVI_1440P60); run(1); drm_source(DRM_PQ); run_hdr(3);
    CHECK(hdmitx_dbg_out == OUT_ON && drm_out() && drm_sends == 4);
    sends = hdmitx_dbg_starts;
    drm_source(DRM_PQ); locked = 0; run(1); CHECK(is_off() && !drm_out());  /* input lost */
    drm_source(DRM_PQ); locked = 1; run_hdr(3);                            /* back: sent again */
    CHECK(hdmitx_dbg_starts == sends + 1 && drm_out() && drm_is_rx() && drm_sends == 5);
    drm_source(DRM_PQ); plug(0); run(5); CHECK(is_off() && !drm_out());    /* monitor gone */
}

/* A source that goes from HDR to SDR while it changes the mode: the output starts again within the
 * 0.6 s the last DRM InfoFrame would still count, and the receiver still holds that one. It must
 * not go out again. */
static void test_drm_mode_change(void) {
    int sends;
    reset(); make_monitor(); plug(1); source(RAW(248875), AVI_1440P60); run(8);
    drm_source(DRM_PQ); run_hdr(3); CHECK(hdmitx_dbg_out == OUT_ON && drm_out() && drm_sends == 1);
    sends = hdmitx_dbg_starts;
    regs[HDMI_PDEC_ISTS + 3] |= 0x40;                                          /* its last one, then 1080p60 in SDR */
    source(RAW(148500), "02 0d 10", "12 08 88 00 10 00 00 00 00 00 00 00 00");
    for (int i = 0; i < 12; i++) { run(1); CHECK(!drm_out() && drm_sends == 1); }
    CHECK(hdmitx_dbg_out == OUT_ON && hdmitx_dbg_starts == sends + 1 && !(regs[HDMI_PDEC_ISTS + 3] & 0x40));
    run_hdr(1); CHECK(drm_out() && drm_sends == 2);                        /* HDR again: sent at once */
    /* the same when only the input drops out for a moment */
    regs[HDMI_PDEC_ISTS + 3] |= 0x40; locked = 0; run(1); locked = 1;
    for (int i = 0; i < 12; i++) { run(1); CHECK(!drm_out() && drm_sends == 2); }
}

static void show(const char *name, const uint8_t *e) {
    printf("%s: CTA flags %02x\n  DTDs (10 kHz):", name, e[131]);
    for (int i = 54; i < 126; i += 18) if (e[i] | e[i + 1]) printf(" %d", e[i] | e[i + 1] << 8);
    for (int i = 128 + e[130]; i <= 237 && (e[i] | e[i + 1]); i += 18) printf(" %d", e[i] | e[i + 1] << 8);
    for (int r = 132, end = 128 + e[130]; r < end; r += (e[r] & 31) + 1) {
        printf("\n  block %d:", e[r] >> 5);
        for (int i = 1; i <= (e[r] & 31); i++) printf(" %02x", e[r + i]);
    }
    printf("\n");
}

#ifdef BOARD_MS2131
static void led_polls(int n) { while (n--) hdmitx_led_poll(); }
#endif
static void test_led(void) {
#ifdef BOARD_MS2131
    tx_monitor = 0; led_board_high = 1; led_polls(1000); CHECK(!led_driven);        /* an LED: dark, lit, dark */
    tx_monitor = 1; led_polls(1000); CHECK(led_driven);
    tx_monitor = 0; led_polls(1); CHECK(!led_driven);
    led_board_high = 0; led_polls(100); led_board_high = 1; led_polls(1);           /* slow to rise after it was lit */
    tx_monitor = 1; led_polls(1); CHECK(led_driven);
    tx_monitor = 0; led_board_high = 0; led_polls(300);                             /* plug detection, no plug */
    tx_monitor = 1; led_polls(1000); CHECK(!led_driven);
    led_board_high = 1; tx_monitor = 0; led_polls(1000); tx_monitor = 1; led_polls(1); CHECK(!led_driven);  /* a plug goes in */
    tx_monitor = 0; hdmitx_dbg_led_low = 0; codec_dbg_present = 1; led_board_high = 0; led_polls(1000);  /* codec: always the LED */
    tx_monitor = 1; led_polls(1); CHECK(led_driven); codec_dbg_present = 0;
#endif
}

int main(int argc, char **argv) {
    if (argc > 1) {
        for (int a = 1; a < argc && a < 3; a++) {
            uint8_t e[256];
            FILE *f = fopen(argv[a], "rb");
            if (!f || fread(e, 1, 256, f) != 256) { printf("%s: need 256 bytes\n", argv[a]); return 1; }
            fclose(f);
            show(argv[a], e);
            if (a == 1) { memcpy(hdmitx_edid, e, 256); if (!hdmitx_limit_edid()) return 1; show("-> for the source", hdmitx_edid); }
        }
        return 0;
    }
    test_forward(); test_bad_links(); test_replug(); test_simple_monitors(); test_420(); test_audio_block(); test_random(); test_output(); test_led();
    test_output_changes(); test_blank();
    test_hdr_edid(); test_hdr_off_sticks(); test_drm(); test_drm_mode_change();
    printf("hdmitx: all tests passed\n");
    return 0;
}
