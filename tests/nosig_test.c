/* SPDX-License-Identifier: MIT */
/*
 * Runs src/nosig.c on the host with a simulated DWC3 SRAM and Bulk IN endpoint and writes the
 * MJPEG frames it sends for every frame size and both messages: two NO SIGNAL / OUT OF RANGE
 * frames, then the reset frame that goes before the handover to live video (issue #21).
 * tests/nosig_check.py compares them with tools/nosig_jpeg.py.
 *   make test
 *   build/nosig_test DIR        writes DIR/WxH_MSG.mjpg
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

static uint8_t regs[0x10000];
#define MS2130_REGS_H              /* SFR declarations only SDCC understands */
#define XREG(addr) (regs[(uint16_t)(addr)])
#define LE32(p) (*(uint32_t *)(void *)(p))
#define REG_VID_PKT_CTRL 0xF120u
#define VID_PKT_STOP     0x80u
#include "../src/nosig.c"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

/* --- simulated DWC3 SRAM and Bulk IN endpoint --- */
static uint8_t sram[0x10000];
static uint16_t uframe;
static int pending;                 /* a payload is in flight: complete it next */
static int keep = 1;                /* store the frames (MJPEG), or only count them (YUY2) */
static uint8_t frame[64 * 1024];
static size_t frame_len;
static int frames, last_fid = -1;
static FILE *out;

uint32_t dwc3_mem_read32(uint16_t addr) {
    CHECK((addr & 3u) == 0u);
    return (uint32_t)sram[addr] | (uint32_t)sram[addr + 1] << 8 | (uint32_t)sram[addr + 2] << 16 | (uint32_t)sram[addr + 3] << 24;
}
void dwc3_mem_write32(uint16_t addr, uint32_t val) {
    CHECK((addr & 3u) == 0u && addr < 0xF000u);   /* below the audio buffers */
    for (int i = 0; i < 4; i++) sram[addr + i] = (uint8_t)(val >> (8 * i));
}
uint16_t dwc3_uframe(void) { return uframe; }
void dwc3_ep_bulk_in_start(uint16_t buf_addr, uint16_t len) {
    uint8_t flags = sram[buf_addr + 1];
    CHECK(!pending);
    CHECK(sram[buf_addr] == 12u && len >= 12u && len <= uvc_max_payload());
    CHECK((flags & 0x80u) && (last_fid < 0 || (flags & 1u) != (uint8_t)last_fid || frame_len));
    if (keep) {
        CHECK(frame_len + len - 12u <= sizeof(frame));
        memcpy(frame + frame_len, sram + buf_addr + 12u, len - 12u);
    }
    frame_len += len - 12u;
    if (flags & 0x02u) {            /* EOF: the frame is complete */
        CHECK(last_fid < 0 || (flags & 1u) != (uint8_t)last_fid);
        last_fid = flags & 1u;
        if (keep) fwrite(frame, 1, frame_len, out);
        frame_len = 0;
        frames++;
    }
    pending = 1;
}
void usb_hid_poll(void) {}
static uint8_t superspeed = 1;
uint16_t uvc_max_payload(void) { return superspeed ? 30720u : 15360u; }
void video_idle_power_down(void) {}
void video_pkt_flush_end(void) {}

/* Complete payloads and pace frames until the handover (returns 1) or stop_at frames were sent */
static int run_until(int stop_at, int request_at) {
    for (long guard = 0; guard < 10000000L; guard++) {
        if (frames >= stop_at) return 0;
        if (frames == request_at) nosig_request_hdmi_handover();
        if (pending) {
            pending = 0;
            if (nosig_on_xfer_complete()) return 1;
        } else {
            uframe = (uint16_t)((uframe + 1u) & 0x3FFFu);
            nosig_poll();
        }
    }
    CHECK(0);
    return 0;
}

static void start_fmt(uint16_t w, uint16_t h, uint8_t msg, uint8_t mjpeg) {
    nosig_set_message(msg);
    pending = 0;
    frame_len = 0;
    nosig_stream_start(w, h, mjpeg, 333333uL);   /* 30 fps */
}
#define start(w, h, msg) start_fmt(w, h, msg, 1u)

/* The UVC frame sizes (uvc.c) */
static const uint16_t sizes[15][2] = {
    {1920, 1080}, {1600, 1200}, {1360, 768}, {1280, 1024}, {1280, 960}, {1280, 720}, {1024, 768}, {800, 600},
    {720, 576}, {720, 480}, {640, 480}, {640, 360}, {384, 216}, {320, 240}, {2560, 1440}
};

int main(int argc, char **argv) {
    char path[512];
    unsigned n = 0;
    CHECK(argc == 2);
    for (uint8_t msg = 0; msg < 2u; msg++) {
        for (int i = 0; i < 15; i++) {
            uint16_t w = sizes[i][0], h = sizes[i][1];
            snprintf(path, sizeof(path), "%s/%ux%u_%u.mjpg", argv[1], w, h, msg);
            CHECK((out = fopen(path, "wb")) != NULL);
            frames = 0;
            last_fid = -1;
            nosig_init();
            /* A handover asked for after two frames: screen, screen, reset frame, then live */
            start(w, h, msg);
            CHECK(run_until(10, 2) == 1 && frames == 3 && !nosig_is_active());
            /* Asked for at once and stopped in the reset frame: the next start shows the screen as before */
            start(w, h, msg);
            nosig_request_hdmi_handover();
            CHECK(run_until(4, -1) == 0);                    /* the screen */
            do {                                             /* up to the reset frame's first payload */
                if (pending) { pending = 0; CHECK(!nosig_on_xfer_complete()); }
                else { uframe = (uint16_t)((uframe + 1u) & 0x3FFFu); nosig_poll(); }
            } while (!frame_len);
            nosig_stream_stop();
            start(w, h, msg);
            CHECK(run_until(5, -1) == 0);                    /* the screen again */
            nosig_stream_stop();
            fclose(out);
            n++;
        }
    }
    /* YUY2 has no reset frame: the handover follows the frame it was asked in */
    keep = 0;
    for (superspeed = 0; superspeed < 2u; superspeed++) {
        frames = 0;
        last_fid = -1;
        start_fmt(640, 480, 0u, 0u);
        CHECK(run_until(10, 2) == 1 && frames == 2 && !nosig_is_active());
        nosig_stream_stop();
    }
    printf("nosig: %u MJPEG streams written, YUY2 handover OK\n", n);
    return 0;
}
