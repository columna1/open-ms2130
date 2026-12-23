/* SPDX-License-Identifier: MIT */
/* Runs src/video_s.c against plain registers and checks the setup that worked live on the
 * test card (docs/MS2130S.md), the start order and the clock arithmetic. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { printf("FAILED %s:%d: %s\n", __func__, __LINE__, #c); exit(1); } } while (0)

static uint8_t regs[0x10000];
static uint8_t *simreg(unsigned addr);
#define XREG(addr) (*simreg(addr))
#define __sfr extern unsigned char
#define __sbit extern unsigned char
#define __at(x)
#define __asm
#define __endasm
#define nop pace++                  /* counts the delay loops */
static unsigned pace;
#include "../src/video_s.c"

unsigned char EA = 1;
static uint8_t qt[128];
static unsigned qn, jpeg_on;
static unsigned collects;
static unsigned last_addr;
static uint32_t phase_mask, ticks;
static int flushed;                 /* 1 = held in reset while running, 2 = released */
static int ss = 1, locked = 1, kicked, ended, ran_before_output, output_seen;
static uint16_t in_w = 1024, in_h = 768;

static void hardware(void) {
    if (last_addr == 0xF5C0) {
        /* no phase passes without the pixel clock */
        if (!(phase_mask >> (regs[0xF5C1] & 31) & 1) || regs[0xD1D6] != 7) regs[0xF5C0] &= 0xFE;
    }
    if (last_addr == 0xF04C && (regs[0xF04C] & 1) && !output_seen) {
        output_seen = 1;
        ran_before_output = regs[0xF720] == 0x89 && kicked && (regs[0xF00B] & 0xFC) == 0xFC && !(regs[0xF050] & 1);
    }
    if (last_addr == 0xF72A) flushed = (regs[0xF72A] == 0x80 && regs[0xF720] == 0x89) ? 1 : flushed ? 2 : 0;
    if (last_addr == 0xFE27) { CHECK(qn < 128); qt[qn++] = regs[0xFE27]; }
    if (last_addr == 0xFE26) qn = regs[0xFE26];
    if (last_addr == 0xFE03 && regs[0xFE03] == 1) {
        jpeg_on++;                                /* before any video, out of reset */
        CHECK(regs[0xFE20] == 1 && !(regs[0xF007] & 0x80) && !(regs[0xF04C] & 1) && !(regs[0xF050] & 1));
    }
    /* each clock channel locks once enabled and applied */
    for (int ch = 2; ch < 4; ch++) {
        unsigned b = 0xD100 + ch * 64;
        regs[b + 22] = (regs[b + 16] == 1 && (regs[b + 1] & 2) && !(regs[b] & 7) && (regs[0xF00E] >> ch & 1)) ? 7 : 0;
    }
    last_addr = 0;
}
static uint8_t *simreg(unsigned addr) {
    CHECK(addr >= 0xD180 && addr < 0x10000);          /* never the USB clock channel */
    CHECK(addr < 0xF120 || addr >= 0xF130 || addr == 0xF11B); /* the MS2130's packetizer */
    hardware();
    if (addr == 0xF620 && (regs[0xF04C] | regs[0xF007])) regs[0xF620] &= 0xFE;
    if (addr >= 0xFE00 && addr < 0xFE70) {            /* the encoder loses writes that come too fast */
        CHECK(pace >= 40);
        pace = 0;
    }
    last_addr = addr;
    return &regs[addr];
}
static uint16_t r16(unsigned a) { hardware(); return regs[a] | regs[a + 1] << 8; }

uint32_t dwc_hdmi_read32(uint16_t a) { CHECK(a == HDMI_MD_FRAME_TICKS); return ticks; }
uint8_t hdmirx_is_locked(void) { return locked; }
uint8_t hdmirx_get_input_size(uint16_t *w, uint16_t *h) { *w = in_w; *h = in_h; return locked && in_w >= 320; }
uint8_t usb_hid_is_superspeed(void) { return ss; }
void dwc3_mem_write32(uint16_t a, uint32_t v) { CHECK(a < 0xE800); (void)v; }
void dwc3_ep_bulk_in_prepare_hw_ring(void) { CHECK(regs[0xF720] == 0x80 && flushed == 2 && !regs[0xF72A]); }
void dwc3_ep_bulk_in_kick_hw_ring(uint8_t trb) { CHECK(trb == 0); kicked++; }
void dwc3_ep_bulk_in_stop(void) { CHECK(regs[0xF720] == 0x80); ended++; }

static void start(uint16_t w, uint16_t h, uint32_t ival) {
    kicked = output_seen = ran_before_output = flushed = 0;
    unsigned before = collects;
    CHECK(video_stream_start(w, h, ival, 0));
    CHECK(kicked == 1 && ran_before_output && vid_dbg_latch != 0xFFFF);
    CHECK(collects - before >= 100);                        /* USB events are fetched while it waits */
    CHECK(vid_dbg_clk2 == 7 && vid_dbg_clk3 == 7);
    CHECK(!(regs[0xFCB9] & 1) && !(regs[0xFC80] & 1));       /* picture on, unsharpened */
}

void usb_hid_drain(void) { collects++; }

int main(void) {
    phase_mask = 0xFFF00FFFu; ticks = 400000;
    video_init();
    CHECK(sdram_dbg_win == 24 && sdram_dbg_tap == 0);       /* 20..11, across 31 -> 0 */
    CHECK((regs[0xF5C1] & 31) == 0);
    CHECK(regs[0xD188] == 66 && regs[0xD189] == 0xAA && regs[0xD18A] == 0xAA && regs[0xD18B] == 0xA);

    /* 1024x768p60 -> 640x480p60, as programmed live */
    start(640, 480, 166666);
    CHECK(vid_dbg_mode == 2);
    CHECK(regs[0xD1C5] == 5 && regs[0xD1C8] == 68 && regs[0xD1C9] == 0xBB && regs[0xD1CA] == 2 && regs[0xD1CB] == 4);
    static const uint16_t v[][2] = {
        {0xF610, 1024}, {0xF612, 768}, {0xF614, 646}, {0xF616, 480}, {0xF11C, 646}, {0xF622, 646}, {0xF624, 646},
        {0xF626, 480}, {0xF628, 480}, {0xF638, 800}, {0xF63A, 525}, {0xF63C, 96}, {0xF63E, 2}, {0xF640, 60},
        {0xF642, 706}, {0xF644, 20}, {0xF646, 500}, {0xF648, 64}, {0xF64A, 704}, {0xF64C, 20}, {0xF64E, 500},
        {0xF65A, 500}, {0xF65C, 25}, {0xF597, 323}, {0xF599, 323}, {0xF584, 0x5D9F}, {0xF724, 0xE800},
        {0xF726, 0x7400}, {0xF728, 0xF830}, {0xF70C, 0xFA00}};
    for (unsigned i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        if (r16(v[i][0]) != v[i][1]) { printf("FAILED %04X = %u, not %u\n", v[i][0], r16(v[i][0]), v[i][1]); return 1; }
    }
    CHECK(regs[0xF586] == 2 && regs[0xF5BE] == 41 && regs[0xF5A4] == 0x12);
    CHECK((regs[0xF632] & 0x82) == 0x82 && (regs[0xF633] & 0x82) == 0x82);
    CHECK(!(regs[0xF607] & 3) && !(regs[0xF634] & 7) && !(regs[0xF635] & 7) && video_get_mem_w() == 640);
    CHECK((regs[0xF604] & 0x3C) == 8 && (regs[0xF605] & 0xF0) == 0 && (regs[0xF581] & 0x21) == 0x21 && regs[0xF58B] == 0x80);
    video_stream_stop();
    CHECK((regs[0xF130] & 0x13) == 0 && (regs[0xF131] & 0x18) == 0x18);
    CHECK(regs[0xFC91] == 0x81);                             /* full range: one step of contrast */
    video_set_input_colorspace(HDMI_CS_RGB, 0);
    CHECK(regs[0xFC91] == 0x80);
    CHECK((regs[0xF130] & 0x13) == 0 && (regs[0xF131] & 0x18) == 0x08);
    video_set_input_colorspace(HDMI_CS_YCBCR422, 1);
    CHECK((regs[0xF130] & 0x13) == 2 && (regs[0xF131] & 0x18) == 0x08);
    video_set_input_colorspace(HDMI_CS_RGB, 1);
    CHECK((regs[0xFCB9] & 1) && ended == 1 && regs[0xF720] == 0x80 && !(regs[0xF04C] & 7) && (regs[0xF050] & 1) && !video_is_live());
    video_stream_stop();                                    /* a second stop leaves the hardware alone */

    /* Upscaling a slower input, High-Speed payloads */
    ss = 0; in_w = 1280; in_h = 720; ticks = 800000;
    start(1920, 1080, 166666);
    CHECK(vid_dbg_mode == 1 && vid_dbg_src_rate == 3000 && r16(0xF614) == 1280 && r16(0xF624) == 1920);
    CHECK((regs[0xF607] & 3) == 3 && (regs[0xF634] & 7) == 1 && (regs[0xF635] & 7) == 1 && r16(0xF640) == 96);
    CHECK(!(regs[0xF632] & 2) && (regs[0xF581] & 8) && !(regs[0xF58E] & 0x22));
    CHECK(r16(0xF724) == 0x7800 && r16(0xF726) == 0x3C00);
    video_stream_stop();
    /* 120 Hz input is stored at half width */
    ss = 1; in_w = 1280; in_h = 720; ticks = 200000;
    start(1280, 720, 166666);
    CHECK(r16(0xF610) == 640 && (regs[0xF007] & 0x20) && !(regs[0xF06C] & 2) && r16(0xF624) == 1280);
    video_stream_stop();
    /* 1:1 stays exact, and a width too close to the output's has no room for the extra columns */
    ticks = 400000; in_w = 1920; in_h = 1080;
    start(1920, 1080, 166666);
    CHECK(r16(0xF614) == 1920 && (regs[0xF607] & 3) == 3 && !(regs[0xF634] & 7) && !(regs[0xF635] & 7));
    CHECK((regs[0xF632] & 2) && (regs[0xF633] & 2) && r16(0xF640) == 96 && r16(0xF642) == 2016);
    video_stream_stop();
    in_w = 1364; in_h = 768;
    start(1360, 768, 166666);
    CHECK(r16(0xF614) == 1360 && (regs[0xF607] & 3) == 2 && r16(0xF640) == 184);
    video_stream_stop();
    in_w = 1280; in_h = 720; ticks = 200000;
    /* Every size and rate keeps the pixel clock in the generator's range */
    for (unsigned i = 0; i < VMODES; i++) for (int f = 5; f <= 60; f += 5) {
        start(vmodes[i].w, vmodes[i].h, 10000000u / f);
        double vco = (regs[0xD1C8] + (regs[0xD1C9] | regs[0xD1CA] << 8 | regs[0xD1CB] << 16) / 1048576.0) * 24;
        double want = vmodes[i].ht * (double)vmodes[i].vt * f, got = vco * 1e6 / (2 << regs[0xD1C5]);
        CHECK(got / want < 1.0011 && got / want > 1.0002);
        video_stream_stop();
    }
    /* 1.6 % fast only where the output can follow the input */
    static const struct { uint32_t ticks; int fps, follow; } m[] = {
        {400000, 60, 1}, {400400, 60, 1}, {397900, 60, 1}, {400000, 50, 0}, {400000, 30, 0},
        {480000, 50, 1}, {480000, 60, 0}, {800000, 30, 1}, {800000, 60, 0}, {200000, 60, 0}, {320000, 60, 0}};
    for (unsigned i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
        ticks = m[i].ticks;
        start(1280, 960, 10000000u / m[i].fps);
        double got = (regs[0xD1C8] + (regs[0xD1C9] | regs[0xD1CA] << 8 | regs[0xD1CB] << 16) / 1048576.0) * 24e6 / (2 << regs[0xD1C5]);
        got /= 1712.0 * 994 * m[i].fps;
        CHECK(m[i].follow ? got > 1.015 && got < 1.017 : got > 1.0002 && got < 1.0011);
        video_stream_stop();
    }
    in_w = 200;
    CHECK(video_check_input(640, 480, 166666, 0) == VID_IN_OOR_SIZE);
    locked = 0;
    CHECK(video_check_input(640, 480, 166666, 0) == VID_IN_NO_SIGNAL);

    /* MJPEG: the register values that gave correct pictures on the card */
    locked = 1; ss = 1; ticks = 400000; in_w = 1024; in_h = 768;
    static const uint16_t js[][4] = {{640, 480, 299, 299}, {1360, 768, 1055, 959}, {1920, 1080, 2024, 2024}, {720, 576, 431, 359}};
    for (unsigned i = 0; i < 4; i++) {
        unsigned w = js[i][0], h = js[i][1], rem = w / 16 % 8, sum = 0;
        jpeg_on = 0;
        kicked = output_seen = ran_before_output = flushed = 0;
        video_stream_start(w, h, 166666, 1);
        CHECK(jpeg_on == 1 && EA == 1 && (regs[0xF04C] & 3) == 3 && ran_before_output);
        for (unsigned g = 0; g < 8; g++) {
            const uint8_t *r = &regs[g ? 0xFE30 + (g - 1) * 8 : 0xFE04];
            unsigned n = r[6] << 8 | r[7];
            CHECK((unsigned)(r[0] << 8 | r[1]) == h && r[2] == 1 && r[3] == 0xE6 && !r[4] && !r[5]);
            CHECK(n == (g < rem ? js[i][2] : js[i][3]));
            sum += n + 1;
        }
        CHECK(sum == w / 16 * (h / 8));
        CHECK((unsigned)(regs[0xFE0C] << 8 | regs[0xFE0D]) == w && r16(0xFE21) == w && r16(0xFE23) == h);
        CHECK(!memcmp(&regs[0xFE0E], "\0\0\0\0\x21\x10\0\0\x11\x07\0\0\x11\x07\0\0\0\1", 18));
        CHECK(qn == 128 && qt[0] == 8 && qt[63] == 0x32 && qt[64] == 9 && qt[127] == 0x32);
        video_stream_stop();
        CHECK(regs[0xFE20] == 2 && regs[0xFE03] == 0 && !(regs[0xF04C] & 2));
    }
    video_stream_start(640, 480, 166666, 0);
    CHECK(!(regs[0xF04C] & 2) && regs[0xFE03] == 0);
    puts("MS2130S video tests passed");
    return 0;
}
