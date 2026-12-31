/* SPDX-License-Identifier: MIT */
/* Runs src/video_s.c against plain registers and checks the setup that worked live on the
 * test card (docs/MS2130S.md), the start order and the clock arithmetic. */
#define TEST_SFRS
#define nop pace++                  /* counts the delay loops */
#include "test_common.h"


static uint8_t regs[0x10000];
static uint8_t *simreg(unsigned addr);
#define XREG(addr) (*simreg(addr))
#define XREG16(addr) (*(uint16_t *)(void *)simreg(addr))
#define XREG32(addr) (*(uint32_t *)(void *)simreg(addr))
static unsigned pace;
#include "../src/hw.c"
#include "../src/video_common.c"
#include "../src/video_s.c"

__sbit EA = 1;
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
        CHECK(!(regs[0xF861] & 1) && !(regs[0xF86B] & 0x80));   /* the JPEG buffer waits for the SDRAM */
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
    CHECK(addr >= 0xD180 && addr < 0x10000 && (addr < 0xD240 || addr > 0xD25E || in_encoding == 3));          /* never the USB clock channel */
    CHECK(addr < 0xF120 || addr >= 0xF130); /* the MS2130's packetizer */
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

static uint16_t in_vtot = 806;
static uint8_t interlaced;
uint32_t dwc_hdmi_read32(uint16_t a) {
    if (a == 0xE194) return 36;             /* vertical back porch and sync */
    if (a == 0xE190) return 5uL << 16;
    CHECK(a == HDMI_MD_FRAME_TICKS);
    return ticks;
}
uint16_t hdmirx_get_input_vtot(void) { return in_vtot; }
uint8_t hdmirx_is_interlaced(void) { return interlaced; }
uint8_t hdmirx_is_locked(void) { return locked; }
uint8_t hdmirx_get_input_size(uint16_t *w, uint16_t *h) { *w = in_w; *h = in_h; return locked && in_w >= 320; }
uint16_t uvc_max_payload(void) { return ss ? 0x7400 : 0x3C00; }
void uvc_put_header(uint16_t a, uint8_t flags) { CHECK((a == DWC3_DMA_VID_BUF0 || a == DWC3_DMA_VID_BUF1) && flags == 0x8C); }
const uint8_t clocks_on_table[] = {        /* as in dwc3.c */
    REG_SET(0xF003, 0xFC), REG_SET(0xF004, 0x6F), REG_SET(0xF00B, 0xFC), REG_SET(0xF00C, 0x7B), REG_CLR(0xF050, 0x01), REG_END
};
void dwc3_ep_bulk_in_prepare_hw_ring(void) { CHECK(regs[0xF720] == 0x80 && flushed == 2 && !regs[0xF72A]); }
void dwc3_ep_bulk_in_kick_hw_ring(void) { kicked++; }
void dwc3_ep_bulk_in_stop(void) { CHECK(regs[0xF720] == 0x80); ended++; }

static uint8_t fmt = VID_FMT_YUY2;
static double pixclk(void) {
    return (regs[0xD1C8] + (regs[0xD1C9] | regs[0xD1CA] << 8 | regs[0xD1CB] << 16) / 1048576.0) * 24e6 / (2 << regs[0xD1C5]);
}
static void start(uint16_t w, uint16_t h, uint32_t ival) {
    kicked = output_seen = ran_before_output = flushed = 0;
    unsigned before = collects;
    CHECK(video_stream_start(w, h, ival, fmt));
    CHECK(kicked == 1 && ran_before_output && vid_dbg_latch != 0xFFFF);
    CHECK(collects - before >= 100);                        /* USB events are fetched while it waits */
    CHECK(vid_dbg_clk2 == 7 && vid_dbg_clk3 == 7);
    CHECK(!(regs[0xFCB9] & 1) && !(regs[0xFC80] & 1));       /* picture on, unsharpened */
}

void usb_hid_drain(void) { collects++; }
void usb_hid_drain_start_audio(void) { collects++; }

int main(void) {
    phase_mask = 0xFFF00FFFu; ticks = 400000;
    regs[0xF007] = 0x08;                                    /* as on the card, before and after every stream */
    video_init();
    CHECK(sdram_dbg_cal.win == 24 && sdram_dbg_cal.tap == 0);       /* 20..11, across 31 -> 0 */
    CHECK((regs[0xF5C1] & 31) == 0);
    /* 160 MHz for the receiver, with the bits that the stock firmware sets */
    static const uint8_t clk[] = { 0x10, 0x02, 0, 0x20, 0, 0x02, 0, 0x01, 0x35, 0x55, 0x55, 0x05, 0, 0, 0, 0, 1 };
    CHECK(!memcmp(&regs[0xD1C0], clk, sizeof(clk)) && video_receiver_clock() == 7 && !memcmp(&regs[0xD1C0], clk, sizeof(clk)));
    CHECK((regs[0xF005] & 0x20) && regs[0xF00E] == 0x3F);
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
    CHECK((regs[0xF604] & 0x3C) == 0x10 && (regs[0xF605] & 0xF0) == 0 && (regs[0xF581] & 0x21) == 0x21 && regs[0xF58B] == 0x80);

    /* blank and pattern: a blank before a pattern before the black of an input change; the live picture last */
#define SHOWS(code) ((regs[0xFCB9] & 1) && (regs[0xFCBA] & 0x1F) == (code))
#define LIVE() (!(regs[0xFCB9] & 1))
    regs[0xFCBA] |= 0xA0;                                   /* the other bits stay */
    video_blank(1); CHECK(SHOWS(0)); video_blank(0); CHECK(LIVE());
    video_set_pattern(9); CHECK(SHOWS(8) && video_get_pattern() == 9);
    video_set_blank(3); CHECK(SHOWS(3));                    /* red */
    video_blank(1); CHECK(SHOWS(3)); video_blank(0); CHECK(SHOWS(3));
    video_set_pattern(0); CHECK(SHOWS(3));
    video_set_blank(0); CHECK(LIVE());
    static const uint8_t colour[6] = { 0, 4, 3, 2, 1, 0 };  /* black, white, red, green, blue; unknown = black */
    for (uint8_t i = 0; i < 6; i++) { video_set_blank(i + 1); CHECK(SHOWS(colour[i])); }
    video_blank(1); video_set_blank(0); CHECK(SHOWS(0)); video_blank(0); CHECK(LIVE());
    video_set_pattern(18); CHECK(LIVE() && !video_get_pattern());
    CHECK((regs[0xFCBA] & 0xE0) == 0xA0);
    /* kept over a stop and a start, never live in between */
    video_set_blank(2); video_stream_stop(); CHECK(SHOWS(0));
    video_set_pattern(2); CHECK(SHOWS(0));
    CHECK(video_stream_start(640, 480, 166666, fmt) && SHOWS(4));
    video_set_blank(0); CHECK(SHOWS(1)); video_set_pattern(0); CHECK(LIVE());
    ended = 0;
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
    /* 4:3 in 16:9: bars left and right, and only the picture window moves */
    in_w = 1024; in_h = 768;
    start(1920, 1080, 166666);
    CHECK(r16(0xF614) == 1024 && r16(0xF624) == 1440 && r16(0xF628) == 1080 && r16(0xF640) == 336 && r16(0xF642) == 1776);
    CHECK(r16(0xF648) == 96 && r16(0xF64A) == 2016 && r16(0xF644) == 20 && r16(0xF646) == 1100 && !video_aspect_changed());
    video_set_pillarbox(0); CHECK(video_aspect_changed());
    video_stream_stop(); CHECK(!video_aspect_changed());
    start(1920, 1080, 166666);
    CHECK(r16(0xF624) == 1920 && r16(0xF640) == 96 && r16(0xF642) == 2016 && !video_aspect_changed());
    video_stream_stop(); video_set_pillarbox(1);
    in_w = 1600; in_h = 1200;                               /* shrunk: no extra columns next to a bar */
    start(1280, 720, 166666);
    CHECK(r16(0xF614) == 960 && r16(0xF624) == 960 && r16(0xF640) == 290 && r16(0xF642) == 1250);
    video_stream_stop();
    in_w = 1920; in_h = 1080;                               /* wider: one bar, below */
    start(1024, 768, 166666);
    CHECK(r16(0xF616) == 576 && r16(0xF626) == 576 && r16(0xF628) == 576 && r16(0xF644) == 18 && r16(0xF646) == 594);
    CHECK(r16(0xF64C) == 18 && r16(0xF64E) == 786 && r16(0xF65A) == 786 && r16(0xF624) == 1030);
    CHECK((regs[0xF633] & 2) && !(regs[0xF634] & 7) && !video_aspect_changed());
    video_set_pillarbox(0); CHECK(video_aspect_changed());
    video_stream_stop();
    start(1024, 768, 166666);
    CHECK(r16(0xF628) == 768 && r16(0xF646) == 786 && !video_aspect_changed());
    video_stream_stop(); video_set_pillarbox(1);
    static const struct { uint16_t w, h; uint8_t i; uint16_t ow, oh, dw, dh; } field[] = {   /* 1080i fills the frame, 480i is 3:2 */
        { 1920, 540, 1, 1920, 1080, 1920, 1080 }, { 1920, 540, 1, 640, 480, 640, 360 }, { 1920, 540, 0, 1920, 1080, 1920, 540 },
        { 1440, 240, 1, 1920, 1080, 1620, 1080 }, { 2880, 288, 1, 1920, 1080, 1348, 1080 } };
    for (unsigned i = 0; i < sizeof(field) / sizeof(field[0]); i++) {
        in_w = field[i].w; in_h = field[i].h; interlaced = field[i].i;
        start(field[i].ow, field[i].oh, 166666);
        CHECK(want_w == field[i].dw && want_h == field[i].dh && r16(0xF628) == field[i].dh && r16(0xF612) == in_h);
        video_stream_stop();
    }
    interlaced = 0;
    in_w = 1280; in_h = 720;                                /* enlarged */
    start(1600, 1200, 333333);
    CHECK(r16(0xF616) == 720 && r16(0xF628) == 900 && r16(0xF646) == 920 && (regs[0xF634] & 7) == 1);
    video_stream_stop();
    in_w = 4096; in_h = 2160; ticks = 800000;
    start(1920, 1080, 333333); CHECK(r16(0xF628) == 1012 && r16(0xF646) == 1032); video_stream_stop();
    ticks = 400000;
    in_full_w = 1024; in_full_h = 768; out_fmt = VID_FMT_NV12;        /* no bars: they made the frame too short */
    mode_load(0); aspect_size(); CHECK(want_w == 1920 && want_h == 1080);
    out_fmt = VID_FMT_YUY2; aspect_size(); CHECK(want_w == 1440 && want_h == 1080);
    in_w = 1366; in_h = 768;
    start(1920, 1080, 166666); CHECK(r16(0xF624) == 1920); video_stream_stop();
    in_w = 1280; in_h = 720; ticks = 200000;
    /* Every size and rate keeps the pixel clock in the generator's range */
    for (unsigned i = 0; i < VMODES; i++) for (int f = 5; f <= 60; f += 5) {
        start(vmodes[i].w, vmodes[i].h, 10000000u / f);
        if (vmodes[i].w == 3840 && f == 30) { video_stream_stop(); continue; }  /* runs at 25, below */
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
    video_stream_stop();

    /* The stock paths, with the values that worked live. Per case: input, output, then path, stored
     * size, output clock in MHz and the two half-width bits (0xF007 0x20 input, 0x40 output) */
    static const struct { uint16_t sw, sh, vt; unsigned hz; uint8_t f; uint16_t w, h; int fps, mode, mw, mh; double mhz; int half; } p[] = {
        {1920, 1080, 1125,  60, VID_FMT_NV12,  1920, 1080,  60, 0x10, 1920, 1080, 2200 * 1665 * 60e-6, 0},
        {1920, 1080, 1125,  60, VID_FMT_NV12,  2560, 1440,  60, 0x10, 1288, 1080, 3000 * 2220 * 60e-6, 0x40},
        {3840, 2160, 2250,  30, VID_FMT_NV12,  1920, 1080,  30, 0x10, 1928, 1080, 2200 * 1665 * 30e-6, 0},
        {1920, 1080, 1125, 120, VID_FMT_NV12,  1920, 1080, 120, 0x10,  960, 1080, 2200 * 1665 * 120e-6, 0x60},
        {1920, 1080, 1125,  60, VID_FMT_RGB24, 1920, 1080,  60, 0x20, 1920, 1080, 2200 * 1125 * 60e-6, 0},
        {1920, 1080, 1125,  60, VID_FMT_RGB24, 1280,  720,  60, 0x02, 1288,  720, 1650 *  750 * 60e-6, 0},
        {2560, 1440, 1481,  60, VID_FMT_RGB24, 1920, 1080,  60, 0x02, 1288,  720, 2200 * 1125 * 60e-6, 0},
        {1920, 1080, 1125,  60, VID_FMT_YUY2,  1280,  720, 120, 0x01, 1286,  720, 1650 *  750 * 120e-6, 0},
        {2560, 1440, 1481,  60, VID_FMT_YUY2,  2560, 1440,  30, 0x02, 2560, 1440, 3000 * 1500 * 30e-6, 0},
        {2560, 1440, 1481,  60, VID_FMT_YUY2,  2560, 1440,  50, 0x02, 1926, 1080, 3000 * 1500 * 50e-6, 0},
        {3840, 2160, 2250,  30, VID_FMT_YUY2,  3840, 2160,  30, 0x02, 1926, 1080, 4360 * 2250 * 25e-6, 0},
        {1920, 1080, 1125,  60, VID_FMT_MJPEG, 1280,  720, 240, 0x44, 1288,  720, 1650 *  750 * 60e-6, 0},
        {1920, 1080, 1125,  60, VID_FMT_MJPEG, 1920, 1080, 120, 0x24, 1920, 1080, 2200 * 1125 * 120e-6, 0},
        {1920, 1080, 1125, 120, VID_FMT_MJPEG, 1920, 1080, 120, 0x24, 1920, 1080, 2200 * 1125 * 120e-6, 0},
        {1920, 1080, 1125, 120, VID_FMT_MJPEG, 2560, 1440,  60, 0x02,  960, 1080, 3000 * 1500 * 60e-6, 0x60},
        {3840, 2160, 2250,  30, VID_FMT_RGB24, 1920, 1080,  60, 0x01, 1288,  720, 2200 * 1125 * 60e-6, 0},
        {3840, 2160, 2250,  30, VID_FMT_RGB24, 2560, 1440,  30, 0x02, 1928, 1080, 3000 * 1500 * 30e-6, 0},
        {2560, 1440, 1481,  30, VID_FMT_YUY2,  2560, 1440,  50, 0x01, 1926, 1080, 3000 * 1500 * 50e-6, 0},
        {1920, 1080, 1125,  60, VID_FMT_MJPEG, 2560, 1440,  60, 0x02, 1920, 1080, 3000 * 1500 * 60e-6, 0},
        {2560, 1440, 1481,  60, VID_FMT_MJPEG, 3840, 2160,  30, 0x48, 1928, 1440, 4360 * 2221 * 60e-6, 0x40},
        {1280,  720,  750, 120, VID_FMT_MJPEG, 1280,  720, 120, 0x20, 1280,  720, 1650 *  750 * 120e-6, 0},
        {2560, 1440, 1481,  60, VID_FMT_MJPEG, 2560, 1440,  60, 0x24, 2560, 1440, 3000 * 1500 * 60e-6, 0},
        {1920, 1080, 1125,  60, VID_FMT_MJPEG, 3840, 2160,  60, 0x44, 1920, 1080, 4360 * 2250 * 60e-6, 0x40},
        {3840, 2160, 2250,  30, VID_FMT_MJPEG, 3840, 2160,  30, 0x24, 3840, 2160, 4360 * 2250 * 30e-6, 0},
        {1920, 1080, 1125,  60, VID_FMT_MJPEG, 4096, 2160,  30, 0x02, 1920, 1080, 4360 * 2250 * 30e-6, 0x40},
        { 720,  576,  625,  50, VID_FMT_MJPEG, 3840, 2160,  30, 0x02,  720,  576, 4360 * 2250 * 30e-6, 0x40}};
    static const uint8_t bpp4[] = {4, 4, 2, 6};            /* bytes per 2 pixels in 0xF597 words */
    for (unsigned i = 0; i < sizeof(p) / sizeof(p[0]); i++) {
        in_w = p[i].sw; in_h = p[i].sh; in_vtot = p[i].vt; ticks = 24000000u / p[i].hz; fmt = p[i].f;
        jpeg_on = 0;
        start(p[i].w, p[i].h, (10000000u + p[i].fps / 2) / p[i].fps);
        int half = regs[0xF007] & 0x60;
        double mhz = pixclk() / 1e6;
        unsigned buf = (vid_dbg_mode & 0x0C) ? 0xF860 : 0xF580, W = p[i].w >> (half >> 6), lines = p[i].h;
        if (vid_dbg_mode != p[i].mode || r16(0xF614) != p[i].mw || r16(0xF616) != p[i].mh || half != p[i].half
            || mhz < p[i].mhz * 0.99 || mhz > p[i].mhz * 1.02) {
            printf("FAILED path %u: mode %02x, stored %ux%u, %.2f MHz, half %02x\n", i, vid_dbg_mode, r16(0xF614), r16(0xF616), mhz, half);
            return 1;
        }
        CHECK(!(regs[0xF06C] & 2) == !!(half & 0x20) && !(regs[0xF06C] & 4) == !!(half & 0x40));
        CHECK(r16(0xF610) == (half & 0x20 ? p[i].sw / 2 : p[i].sw));
        if (fmt == VID_FMT_NV12) lines += lines / 2 + 7;
        CHECK(r16(0xF648) + W == r16(0xF64A) && r16(0xF64C) + lines == r16(0xF64E) && r16(0xF64E) <= r16(0xF63A));
        CHECK(r16(0xF64A) < r16(0xF638));
        if (vid_dbg_mode != 0x20) CHECK((regs[buf + 1] & 1) && (regs[buf + 11] & 0x80) && r16(buf + 0x17) == (p[i].mw * bpp4[fmt] + 7) / 8);
        else CHECK(!(regs[0xF581] & 1) && !(regs[0xF861] & 1));
        CHECK(!(regs[0xFE81] & 1) == (fmt != VID_FMT_NV12));
        CHECK(!(regs[0xF581] & 1) == !!(vid_dbg_mode & 0x2C) && !(regs[0xF861] & 1) == !(vid_dbg_mode & 0x0C));
        CHECK(!(regs[0xF04C] & 4) == !(vid_dbg_mode & 0x0C) && !(regs[0xF04C] & 2) == (fmt != VID_FMT_MJPEG));
        CHECK((regs[0xF06D] & 0x20) == (fmt == VID_FMT_RGB24 ? 0 : 0x20) && (regs[0xF136] & 0xC) == (fmt != VID_FMT_RGB24 ? 0 : vid_dbg_mode == 0x20 ? 0xC : 8));
        CHECK(!(regs[0xF06C] & 1) == !(vid_dbg_mode & 0x20));
        CHECK(!(regs[0xF065] & 1) == !(vid_dbg_mode & 0x40) && jpeg_on == (fmt == VID_FMT_MJPEG));
        if (vid_dbg_mode & 0x0C) CHECK((r16(0xF141) | r16(0xF143) << 16) == 1000000 / p[i].fps * 150);
        if (fmt == VID_FMT_MJPEG) {
            unsigned sum = 0;
            for (unsigned g = 0; g < 8; g++) { const uint8_t *r = &regs[g ? 0xFE30 + (g - 1) * 8 : 0xFE04]; sum += (r[6] << 8 | r[7]) + 1; }
            CHECK(sum == p[i].w / 16 * (p[i].h / 8));
        }
        video_stream_stop();
        CHECK((regs[0xF06C] & 6) == 6 && !(regs[0xF007] & ~0x0C) && !(regs[0xF660] & 1));
    }
    /* An input total of 0 or too few lines (between two readings of the receiver): the mode's own total */
    static const uint16_t bad[] = {0, 1, 1080};
    for (unsigned i = 0; i < 3; i++) {
        in_w = 1920; in_h = 1080; in_vtot = bad[i]; ticks = 400000; fmt = VID_FMT_MJPEG;
        start(3840, 2160, 166666);
        CHECK((vid_dbg_mode & PIPE_FIT) && r16(0xF63A) == 2250 && r16(0xF664) < 2250 + 16);
        video_stream_stop();
    }
    in_vtot = 1125;
    /* 21:9 and 16:10: stored whole, one output pixel per input pixel */
    static const uint16_t wide[][2] = {{2560, 1080}, {1920, 1200}, {1280, 800}};
    fmt = VID_FMT_YUY2; ticks = 400000;
    for (unsigned i = 0; i < 3; i++) {
        unsigned w = in_w = wide[i][0], h = in_h = wide[i][1];
        start(w, h, 166666);
        CHECK(vid_dbg_mode == PIPE_TWO && r16(0xF614) == w && r16(0xF616) == h && r16(0xF624) == w && r16(0xF628) == h);
        CHECK(r16(0xF642) == r16(0xF640) + w && r16(0xF646) == r16(0xF644) + h && r16(0xF65C) > 5);
        video_stream_stop();
    }
    /* 720p at 144 fps: whole from 144 Hz, half width from 240 Hz. NV12 at most at twice the input's rate */
    in_w = 1280; in_h = 720; ticks = 24000000 / 144;
    start(1280, 720, 69444); CHECK(r16(0xF614) == 1280 && !(regs[0xF007] & 0x20)); video_stream_stop();
    ticks = 100000;
    start(1280, 720, 69444); CHECK(r16(0xF610) == 640 && (regs[0xF007] & 0x20)); video_stream_stop();
    start(1280, 720, 83333); CHECK(r16(0xF614) == 1280 && !(regs[0xF007] & 0x20)); video_stream_stop();
    fmt = VID_FMT_NV12;
    start(1280, 720, 41666); unsigned full = vid_dbg_clk3, m240 = regs[0xD1C8], d240 = regs[0xD1C5]; video_stream_stop();
    ticks = 200000; start(1280, 720, 41666); CHECK(full && regs[0xD1C8] == m240 && regs[0xD1C5] == d240); video_stream_stop();
    ticks = 400000; start(1280, 720, 41666); CHECK(regs[0xD1C8] != m240 || regs[0xD1C5] != d240); video_stream_stop();
    fmt = VID_FMT_YUY2;
    /* RGB24 full scale, together with the user's picture settings; back to normal for the others */
    fmt = VID_FMT_RGB24; ticks = 400000; in_w = 1920; in_h = 1080;
    video_set_input_colorspace(HDMI_CS_RGB, 0);
    start(1920, 1080, 166666);
    CHECK(regs[0xFC90] == (uint8_t)-18 && regs[0xFC91] == 149 && regs[0xFC92] == 151);
    /* bit for bit from full range, but not with a picture control, a pattern, a blank or a scaled picture */
#define EXACT(on) ((regs[0xF130] & 0x13) == ((on) ? 0x11 : 0) && (regs[0xF131] & 0x38) == ((on) ? 8 : 0x18) && (regs[0xF136] & 0xC) == ((on) ? 0xC : 8) \
                   && regs[0xFC8E] == ((on) ? 0x11 : 0) && regs[0xFC8F] == ((on) ? 0x11 : 0))
    CHECK((regs[0xF136] & 0xC) == 8 && !regs[0xFC8E]);
    video_set_input_colorspace(HDMI_CS_RGB, 1); CHECK(EXACT(1));
    video_set_bcsh(1, 128, 128, 0); CHECK(EXACT(0)); video_set_bcsh(0, 129, 128, 0); CHECK(EXACT(0));
    video_set_bcsh(0, 128, 127, 0); CHECK(EXACT(0)); video_set_bcsh(0, 128, 128, -1); CHECK(EXACT(0));
    video_set_bcsh(0, 128, 128, 0); CHECK(EXACT(1));
    video_set_pattern(2); CHECK(EXACT(0)); video_set_pattern(0); CHECK(EXACT(1));
    video_blank(1); CHECK(EXACT(0)); video_blank(0); CHECK(EXACT(1));
    video_stream_stop();
    start(1280, 720, 166666); CHECK(EXACT(0)); video_stream_stop();
    video_set_input_colorspace(HDMI_CS_RGB, 0);
    video_stream_stop();
    fmt = VID_FMT_YUY2;
    start(1920, 1080, 166666);
    CHECK(regs[0xFC90] == 0 && regs[0xFC91] == 128 && regs[0xFC92] == 128 && !(regs[0xF007] & 0x10));
    video_stream_stop();
    /* 4:2:0 input at 4K60: stored at half width, its chroma table loaded */
    video_set_input_colorspace(HDMI_CS_YCBCR420, 0);
    in_w = 3840; in_h = 2160;
    start(1920, 1080, 166666);
    CHECK((regs[0xF007] & 0x30) == 0x30 && (regs[0xF006] & 4) && regs[0xD241] == 0x56 && r16(0xF610) == 1920);
    CHECK((regs[0xF130] & 3) == 3 && (regs[0xF131] & 0x20) && r16(0xF614) == 1920);
    puts("MS2130S video tests passed");
    return 0;
}
