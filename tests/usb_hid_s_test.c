/* SPDX-License-Identifier: MIT */
/* Host test for the MS2130S parts of src/usb_hid.c and src/hid_cmd.c: the fast flash requests, what a bus reset ends, the HID
 * flash commands, "restart", and the drains with their event queue.
 * The Makefile links it with unresolved symbols allowed: only what these tests reach has a stand-in, and
 * anything else that is called crashes the test. */
#define TEST_SFRS
#define TEST_REG_ARRAY
#include "test_common.h"

#define USB_HID_TEST
static void handle_dwc3_event(uint32_t ev);
#include "../src/ms2130_regs.h"
#include "../src/usb_hid.c"
#include "../src/hid_cmd.c"

#include "test_usb_events.h"

/* --- stand-ins --- */
static uint8_t streaming, sounding;
uint8_t uvc_is_streaming(void) { return streaming; }
uint8_t audio_is_streaming(void) { return sounding; }
void uvc_stream_stop(void) { streaming = 0; }
void audio_stream_stop(void) { sounding = 0; }
void uvc_init(void) {}
void dwc3_core_init(void) {}
void dwc3_ep_bulk_in_reset_state(void) {}
void dwc3_ep_isoch_in_reset_state(void) {}
void dwc3_set_address(uint8_t addr) { CHECK(addr == 0); }
void dwc3_mem_write32(uint16_t addr, uint32_t val) { (void)addr; (void)val; }
uint8_t spi_flash_read_uid(__xdata uint8_t *uid) { (void)uid; return 0; }
volatile __xdata uint8_t wd_ticks[2];
__xdata uint8_t restart_due, trial_dbg_state = TRIAL_DONE;
__bit spi_flash_error;
static unsigned stops, gos, rom_gos, reloads, restart_val;
void dwc3_stop(void) { stops++; }
static int leaves;
void dwc3_leave(void) { leaves++; }
void restart_go(void) { gos++; restart_due = 0; }
void restart_go_rom(void) { rom_gos++; }
void restart_reload(void) { reloads++; }
void restart_request(uint8_t v) { restart_val = v; }
static unsigned ep0_ends, stalls;
void dwc3_ep0_stop(void) { CHECK(!stalls); ep0_ends++; }
void dwc3_ep0_stall(void) { stalls++; }
static unsigned trb_ep, trb_len;
static uint32_t trb_type;
void dwc3_ep0_start_trb(uint8_t ep, uint16_t addr, uint16_t len, uint32_t type) {
    (void)addr; trb_ep = ep; trb_len = len; trb_type = type;
}
static uint8_t ep0_out[256];                    /* what the host sends in the data stage */
void dwc3_mem_read_bytes(uint16_t a, __xdata uint8_t *b, uint8_t n) { CHECK(a == DWC3_DMA_EP0_DATA); memcpy(b, ep0_out, n); }
void dwc3_mem_read_page(uint16_t a, __xdata uint8_t *b) { CHECK(a == DWC3_DMA_EP0_DATA); memcpy(b, ep0_out, 256); }

/* the update (src/flash_update.c has its own test): what usb_hid.c asks of it */
__xdata uint8_t flash_update_state;
__xdata uint16_t flash_update_next = 0xFFFFu;
static unsigned begins, aborts, pages, last_len, last_fast;
static uint32_t last_addr;
static uint8_t last_page[256];
void flash_update_begin(void) { begins++; flash_update_state = FLASH_UPDATE_ACTIVE; flash_update_next = 0; }
void flash_update_abort(void) { aborts++; flash_update_state = FLASH_UPDATE_IDLE; flash_update_next = 0xFFFFu; }
void flash_update_page(uint32_t addr, __xdata uint8_t *buf, uint16_t len, uint8_t fast) {
    pages++; last_addr = addr; last_len = len; last_fast = fast;
    memcpy(last_page, buf, len);
    if (flash_update_state == FLASH_UPDATE_ACTIVE) flash_update_next++;
}

/* --- the handler --- */
#define RESET     (1u | (DWC3_DEVT_USBRST << 8))
#define EVENT(id) ((uint32_t)((1u << 1) | (DWC3_DEPEVT_XFERCOMPLETE << 6)) | ((uint32_t)(id) << 16))
#define EP5_WAITS ((uint32_t)((DWC3_EP_ISOCH_IN_PHYS << 1) | (DWC3_DEPEVT_XFERNOTREADY << 6)))
#define EP7_WAITS ((uint32_t)((DWC3_EP_BULK_IN_PHYS << 1) | (DWC3_DEPEVT_XFERNOTREADY << 6)))
static unsigned got[64], got_n;
static void handle_dwc3_event(uint32_t ev) {
    if (ev == RESET) { usb_bus_reset(); return; }
    CHECK(got_n < 64u);
    got[got_n++] = (unsigned)(ev >> 16);
}

static void start(void) {
    wr = waiting = got_n = 0;
    streaming = sounding = 0;
    begins = aborts = pages = 0;
    flash_update_state = FLASH_UPDATE_IDLE; flash_update_next = 0xFFFFu;
    evq_head = evq_n = 0;
    usb_hid_init();
    usb_is_ss = 1;
}
static uint8_t vendor(uint8_t type, uint8_t req, unsigned value, unsigned index, unsigned len) {
    const uint8_t s[8] = { type, req, (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)index, (uint8_t)(index >> 8),
                           (uint8_t)len, (uint8_t)(len >> 8) };
    memcpy(ep0_setup, s, 8);
    return hid_flash_request();
}
#define V_OUT 0x41u     /* vendor, interface */
#define V_IN  0xC1u

/* BEGIN erases the image: only for this board's product ID, and nothing else about it may be off */
static void test_begin(void) {
    start();
    CHECK(!vendor(V_OUT, FLASH_REQ_BEGIN, 0x2130, USB_IF_HID, 0));
    CHECK(!vendor(V_OUT, FLASH_REQ_BEGIN, 0x2131, USB_IF_HID, 0));
    CHECK(!vendor(V_OUT, FLASH_REQ_BEGIN, 0x0032, USB_IF_HID, 0));
    CHECK(!vendor(V_OUT, FLASH_REQ_BEGIN, 0, USB_IF_HID, 0));
    CHECK(!vendor(V_OUT, FLASH_REQ_BEGIN, 0x2132, USB_IF_HID, 1));
    CHECK(!vendor(V_IN, FLASH_REQ_BEGIN, 0x2132, USB_IF_HID, 0));
    CHECK(!vendor(V_OUT, FLASH_REQ_BEGIN, 0x2132, 0, 0));
    CHECK(!vendor(0x40, FLASH_REQ_BEGIN, 0x2132, USB_IF_HID, 0));       /* to the device */
    CHECK(begins == 0 && flash_update_state == FLASH_UPDATE_IDLE);
    flash_write_len = 256;                                              /* half a page over HID */
    CHECK(vendor(V_OUT, FLASH_REQ_BEGIN, 0x2132, USB_IF_HID, 0));
    CHECK(begins == 1 && flash_write_len == 0 && ep0_state == EP0_STATUS2_IN_WAIT);
}

static void test_write(void) {
    start();
    CHECK(!vendor(V_OUT, FLASH_REQ_WRITE, 0, USB_IF_HID, 256));         /* no BEGIN */
    CHECK(vendor(V_OUT, FLASH_REQ_BEGIN, 0x2132, USB_IF_HID, 0));
    CHECK(!vendor(V_OUT, FLASH_REQ_WRITE, 1, USB_IF_HID, 256));         /* not the next page */
    CHECK(!vendor(V_OUT, FLASH_REQ_WRITE, 0, USB_IF_HID, 255));
    CHECK(!vendor(V_IN, FLASH_REQ_WRITE, 0, USB_IF_HID, 256) && pages == 0);
    for (unsigned p = 0; p < 3; p++) {
        CHECK(vendor(V_OUT, FLASH_REQ_WRITE, p, USB_IF_HID, 256));
        CHECK(ep0_pending_out == OUT_FLASH_PAGE && ep0_state == EP0_DATA_OUT && trb_ep == 0 && trb_len == 512);
        for (unsigned i = 0; i < 256; i++) ep0_out[i] = (uint8_t)(i * 7 + p);
        ep0_handle_data_out();
        CHECK(pages == p + 1 && last_addr == p * 256u && last_len == 256 && last_fast == 1);
        CHECK(!memcmp(last_page, ep0_out, 256));
    }
    CHECK(!vendor(V_OUT, FLASH_REQ_WRITE, 2, USB_IF_HID, 256));         /* the same page again */
}

/* A bus reset ends the update: the next session starts with BEGIN, also when a page was on its way */
static void test_bus_reset(void) {
    for (int in_page = 0; in_page <= 1; in_page++) {
        start();
        CHECK(vendor(V_OUT, FLASH_REQ_BEGIN, 0x2132, USB_IF_HID, 0));
        CHECK(vendor(V_OUT, FLASH_REQ_WRITE, 0, USB_IF_HID, 256));
        if (!in_page) { ep0_handle_data_out(); ep0_state = EP0_STATUS3_IN_WAIT; }
        flash_write_len = 256;
        ep0_ends = stalls = 0;
        push(RESET);
        usb_hid_poll();
        CHECK(ep0_ends == (unsigned)in_page && stalls == 1);                            /* the transfer it came in */
        CHECK(aborts == 1 && flash_update_state == FLASH_UPDATE_IDLE && flash_write_len == 0);
        CHECK(ep0_state == EP0_SETUP && ep0_pending_out == OUT_NONE);
        ep0_handle_data_out();
        CHECK(pages == (in_page ? 0u : 1u));
        CHECK(!vendor(V_OUT, FLASH_REQ_WRITE, in_page ? 0 : 1, USB_IF_HID, 256));
    }
}

/* The same over HID, for ms213x_flash, and reports that aren't ours */
static void hid(uint8_t len, const uint8_t *c) {
    memcpy(ep0_out, c, len);
    LE16(&ep0_setup[6]) = len;
    ep0_pending_out = OUT_HID_SET;
    ep0_handle_data_out();
}
static void test_hid(void) {
    start();
    hid(9, (const uint8_t[9]){ 0x02, HID_OP_FLASH_ERASE });             /* another report ID */
    hid(9, (const uint8_t[9]){ HID_OP_FLASH_ERASE });
    CHECK(begins == 0);
    hid(8, (const uint8_t[8]){ HID_OP_FLASH_ERASE });
    hid(9, (const uint8_t[9]){ HID_REPORT_ID, HID_OP_FLASH_ERASE });
    CHECK(begins == 2);
    /* a write to 0xFFFF is "restart", other addresses are written */
    restart_val = 99; xreg[0xFFFF] = 0x55;
    hid(8, (const uint8_t[8]){ HID_OP_WRITE_XDATA, 0xFF, 0xFF, 1 });
    CHECK(restart_val == 1 && xreg[0xFFFF] == 0x55);
    hid(8, (const uint8_t[8]){ HID_OP_WRITE_XDATA, 0x12, 0x34, 7 });
    CHECK(xreg[0x1234] == 7);
}

/* An agreed reload is handed on once, when the host has read the answer: a second time would start its wait anew */
static void test_reload(void) {
    start();
    reloads = 0;
    reload_armed = 1;
    usb_hid_poll();
    CHECK(!reloads);
    LE16(&ep0_setup[6]) = 9;
    hid_send_report();
    CHECK(trb_ep == 1 && trb_len == 9);
    for (int i = 0; i < 3; i++) usb_hid_poll();
    CHECK(reloads == 1);
}

/* A restart that is due waits for the end of the request */
static void test_restart(void) {
    start();
    stops = gos = 0;
    restart_due = RESTART_DUE_RAM;
    ep0_state = EP0_DATA_IN;
    usb_hid_poll();
    CHECK(!stops && !gos);
    ep0_state = EP0_SETUP;
    usb_hid_poll();
    CHECK(stops == 1 && gos == 1 && !rom_gos && !leaves);
    restart_due = RESTART_DUE_ROM;              /* a reload stays off the bus for longer first */
    usb_hid_poll();
    CHECK(rom_gos == 1 && leaves == 1);
    restart_due = 0;
}

/* The drains keep what means something, in order, and drop the endpoints that only wait */
static void test_drain(void) {
    unsigned i;
    start();
    streaming = 1; sounding = 1;
    for (i = 1; i <= 20; i++) {
        push(EVENT(i)); push(EP7_WAITS | 0x8000u); push(EP5_WAITS);
        if (i % 5 == 0) usb_hid_drain();
    }
    CHECK(!waiting && got_n == 0 && evq_n == 20 && ep5_wants_start);
    push(EVENT(21));
    push(EP7_WAITS);                            /* without a transfer it starts a stream: kept */
    usb_hid_drain();
    push(EVENT(22));                            /* newer than all of them */
    usb_hid_poll();
    CHECK(!waiting && !evq_n && got_n == 23);
    for (i = 0; i < 21; i++) CHECK(got[i] == i + 1);
    CHECK(got[21] == 0 && got[22] == 22);

    start();                                    /* without video the long drain leaves everything */
    push(EVENT(1));
    usb_hid_drain_long();
    CHECK(waiting == 1 && !evq_n);

    start();                                    /* 32 fit, the rest is counted */
    usb_dbg_evq_lost = 0;
    for (i = 1; i <= 34; i++) push(EVENT(i));
    usb_hid_drain();
    CHECK(!waiting && evq_n == EVQ_LEN && usb_dbg_evq_lost == 2);
}

/* A host that found the card but doesn't configure it: connect anew, three times */
static void test_retry(void) {
    unsigned i;
    start();
    leaves = 0; usb_dbg_retries = usb_dbg_retry_all = 0;
    host_seen = 0;
    for (i = 0; i < 1000; i++) usb_hid_retry_tick();        /* no host */
    CHECK(!leaves);
    for (unsigned k = 1; k <= 5; k++) {
        host_seen = 1;
        for (i = 0; i < RETRY_TICKS - 1u; i++) usb_hid_retry_tick();
        CHECK(leaves == (int)(k > 4 ? 3 : k - 1));
        usb_hid_retry_tick();
        CHECK(leaves == (int)(k > 3 ? 3 : k));
    }
    host_seen = 1; usb_config_val = 1;                      /* it worked: the count starts over */
    usb_hid_retry_tick();
    CHECK(!usb_dbg_retries && usb_dbg_retry_all == 3);
    for (i = 0; i < 1000; i++) usb_hid_retry_tick();
    CHECK(leaves == 3);
    usb_config_val = 0;                                     /* taken away on purpose: stay */
    for (i = 0; i < 1000; i++) usb_hid_retry_tick();
    CHECK(leaves == 3);
    host_seen = 1;                                          /* a new link that isn't configured */
    for (i = 0; i < RETRY_TICKS; i++) usb_hid_retry_tick();
    CHECK(leaves == 4 && !usb_config_val);
}

int main(void) {
    test_begin();
    test_write();
    test_bus_reset();
    test_hid();
    test_reload();
    test_restart();
    test_retry();
    test_drain();
    printf("usb_hid MS2130S requests, bus reset, drains: ok\n");
    return 0;
}
