/* SPDX-License-Identifier: MIT */
/* Host test for the event queue in src/usb_hid.c (usb_hid_poll() and the two drains): a simulated DWC3
 * event buffer that fails the test when an event that isn't there is read or acknowledged.
 * Also the blank setting and the reload command (HID_OP_RELOAD) against a simulated flash. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { printf("FAILED %s:%d: %s\n", __func__, __LINE__, #c); exit(1); } } while (0)
/* SDCC's SFR declarations as plain variables */
#define __at(a)
#define __sfr  static volatile uint8_t
#define __sbit static volatile uint8_t
#define USB_HID_TEST
static void handle_dwc3_event(uint32_t ev);
/* XDATA registers as an array, and the firmware's own hand-over catch as one (CODE 0xF6E3 in the image) */
#include "../src/ms2130_regs.h"
#undef XREG
static uint8_t xreg[0x10000];
#define XREG(addr) (xreg[(uint16_t)(addr)])
static const uint8_t own_catch[8] = { 0x90, 0xFF, 0xFF, 0x74, 0x01, 0xF0, 0x80, 0xFE };
#define RELOAD_CATCH_CODE own_catch
#include "../src/usb_hid.c"

/* --- the simulated event buffer: 64 entries, the controller writes at wr, `waiting` are not acknowledged --- */
static uint32_t ring[EVT_BUF_ENTRIES];
static unsigned wr, waiting, pushed, acked;
static void push(uint32_t ev) {
    CHECK(waiting < EVT_BUF_ENTRIES);   /* an overflow kills USB */
    ring[wr] = ev; wr = (wr + 1u) % EVT_BUF_ENTRIES; waiting++; pushed++;
}
uint32_t dwc3_reg_read(uint16_t addr) { CHECK(addr == DWC3_GEVNTCOUNT0); return waiting * 4u; }
void dwc3_reg_write(uint16_t addr, uint32_t val) {
    CHECK(addr == DWC3_GEVNTCOUNT0 && val == 4u);
    CHECK(waiting);                     /* acknowledged an event that isn't there */
    waiting--; acked++;
}
uint32_t dwc3_mem_read32(uint16_t addr) {
    CHECK(addr >= DWC3_DMA_EVT_BUF && addr < DWC3_DMA_EVT_BUF + DWC3_DMA_EVT_SIZE && !(addr & 3u));
    CHECK(waiting);                     /* read an event that isn't there */
    CHECK((addr - DWC3_DMA_EVT_BUF) / 4u == (wr + EVT_BUF_ENTRIES - waiting) % EVT_BUF_ENTRIES);   /* the oldest */
    return ring[(addr - DWC3_DMA_EVT_BUF) / 4u];
}

/* --- stand-ins for what the queue and usb_hid_init() call --- */
static uint8_t streaming, ending;
uint8_t uvc_is_streaming(void) { return streaming; }
uint8_t dwc3_ep_bulk_in_is_ending(void) { return ending; }
void uvc_init(void) {}
void dwc3_core_init(void) {}
void uvc_stream_stop(void) {}
void audio_stream_stop(void) {}
void dwc3_ep_bulk_in_reset_state(void) {}
void dwc3_ep_isoch_in_reset_state(void) {}
void dwc3_set_address(uint8_t addr) { CHECK(addr == 0); }
void dwc3_ep0_start_trb(uint8_t ep, uint16_t addr, uint16_t len, uint32_t type) {
    CHECK(ep == 0 && addr == DWC3_DMA_EP0_SETUP && len == 8 && type == DWC3_TRBCTL_CONTROL_SETUP);
}
uint8_t spi_flash_read_uid(__xdata uint8_t *uid) { (void)uid; return 0; }

/* --- events: EP 7 XFERNOTREADY is what the drains remove, the others mean something and carry a number --- */
#define NOISE     ((uint32_t)((DWC3_EP_BULK_IN_PHYS << 1) | (DWC3_DEPEVT_XFERNOTREADY << 6)) | 0x12340000uL)
#define EVENT(id) ((uint32_t)((1u << 1) | (DWC3_DEPEVT_XFERCOMPLETE << 6)) | ((uint32_t)(id) << 16))

/* --- the handler: notes what it got, and the first one does the long work of the test --- */
static unsigned got[16], got_n, noise_handled;
static void (*work)(void);
static void handle_dwc3_event(uint32_t ev) {
    void (*w)(void) = work;
    if (ev == (1u | (DWC3_DEVT_USBRST << 8))) { usb_bus_reset(); return; }
    if (ev == NOISE) { noise_handled++; return; }
    CHECK(((uint16_t)ev & 0x03FFu) == (uint16_t)EVENT(0) && got_n < 16u);
    got[got_n++] = (unsigned)(ev >> 16);
    work = 0;
    if (w) w();
}

static void start(void) {
    wr = waiting = pushed = acked = got_n = noise_handled = 0;
    streaming = 1; ending = 0; work = 0;
    usb_hid_init();
    wr = 61;                            /* the buffer wraps in every test */
    evt_pos = (uint8_t)(wr * 4u);
}
/* Polls until nothing waits: every event handled or drained once, the numbered ones 1..count in order */
static void finish(unsigned count) {
    unsigned i;
    for (i = 0; i < 8u && (waiting || evt_kept_n); i++) usb_hid_poll();
    CHECK(!waiting && !evt_kept_n && acked == pushed);
    CHECK(got_n == count);
    for (i = 0; i < count; i++) CHECK(got[i] == i + 1u);
}

/* The handler of the first event takes `total` events out, one drain call each (a flash page, an erase) */
static unsigned total, short_drain;
static void work_drain(void) {
    unsigned i;
    for (i = waiting; i < total; i++) {   /* what waits now goes with the first call */
        push(NOISE);
        if (short_drain) usb_hid_drain(); else usb_hid_drain_long();
        CHECK(!waiting);
    }
}
/* `numbered` events wait, then some that mean nothing. 2 and 256 is where an 8-bit count of the drained
 * events is 0 again: the loop went on with a third event that wasn't there */
static void test_count(unsigned numbered, unsigned noise, unsigned drained, unsigned use_short) {
    unsigned i;
    start();
    for (i = 1; i <= numbered; i++) push(EVENT(i));
    for (i = 0; i < noise; i++) push(NOISE);
    total = drained; short_drain = use_short; work = work_drain;
    usb_hid_poll();
    CHECK(!waiting && pushed == drained + 1u);
    CHECK(noise_handled == 0u);
    finish(numbered);
}

/* Events set aside come before newer ones, also with planned ones left in the buffer */
static void work_order(void) {
    push(NOISE); push(EVENT(3)); push(NOISE); push(EVENT(4)); push(NOISE);
    usb_hid_drain_long();               /* takes 2 (planned), 3 and 4 */
    CHECK(!waiting && evt_kept_n == 3u);
    push(EVENT(5)); push(NOISE); push(EVENT(6));   /* stay in the buffer for now */
}
static void test_order(void) {
    start();
    push(EVENT(1)); push(EVENT(2));
    work = work_order;
    usb_hid_poll();
    CHECK(got_n == 4u && waiting == 3u);   /* 5 and 6 came after the loop counted */
    finish(6);
    CHECK(noise_handled == 1u);

    start();                            /* set aside outside the loop: still first */
    push(NOISE); push(EVENT(1)); push(NOISE);
    usb_hid_drain_long();
    CHECK(!waiting && evt_kept_n == 1u);
    push(EVENT(2));
    finish(2);
}

/* The list holds 4. With it full the long drain stops at the next event that means something */
static void work_full(void) {
    unsigned i;
    for (i = 2; i <= 7u; i++) { push(NOISE); push(EVENT(i)); }
    push(NOISE);
    usb_hid_drain_long();
    CHECK(evt_kept_n == EVT_KEPT_MAX && waiting == 4u);   /* 6, noise, 7, noise */
    usb_hid_drain_long();
    usb_hid_drain();
    CHECK(evt_kept_n == EVT_KEPT_MAX && waiting == 4u);
}
static void test_full(void) {
    start();
    push(EVENT(1));
    work = work_full;
    usb_hid_poll();
    finish(7);
    CHECK(noise_handled == 2u);
}

/* The short drain stops at the first event that means something and sets nothing aside; neither does
 * anything without a stream, and an EP 7 event means something while the endpoint ends a transfer */
static void test_short(void) {
    start();
    push(NOISE); push(NOISE); push(EVENT(1)); push(NOISE);
    streaming = 0;
    usb_hid_drain(); usb_hid_drain_long();
    CHECK(waiting == 4u);
    streaming = 1; ending = 1;
    usb_hid_drain();
    CHECK(waiting == 4u);
    ending = 0;
    usb_hid_drain();
    CHECK(waiting == 2u && !evt_kept_n);
    finish(1);
    CHECK(noise_handled == 1u);

    start();
    ending = 1;
    push(NOISE); push(EVENT(1));
    usb_hid_drain_long();
    CHECK(!waiting && evt_kept_n == 2u);
    finish(1);
    CHECK(noise_handled == 1u);
}

/* --- the blank setting (hid_set_blank()): what reaches the capture, its audio and HDMI OUT --- */
static uint8_t b_cap = 0xEE, b_aud = 0xEE, b_out = 0xEE, b_outmute = 0xEE, b_calls;
void video_set_blank(uint8_t colour) { b_cap = colour; b_calls++; }
void audio_set_blank_mute(uint8_t mode) { b_aud = mode; b_calls++; }
void hdmitx_set_blank(uint8_t colour, uint8_t mute) { b_out = colour; b_outmute = mute; b_calls++; }

static void test_blank(void) {
    hid_set_blank(HID_BLANK_CAPTURE | HID_BLANK_MUTE | 1u);            /* blank black --capture --mute */
    CHECK(hid_blank == (HID_BLANK_CAPTURE | HID_BLANK_MUTE | 1u) && b_cap == 1u && b_aud == 1u);
    b_calls = 0u;
    hid_set_blank(HID_BLANK_OUT | 3u);                                 /* blank red --out */
#ifdef BOARD_MS2131
    CHECK(hid_blank == (HID_BLANK_OUT | 3u) && b_cap == 0u && b_aud == 0u && b_out == 3u && b_outmute == 0u);
#else   /* no HDMI OUT: nothing changes, the capture stays blanked and muted */
    CHECK(hid_blank == (HID_BLANK_CAPTURE | HID_BLANK_MUTE | 1u) && b_cap == 1u && b_aud == 1u && !b_calls);
    hid_set_blank(HID_BLANK_OUT | HID_BLANK_MUTE | 5u);
    CHECK(hid_blank == (HID_BLANK_CAPTURE | HID_BLANK_MUTE | 1u) && !b_calls);
#endif
    hid_set_blank(4u);                                                 /* blank green: every side there is */
#ifdef BOARD_MS2131
    CHECK(hid_blank == (HID_BLANK_OUT | HID_BLANK_CAPTURE | 4u) && b_cap == 4u && b_out == 4u && b_aud == 0u);
    hid_set_blank(HID_BLANK_MUTE | 2u);
    CHECK(b_aud == 2u && b_outmute == 1u);
#else
    CHECK(hid_blank == (HID_BLANK_CAPTURE | 4u) && b_cap == 4u && b_aud == 0u);
#endif
    hid_set_blank(HID_BLANK_OUT);                                      /* colour 0 = off, whatever else is set */
    CHECK(hid_blank == 0u && b_cap == 0u && b_aud == 0u);
#ifdef BOARD_MS2131
    CHECK(b_out == 0u && b_outmute == 0u);
#endif
}

/* --- the reload command (hid_handle_reload()): what it answers, and when the firmware leaves --- */
static uint8_t sim_flash[0x10000];
static unsigned flash_reads, reload_calls;
void spi_flash_read(uint32_t addr, __xdata uint8_t *buf, uint16_t len) {
    CHECK(addr < sizeof sim_flash && len <= sizeof sim_flash - addr);
    memcpy(buf, sim_flash + addr, len);
    flash_reads++;
}
void reload_go(void) { reload_calls++; }

/* One A4 request; returns the result byte of the answer */
static uint8_t reload_request(uint8_t go, uint8_t k0, uint8_t k1) {
    memset(hid_cmd, 0, sizeof hid_cmd);
    memset(hid_resp_buf, 0xEE, sizeof hid_resp_buf);
    hid_cmd[0] = HID_OP_RELOAD; hid_cmd[1] = go; hid_cmd[2] = k0; hid_cmd[3] = k1;
    flash_reads = 0;
    hid_handle_reload();
    CHECK(hid_resp_buf[0] == HID_OP_RELOAD && hid_resp_buf[1] == go);
    return hid_resp_buf[2];
}

static void test_reload(void) {
    start();
    streaming = 0;
    reload_calls = 0;
    /* the same in an MS2130 and an MS2131 build (the Makefile runs this test once for each) */
    const unsigned at = 0x30u + RELOAD_CATCH_ADDR;      /* the catch in the flash image */
    CHECK(RELOAD_CATCH_ADDR == 0xF6E3u && RELOAD_CATCH_LEN == sizeof own_catch);
    CHECK(HID_BUILD_RELOAD == 0x04u);
    /* an image as the build makes it: code length 0xF6EB, the catch its last 8 bytes */
    memset(sim_flash, 0xFF, sizeof sim_flash);
    sim_flash[0] = 0x3C; sim_flash[1] = 0xC3; sim_flash[2] = 0xF6; sim_flash[3] = 0xEB;
    memcpy(sim_flash + at, own_catch, sizeof own_catch);
    xreg[0xFF10] = 2;
    flash_write_len = 77u;

    /* a check alone never arms */
    CHECK(reload_request(0, 'L', 'D') == RELOAD_OK && reload_state == RELOAD_IDLE && flash_reads == 2u);
    CHECK(flash_write_len == 0u);                       /* the page buffer was used: a staged write is void */
    /* wrong letters or another go value: refused before the flash is read */
    CHECK(reload_request(1, 'L', 'X') == RELOAD_ERR_KEY && reload_request(1, 0, 0) == RELOAD_ERR_KEY);
    CHECK(reload_request(2, 'L', 'D') == RELOAD_ERR_KEY && flash_reads == 0u && reload_state == RELOAD_IDLE);

    /* what the flash can hold */
    sim_flash[1] = 0xFF;                                /* no header: an erased or half-written flash */
    CHECK(reload_request(1, 'L', 'D') == RELOAD_ERR_NO_IMAGE && reload_state == RELOAD_IDLE);
    sim_flash[1] = 0xC3;
    sim_flash[3] = 0xEA;                                /* one byte short of the catch's end */
    CHECK(reload_request(1, 'L', 'D') == RELOAD_ERR_NO_CATCH && flash_reads == 1u);
    sim_flash[2] = 0xE8; sim_flash[3] = 0xAE;           /* an older release: ends far below */
    CHECK(reload_request(1, 'L', 'D') == RELOAD_ERR_NO_CATCH && reload_state == RELOAD_IDLE);
    sim_flash[2] = 0xFC; sim_flash[3] = 0x00;           /* long enough, other code at the address */
    for (unsigned i = 0; i < sizeof own_catch; i++) {
        sim_flash[at + i] ^= 0x10;
        CHECK(reload_request(1, 'L', 'D') == RELOAD_ERR_NO_CATCH && reload_state == RELOAD_IDLE);
        sim_flash[at + i] ^= 0x10;
    }
    xreg[0xFF10] = 0;                                   /* the chip would not switch to its ROM */
    CHECK(reload_request(1, 'L', 'D') == RELOAD_ERR_STATE && flash_reads == 0u && reload_state == RELOAD_IDLE);
    xreg[0xFF10] = 2;

    /* A bus reset aborts the request, even after GET_REPORT has started its data stage. */
    for (int reading = 0; reading <= 1; reading++) {
        CHECK(reload_request(1, 'L', 'D') == RELOAD_OK);
        if (reading) {
            reload_answer_read();
            ep0_state = EP0_DATA_IN;
            ep0_setup_armed = 0;
        }
        push(1u | (DWC3_DEVT_USBRST << 8));
        usb_hid_poll();
        CHECK(reload_calls == 0u && reload_state == RELOAD_IDLE && ep0_state == EP0_SETUP);
    }

    /* agreed: nothing happens until the host has read the answer and the transfer is through */
    CHECK(reload_request(1, 'L', 'D') == RELOAD_OK && reload_state == RELOAD_ARMED);
    ep0_state = EP0_SETUP;
    usb_hid_poll();
    CHECK(reload_calls == 0u);
    reload_answer_read();                               /* GET_REPORT: its data stage starts */
    CHECK(reload_state == RELOAD_ANSWERED);
    ep0_state = EP0_DATA_IN;
    usb_hid_poll();
    ep0_state = EP0_STATUS3_OUT_WAIT;
    usb_hid_poll();
    ep0_state = EP0_STATUS_ACTIVE;
    usb_hid_poll();
    CHECK(reload_calls == 0u);
    ep0_state = EP0_SETUP;                              /* status stage complete */
    usb_hid_poll();
    CHECK(reload_calls == 1u);

    /* a GET_REPORT without an agreed reload starts nothing, nor does a check after one was agreed */
    reload_state = RELOAD_IDLE;
    reload_answer_read();
    usb_hid_poll();
    CHECK(reload_state == RELOAD_IDLE && reload_calls == 1u);
    CHECK(reload_request(1, 'L', 'D') == RELOAD_OK && reload_state == RELOAD_ARMED);
    usb_hid_init();                                     /* a start of the firmware forgets it */
    CHECK(reload_state == RELOAD_IDLE);
    /* "not in this build" is a number hosts know, and nothing here answers it */
    CHECK(RELOAD_ERR_BOARD == 1u);
    CHECK(HID_STATUS_PROTO_VER == 19u);
}

int main(void) {
    static const unsigned drained[] = { 1, 4, 63, 64, 65, 254, 255, 256, 257, 258, 259, 511, 512, 513, 1024 };
    unsigned i, numbered;
    for (i = 0; i < sizeof drained / sizeof drained[0]; i++) {
        for (numbered = 1; numbered <= 5u; numbered++) {
            if (drained[i] < numbered) continue;   /* at least one drain call */
            test_count(numbered, 0, drained[i], 0);
            if (drained[i] >= numbered + 3u) test_count(numbered, 3, drained[i], 0);
        }
        test_count(1, 0, drained[i], 1);
        if (drained[i] >= 3u) test_count(1, 2, drained[i], 1);
    }
    test_order();
    test_full();
    test_short();
    test_blank();
    test_reload();
    printf("usb_hid event queue, blank, reload: ok\n");
    return 0;
}
