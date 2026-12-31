/* SPDX-License-Identifier: MIT */
/* Host test for the probe / commit handling in src/uvc.c: which mode a stream starts with, and what the host reads back.
   Built with packed structs, as SDCC lays them out */
#include "test_common.h"


#define XREG(a) (*(uint8_t *)&(uint8_t){ 0 })
#include "../src/uvc.h"
#include "../src/video.h"
#include "../src/dwc3.h"
#include "../src/hdmirx.h"
#include "../src/nosig.h"
#include "../src/audio.h"
#include "../src/settings.h"
#include "../src/usb_hid.h"

/* --- stand-ins: a locked input, and the last mode a live stream was started with --- */
static uint8_t superspeed = 1;
static struct { int starts; uint16_t w, h; uint32_t ival; uint8_t mjpeg; } live;
#ifdef BOARD_MS2130S
uint32_t dwc3_reg_read(uint16_t a) { (void)a; return 0; }
uint8_t video_aspect_changed(void) { return 0; }
#else
void video_pkt_flush_end(void) {}
uint8_t big_60_off;
uint32_t video_header_clock(uint16_t w, uint32_t ival, uint8_t mjpeg) { return mjpeg ? 125333333u : w * 100000u + ival; }
#endif

static uint32_t hdr;                        /* first word of the first payload buffer */
static struct { int n; uint16_t at, len; uint32_t hdr; } sent;
uint32_t dwc3_mem_read32(uint16_t a) { return a == DWC3_DMA_VID_BUF0 ? hdr : 0u; }
void dwc3_mem_write32(uint16_t a, uint32_t v) { if (a == DWC3_DMA_VID_BUF0) hdr = v; }
void dwc3_ep_bulk_in_start(uint16_t at, uint16_t len) { sent.n++; sent.at = at; sent.len = len; sent.hdr = hdr; }
static uint8_t ending;
void video_stream_stop(void) { hdr &= ~0x0100u; }     /* the flush sets the frame ID to 0 */

uint8_t usb_hid_is_superspeed(void) { return superspeed; }
uint32_t u32_abs_diff(uint32_t a, uint32_t b) { return (a >= b) ? a - b : b - a; }
uint8_t video_stream_start(uint16_t w, uint16_t h, uint32_t ival, uint8_t mjpeg) {
    live.starts++; live.w = w; live.h = h; live.ival = ival; live.mjpeg = mjpeg;
    return 1;
}
uint8_t video_check_input(uint16_t w, uint16_t h, uint32_t i, uint8_t m) { (void)w; (void)h; (void)i; (void)m; return VID_IN_LIVE; }
uint8_t video_is_live(void) { return 1; }
static uint8_t video_layout = 0xEE;
void video_set_pillarbox(uint8_t v) { video_layout = v; }
void video_set_bcsh(int8_t b, uint8_t c, uint8_t s, int8_t h) { (void)b; (void)c; (void)s; (void)h; }
uint8_t hdmirx_is_locked(void) { return 1; }
void nosig_init(void) {}
void nosig_invalidate_sram(void) {}
void nosig_set_message(uint8_t m) { (void)m; }
uint8_t nosig_get_message(void) { return 0; }
uint8_t nosig_shown_message(void) { return 0; }
void nosig_request_hdmi_handover(void) {}
uint8_t nosig_is_active(void) { return 0; }
uint8_t nosig_on_xfer_complete(void) { return 0; }
void nosig_stream_start(uint16_t w, uint16_t h, uint8_t m, uint32_t i) { (void)w; (void)h; (void)m; (void)i; }
void nosig_stream_stop(void) {}
void audio_stream_stop(void) {}
uint8_t dwc3_ep_bulk_in_is_ending(void) { return ending; }
void dwc3_ep_bulk_in_on_xfer_complete(void) {}
uint8_t settings_get(uint8_t f) { (void)f; return 0xFF; }
void ep0_put(uint8_t v) { (void)v; }
void ep0_put16(uint16_t v) { (void)v; }
void ep0_put32(uint32_t v) { (void)v; }
void ep0_put_bytes(const uint8_t *p, uint8_t n) { (void)p; (void)n; }

#include "../src/hw.h"
#if CPU_X > 1u
uint8_t cpu_clock_fast(void) { return 0; }
void audio_cpu_clock_changed(void) {}
#endif
#include "../src/uvc.c"
/* frame intervals (100 ns units) and sizes (YUY2) */
#define UVC_IVAL_120FPS       83333uL
#define UVC_IVAL_60FPS        166666uL
#define UVC_IVAL_30FPS        333333uL
#define UVC_FRAME_1080P_SIZE  4147200uL
#define UVC_FRAME_720P_SIZE   1843200uL

enum { YUY2 = 1, MJPEG = 2, F1080 = 1, F720 = 6 };
enum { PROBE, COMMIT };

static void set_cur(int what, uint8_t fmt, uint8_t frame, uint32_t ival) {
    memset(uvc_ctrl_buf, 0, UVC_PROBE_LEN);
    uvc_ctrl_buf[0] = 1; uvc_ctrl_buf[2] = fmt; uvc_ctrl_buf[3] = frame;
    LE32(uvc_ctrl_buf + 4) = ival;
    uvc_apply_probe(what == COMMIT);
}
static int reads(int what, uint8_t req, uint8_t fmt, uint8_t frame, uint32_t ival, uint32_t size) {
    const uint8_t *b = uvc_ctrl_buf;
    uvc_fill_probe(req, what == COMMIT);
    return b[0] == 1 && b[2] == fmt && b[3] == frame && LE32(b + 4) == ival && LE32(b + 18) == size;
}
static int streams(uint16_t w, uint16_t h, uint32_t ival, uint8_t mjpeg) {
    return live.w == w && live.h == h && live.ival == ival && live.mjpeg == mjpeg;
}

static void test_probe_after_commit(void) {
    uvc_init();
    set_cur(PROBE, YUY2, F1080, UVC_IVAL_60FPS);
    set_cur(COMMIT, YUY2, F1080, UVC_IVAL_60FPS);
    set_cur(PROBE, MJPEG, F720, UVC_IVAL_30FPS);        /* before the stream starts */
    CHECK(reads(COMMIT, UVC_GET_CUR, YUY2, F1080, UVC_IVAL_60FPS, UVC_FRAME_1080P_SIZE));
    CHECK(reads(PROBE, UVC_GET_CUR, MJPEG, F720, UVC_IVAL_30FPS, UVC_FRAME_720P_SIZE));
    uvc_stream_start();
    CHECK(streams(1920, 1080, UVC_IVAL_60FPS, 0));
    set_cur(PROBE, MJPEG, F720, UVC_IVAL_60FPS);        /* while it runs, then a restart */
    uvc_on_video_stall();
    CHECK(live.starts == 2 && streams(1920, 1080, UVC_IVAL_60FPS, 0));
    CHECK(reads(COMMIT, UVC_GET_CUR, YUY2, F1080, UVC_IVAL_60FPS, UVC_FRAME_1080P_SIZE));
    uvc_stream_stop();
    uvc_stream_start();                                 /* the next stream without a new commit */
    CHECK(streams(1920, 1080, UVC_IVAL_60FPS, 0));
    uvc_stream_stop();
    set_cur(COMMIT, MJPEG, F720, UVC_IVAL_60FPS);
    uvc_stream_start();
    CHECK(streams(1280, 720, UVC_IVAL_60FPS, 1));
}

#ifndef BOARD_MS2130S
/* The descriptor has the clock of a normal stream, and a probe the one of its mode */
static void test_header_clock(void) {
    static const uint8_t hz[4] = { UVC_HEADER_CLOCK };
    CHECK((hz[0] | hz[1] << 8 | hz[2] << 16 | (uint32_t)hz[3] << 24) == 125333333u);
    uvc_init();
    set_cur(PROBE, YUY2, F720, UVC_IVAL_30FPS);
    uvc_fill_probe(UVC_GET_CUR, 0);
    CHECK(LE32(uvc_ctrl_buf + 26) == 1280u * 100000u + UVC_IVAL_30FPS);
    set_cur(COMMIT, MJPEG, F1080, UVC_IVAL_60FPS);
    uvc_fill_probe(UVC_GET_CUR, 1);
    CHECK(LE32(uvc_ctrl_buf + 26) == 125333333u);
}
#endif

static void test_defaults_and_ranges(void) {
    uvc_init();
    CHECK(reads(PROBE, UVC_GET_CUR, YUY2, F1080, UVC_IVAL_60FPS, UVC_FRAME_1080P_SIZE));
    CHECK(reads(COMMIT, UVC_GET_CUR, YUY2, F1080, UVC_IVAL_60FPS, UVC_FRAME_1080P_SIZE));
    set_cur(PROBE, YUY2, F720, UVC_IVAL_30FPS);
#ifdef BOARD_MS2130S
    CHECK(reads(PROBE, UVC_GET_MIN, YUY2, F720, 10000000uL / 144u, UVC_FRAME_720P_SIZE));
#else
    CHECK(reads(PROBE, UVC_GET_MIN, YUY2, F720, UVC_IVAL_120FPS, UVC_FRAME_720P_SIZE));
#endif
    CHECK(reads(PROBE, UVC_GET_MAX, YUY2, F720, 1000000uL, UVC_FRAME_720P_SIZE));
    CHECK(reads(PROBE, UVC_GET_DEF, YUY2, F1080, UVC_IVAL_60FPS, UVC_FRAME_1080P_SIZE));
    set_cur(PROBE, 9, 99, 1);                           /* nothing of this is listed */
    CHECK(reads(PROBE, UVC_GET_CUR, YUY2, F1080, UVC_IVAL_60FPS, UVC_FRAME_1080P_SIZE));
    uvc_stream_start();                                 /* never committed: the default */
    CHECK(streams(1920, 1080, UVC_IVAL_60FPS, 0));
    uvc_stream_stop();
    set_cur(COMMIT, YUY2, F1080, UVC_IVAL_60FPS);
    superspeed = 0;                                     /* a link that lists other rates */
    uvc_stream_start();
    CHECK(streams(1920, 1080, 1000000uL, 0));
    uvc_stream_stop();
    superspeed = 1;
}

#ifdef BOARD_MS2130S
/* The formats only this board has, by their own frame lists */
static void test_raw_formats(void) {
    enum { NV12 = 3, RGB24 = 4 };
    uvc_init();
    set_cur(PROBE, NV12, 1, UVC_IVAL_60FPS);
    CHECK(reads(PROBE, UVC_GET_CUR, NV12, 1, UVC_IVAL_60FPS, 1920u * 1080u * 3u / 2u));
    set_cur(COMMIT, NV12, 2, 10000000uL / 240u);
    CHECK(reads(COMMIT, UVC_GET_CUR, NV12, 2, 10000000uL / 240u, 1280u * 720u * 3u / 2u));
    set_cur(PROBE, RGB24, 1, UVC_IVAL_30FPS);           /* another program asks before the stream starts */
    CHECK(reads(PROBE, UVC_GET_CUR, RGB24, 1, UVC_IVAL_30FPS, 1920u * 1080u * 3u));
    uvc_stream_start();
    CHECK(streams(1280, 720, 10000000uL / 240u, VID_FMT_NV12) && uvc_get_size_id() == F720);
    uvc_stream_stop();
    set_cur(COMMIT, RGB24, 99, 0);                      /* no such frame: the first one, at 60 fps */
    uvc_stream_start();
    CHECK(streams(1920, 1080, UVC_IVAL_60FPS, VID_FMT_RGB24));
    uvc_stream_stop();
}
#endif

/* Backlight Compensation is the layout switch: 0 stretch, 1 pillarbox, 2 native (not on the MS2130S) */
static void test_layout_control(void) {
    static const struct { uint8_t lo, hi, want; } sets[] = {
        { 0, 0, VID_ASPECT_STRETCH }, { 2, 0, VID_ASPECT_MAX }, { 1, 0, VID_ASPECT_FIT },
        { 3, 0, VID_ASPECT_FIT }, { 0, 1, VID_ASPECT_FIT }, { 255, 0, VID_ASPECT_FIT },
    };
    unsigned i;
    CHECK(uvc_pu_get(UVC_PU_BACKLIGHT_COMP, UVC_GET_MAX) == 2u && uvc_ctrl_buf[0] == VID_ASPECT_MAX && uvc_ctrl_buf[1] == 0u);
    CHECK(uvc_pu_get(UVC_PU_BACKLIGHT_COMP, UVC_GET_DEF) == 2u && uvc_ctrl_buf[0] == VID_ASPECT_FIT);
    for (i = 0; i < sizeof sets / sizeof sets[0]; i++) {
        uvc_ctrl_buf[0] = sets[i].lo;
        uvc_ctrl_buf[1] = sets[i].hi;
        uvc_pu_set(UVC_PU_BACKLIGHT_COMP);
        CHECK(video_layout == sets[i].want && uvc_get_pillarbox() == sets[i].want);
        CHECK(uvc_pu_get(UVC_PU_BACKLIGHT_COMP, UVC_GET_CUR) == 2u && uvc_ctrl_buf[0] == sets[i].want);
    }
#ifdef BOARD_MS2130S
    CHECK(VID_ASPECT_MAX == VID_ASPECT_FIT);
#else
    CHECK(VID_ASPECT_MAX == VID_ASPECT_NATIVE);
#endif
}

/* Live video stops in the middle of a frame: the host is told to drop it before anything new starts */
static void test_cut_frame(void) {
    for (unsigned fid = 0; fid < 2; fid++) {
        for (ending = 0; ending < 2; ending++) {
            uvc_stream_start();
            live.starts = sent.n = 0;
            hdr = 0x12348C0Cu | (fid << 8);
            uvc_on_hdmi_unlocked();
            if (ending) { CHECK(sent.n == 0 && live.starts == 0); uvc_on_ep7_cmd_complete(); }
            CHECK(sent.n == 1 && sent.len == 0 && live.starts == 0);        /* ends the payload that was cut */
            uvc_stream_on_xfer_complete();
            CHECK(sent.n == 2 && sent.at == DWC3_DMA_VID_BUF0 && sent.len == 12 && live.starts == 0);
            CHECK(sent.hdr == (0xC20Cu | (fid << 8)));          /* end of header, error, end of frame; the cut frame's ID */
            uvc_stream_on_xfer_complete();
            CHECK(sent.n == 2 && live.starts == 1);
            /* the stream is closed meanwhile, and opened again */
            uvc_on_hdmi_unlocked(); if (ending) uvc_on_ep7_cmd_complete();
            uvc_stream_stop(); uvc_stream_on_xfer_complete(); CHECK(live.starts == 1);
            uvc_stream_start(); CHECK(live.starts == 2);
            uvc_on_hdmi_unlocked(); if (ending) uvc_on_ep7_cmd_complete();
            uvc_stream_on_xfer_complete(); uvc_stream_stop(); uvc_stream_on_xfer_complete(); CHECK(live.starts == 2);
            uvc_stream_start(); CHECK(live.starts == 3);
            /* a stalled stream starts again at once */
            sent.n = 0; uvc_on_video_stall(); if (ending) uvc_on_ep7_cmd_complete();
            CHECK(sent.n == 0 && live.starts == 4);
            uvc_stream_stop();
        }
    }
    ending = 0;
    live.starts = 0;
}

int main(void) {
    test_cut_frame();
    test_probe_after_commit();
    test_defaults_and_ranges();
#ifndef BOARD_MS2130S
    test_header_clock();
#endif
    test_layout_control();
#ifdef BOARD_MS2130S
    test_raw_formats();
#endif
    puts("uvc: all tests passed");
    return 0;
}
