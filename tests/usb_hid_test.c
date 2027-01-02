/* SPDX-License-Identifier: MIT */
/* Host test for the event queue in src/usb_hid.c (usb_hid_poll() and the two drains): a simulated DWC3
 * event buffer that fails the test when an event that isn't there is read or acknowledged.
 * Also, from src/hid_cmd.c, the blank setting and the reload command (HID_OP_RELOAD) against a simulated flash, the latency bits of
 * status page 4, the clocks of page 9, the layout of page 18 and the settings keys (HID_OP_CONFIG).
 * And the shortest data stage that ep0_receive() takes for each kind of request.
 * And a bus reset in every state of a control transfer.
 * Only what these tests reach has a stand-in (LINK_REACHED in the Makefile). */
#define TEST_SFRS
#define TEST_REG_ARRAY
#include "test_common.h"

#define USB_HID_TEST
static void handle_dwc3_event(uint32_t ev);
/* XDATA registers as an array, and the firmware's own hand-over catch as one (CODE 0xF6E3 in the image) */
#include "../src/ms2130_regs.h"
static const uint8_t own_catch[8] = { 0x90, 0xFF, 0xFF, 0x74, 0x01, 0xF0, 0x80, 0xFE };
#define RELOAD_CATCH_CODE own_catch
#include "../src/usb_hid.c"
#include "../src/hid_cmd.c"
#define restart_note (&xreg[RESTART_NOTE])
#include "../src/restart.c"
uint8_t trial_dbg_state;
void flash_trial_stop(void) { trial_dbg_state = TRIAL_OFF; }

#include "test_usb_events.h"

/* --- stand-ins for what the queue and usb_hid_init() call --- */
static uint8_t streaming, ending;
uint8_t uvc_is_streaming(void) { return streaming; }
uint8_t dwc3_ep_bulk_in_is_ending(void) { return ending; }
void uvc_init(void) {}
void dwc3_core_init(void) {}
static uint8_t bus_fast;
void dwc3_bus_clock(uint8_t fast) { bus_fast = fast; }
static unsigned video_stops, video_clears;     /* and in this order */
void uvc_stream_stop(void) { video_stops++; }
void dwc3_ep_bulk_in_clear_halt(void) { CHECK(video_stops == ++video_clears); }
void audio_stream_stop(void) {}
void dwc3_ep_bulk_in_reset_state(void) {}
void dwc3_ep_isoch_in_reset_state(void) {}
void dwc3_set_address(uint8_t addr) { CHECK(addr == 0); }
static unsigned data_trbs, data_trb_len;     /* data stages from the host that were started */
void dwc3_ep0_start_trb(uint8_t ep, uint16_t addr, uint16_t len, uint32_t type) {
    if (ep == 0 && addr == DWC3_DMA_EP0_DATA && type == DWC3_TRBCTL_CONTROL_DATA) {
        data_trbs++; data_trb_len = len;
        return;
    }
    CHECK(ep == 0 && addr == DWC3_DMA_EP0_SETUP && len == 8 && type == DWC3_TRBCTL_CONTROL_SETUP);
}
uint8_t spi_flash_read_uid(__xdata uint8_t *uid) { (void)uid; return 0; }
static unsigned stalls;
void dwc3_ep0_stall(void) { stalls++; }
static unsigned ep0_ends;
void dwc3_ep0_stop(void) { CHECK(!ep0_setup_armed && !stalls); ep0_ends++; }
uint8_t uvc_pu_known(uint8_t cs) { (void)cs; return 1; }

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
static unsigned block_erases;
void spi_flash_block_erase(uint32_t addr) { CHECK(addr == 0u && trial_dbg_state == TRIAL_OFF); block_erases++; }
static uint8_t off_the_bus;
void dwc3_leave(void) { CHECK(bus_fast == 0u && !streaming); off_the_bus++; }
void reload_go(void) { CHECK(off_the_bus == reload_calls + 1u); reload_calls++; }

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
    CHECK(reload_request(0, 'L', 'D') == RELOAD_OK && !reload_armed && !hid_reload_now && flash_reads == 2u);
    CHECK(flash_write_len == 0u);                       /* the page buffer was used: a staged write is void */
    /* wrong letters or another go value: refused before the flash is read */
    CHECK(reload_request(1, 'L', 'X') == RELOAD_ERR_KEY && reload_request(1, 0, 0) == RELOAD_ERR_KEY);
    CHECK(reload_request(2, 'L', 'D') == RELOAD_ERR_KEY && flash_reads == 0u && !reload_armed && !hid_reload_now);

    /* what the flash can hold */
    sim_flash[1] = 0xFF;                                /* no header: an erased or half-written flash */
    CHECK(reload_request(1, 'L', 'D') == RELOAD_ERR_NO_IMAGE && !reload_armed && !hid_reload_now);
    sim_flash[1] = 0xC3;
    sim_flash[3] = 0xEA;                                /* one byte short of the catch's end */
    CHECK(reload_request(1, 'L', 'D') == RELOAD_ERR_NO_CATCH && flash_reads == 1u);
    sim_flash[2] = 0xE8; sim_flash[3] = 0xAE;           /* an older release: ends far below */
    CHECK(reload_request(1, 'L', 'D') == RELOAD_ERR_NO_CATCH && !reload_armed && !hid_reload_now);
    sim_flash[2] = 0xFC; sim_flash[3] = 0x00;           /* long enough, other code at the address */
    for (unsigned i = 0; i < sizeof own_catch; i++) {
        sim_flash[at + i] ^= 0x10;
        CHECK(reload_request(1, 'L', 'D') == RELOAD_ERR_NO_CATCH && !reload_armed && !hid_reload_now);
        sim_flash[at + i] ^= 0x10;
    }
    xreg[0xFF10] = 0;                                   /* the chip would not switch to its ROM */
    CHECK(reload_request(1, 'L', 'D') == RELOAD_ERR_STATE && flash_reads == 0u && !reload_armed && !hid_reload_now);
    xreg[0xFF10] = 2;
    for (trial_dbg_state = TRIAL_WAIT; trial_dbg_state <= TRIAL_WRITE; trial_dbg_state++)    /* the header isn't back yet */
        CHECK(reload_request(1, 'L', 'D') == RELOAD_ERR_NOT_YET && flash_reads == 0u && !reload_armed);
    flash_erase_image();                                /* a new image comes: the trial of this one ends */
    CHECK(trial_dbg_state == TRIAL_OFF && block_erases == 1u);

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
        CHECK(reload_calls == 0u && !reload_armed && !hid_reload_now && ep0_state == EP0_SETUP);
    }

    /* agreed: nothing happens until the host has read the answer and the transfer is through */
    CHECK(reload_request(1, 'L', 'D') == RELOAD_OK && reload_armed && !hid_reload_now);
    ep0_state = EP0_SETUP;
    usb_hid_poll();
    CHECK(reload_calls == 0u);
    reload_answer_read();                               /* GET_REPORT: its data stage starts */
    CHECK(!reload_armed && hid_reload_now);
    ep0_state = EP0_DATA_IN;
    usb_hid_poll();
    ep0_state = EP0_STATUS3_OUT_WAIT;
    usb_hid_poll();
    ep0_state = EP0_STATUS_ACTIVE;
    usb_hid_poll();
    CHECK(reload_calls == 0u);
    bus_fast = 1u;                                      /* as during a stream with fast-usb */
    ep0_state = EP0_SETUP;                              /* status stage complete */
    usb_hid_poll();
    CHECK(reload_calls == 1u && bus_fast == 0u);        /* the loader gets the normal clock */

    /* a GET_REPORT without an agreed reload starts nothing, nor does a check after one was agreed */
    hid_reload_now = 0;
    reload_answer_read();
    usb_hid_poll();
    CHECK(!reload_armed && !hid_reload_now && reload_calls == 1u);
    CHECK(reload_request(1, 'L', 'D') == RELOAD_OK && reload_armed && !hid_reload_now);
    usb_hid_init();                                     /* a start of the firmware forgets it */
    CHECK(!reload_armed && !hid_reload_now);
    /* "not in this build" is a number hosts know, and nothing here answers it */
    CHECK(RELOAD_ERR_BOARD == 1u);
    CHECK(HID_STATUS_PROTO_VER == 25u);
}

/* "restart" is a write of the host to 0xFFFF, and only that one is a request. There is none while the image's header is
 * only in RAM. The reset itself is assembly: tests/ms2130_boot.py runs it */
static void test_cpu_reset(void) {
    static const uint8_t other[8] = { HID_OP_WRITE_XDATA, 0xF0, 0x00, 1 }, reset[8] = { HID_OP_WRITE_XDATA, 0xFF, 0xFF, 1 };
    start();
    restart_note[3] = 0;
    memcpy(hid_cmd, other, 8);
    hid_handle_set_report();
    CHECK(xreg[0xF000] == 1 && restart_note[3] == 0);
    memcpy(hid_cmd, reset, 8);
    hid_handle_set_report();
    CHECK(restart_note[3] == RESTART_REQUEST && xreg[0xFFFF] == 0);
    for (trial_dbg_state = TRIAL_OFF; trial_dbg_state <= TRIAL_FAILED; trial_dbg_state++) {
        restart_note[3] = 0;
        restart_request(0);             /* only bit 0 is the reset */
        CHECK(restart_note[3] == 0);
        restart_request(1);
        CHECK(restart_note[3] == (trial_dbg_state < TRIAL_CHECK || trial_dbg_state > TRIAL_WRITE ? RESTART_REQUEST : 0));
    }
    trial_dbg_state = TRIAL_OFF;
    restart_note[3] = xreg[0xF000] = 0;
}

/* --- status pages and settings keys (hid_fill_status(), hid_handle_config()) --- */
/* What a status page reads from the other modules. All 0 or idle unless named below */
uvc_state_t uvc_state;
uint8_t aud_dbg_recovers, codec_dbg_present, dwc3_forced_hs, hdmi_dbg_avi_q, hdmi_dbg_avi_vic, hdmi_dbg_no_frames;
uint8_t cur_f006, vid_dbg_fit, vid_dbg_pwr_gated, par_dbg_on, sdram_turbo, usb_turbo, usb_level, lat_extreme;
uint8_t vid_dbg_layout;
uint16_t vid_dbg_disp_w, vid_dbg_disp_h;
uint16_t cur_htot, cur_vtot, vid_dbg_mem_w, vid_dbg_load;
uint8_t audio_get_fifo_sts(void) { return 0; }
uint8_t audio_get_gain(void) { return 0; }
uint8_t audio_get_health(void) { return 0; }
uint8_t audio_get_mute(void) { return 0; }
uint32_t audio_get_rate(void) { return 0; }
int16_t audio_get_volume(void) { return 0; }
uint8_t audio_is_streaming(void) { return 0; }
uint8_t edid_clear_saved(void) { return 0; }
uint8_t edid_has_saved(void) { return 0; }
uint8_t edid_live_source(void) { return 0; }
uint8_t hdmirx_clk_is_stable(void) { return 0; }
uint8_t hdmirx_get_bpc(void) { return 0; }
uint16_t hdmirx_get_clk_raw(void) { return 0; }
uint8_t hdmirx_get_colorspace(void) { return 0; }
uint32_t hdmirx_get_frame_ticks(void) { return 0; }
uint8_t hdmirx_get_hpd_level(void) { return 0; }
uint8_t hdmirx_get_hpd_policy(void) { return 0; }
uint16_t hdmirx_get_input_htot(void) { return 0; }
uint8_t hdmirx_get_input_size(__xdata uint16_t *w, __xdata uint16_t *h) { (void)w; (void)h; return 0; }
void hdmirx_get_link_errors(__xdata uint16_t *e) { (void)e; }
void hdmirx_get_raw_size(__xdata uint16_t *w, __xdata uint16_t *h) { (void)w; (void)h; }
uint8_t hdmirx_get_rgb_full_range(void) { return 0; }
uint8_t hdmirx_has_5v(void) { return 0; }
uint8_t hdmirx_hpd_pending(void) { return 0; }
uint8_t hdmirx_is_locked(void) { return 0; }
uint8_t nosig_is_active(void) { return 0; }
uint8_t nosig_shown_message(void) { return 0; }
static uint8_t layout;
uint8_t uvc_get_pillarbox(void) { return layout; }
uint8_t uvc_get_size_id(void) { return 0; }
uint8_t video_get_input_state(void) { return 0; }
uint32_t video_get_jpeg_avg(void) { return 0; }
uint32_t video_get_jpeg_last(void) { return 0; }
uint32_t video_get_jpeg_peak(void) { return 0; }
uint8_t video_get_pattern(void) { return 0; }
static uint8_t sdram_clock;
uint8_t video_get_sdram_clock(void) { return sdram_clock; }
uint8_t video_is_live(void) { return 0; }
uint8_t codec_get_out_level(void) { return 0; }
uint8_t hdmitx_get_hdr(void) { return 0; }
static uint8_t low_latency;
uint8_t video_get_low_latency(void) { return low_latency; }
uint8_t video_get_latency(void) { return lat_extreme ? 2u : low_latency; }
/* The live setters: which one was called last, and with what */
enum { NONE, LATENCY, PILLARBOX, HPD, FIT, FIRST_COPY, FAST_SDRAM, FAST_USB, PATTERN, HDR, LEVEL };
static uint8_t live_set = NONE, live_val;
static void live(uint8_t which, uint8_t v) { live_set = which; live_val = v; }
void video_set_latency(uint8_t v) { live(LATENCY, v); low_latency = v ? 1u : 0u; lat_extreme = (v == 2u); }
void uvc_set_pillarbox(uint8_t v) { live(PILLARBOX, v); layout = v; }
void hdmirx_set_hpd_policy(uint8_t v) { live(HPD, v); }
void video_set_fit(uint8_t v) { live(FIT, v); }
void video_set_first_copy(uint8_t v) { live(FIRST_COPY, v); }
void video_set_fast_sdram(uint8_t v) { live(FAST_SDRAM, v); }
void video_set_fast_usb(uint8_t v) { live(FAST_USB, v); usb_turbo = v; }
void video_set_pattern(uint8_t v) { live(PATTERN, v); }
void hdmitx_set_hdr(uint8_t v) { live(HDR, v); }
void codec_set_out_level(uint8_t v) { live(LEVEL, v); }
/* The settings store: the fields as src/settings.h numbers them, the on-flash layout */
static uint8_t store[SETTINGS_NUM_FIELDS];
static unsigned store_sets;
uint8_t settings_get(uint8_t field) { CHECK(field < SETTINGS_NUM_FIELDS); return store[field]; }
uint8_t settings_set(uint8_t field, uint8_t val) { CHECK(field < SETTINGS_NUM_FIELDS); store[field] = val; store_sets++; return SETTINGS_OK; }
uint8_t settings_reset(void) { memset(store, SETTINGS_UNSET, sizeof store); return SETTINGS_OK; }
uint8_t settings_state(void) { return SETTINGS_ST_LOADED; }
uint16_t settings_slots_used(void) { return 1; }
uint8_t settings_flash_capacity(void) { return 0x14; }

/* Status page 4, d3: bit 0 = low latency, and since protocol 20 bit 1 = the setting is extreme (low as well) */
static void test_status_latency(void) {
    const uint8_t *d = &hid_resp_buf[2];
    CHECK(HID_STATUS_PROTO_VER >= 20u);
    video_set_latency(0u);
    hid_fill_status(4u);
    CHECK(hid_resp_buf[0] == HID_OP_STATUS && hid_resp_buf[1] == 4u && d[0] == HID_STATUS_PROTO_VER && d[3] == 0u);
    video_set_latency(1u);
    hid_fill_status(4u);
    CHECK(d[3] == 1u);
    video_set_latency(2u);
    hid_fill_status(4u);
    CHECK(d[3] == 3u);
    video_set_latency(1u);
    hid_fill_status(4u);
    CHECK(d[3] == 1u);
    video_set_latency(0u);
}

static void test_status_layout(void) {
    const uint8_t *d = &hid_resp_buf[2];
    uvc_set_pillarbox(VID_ASPECT_NATIVE);
    vid_dbg_disp_w = 1024;
    vid_dbg_disp_h = 768;
    vid_dbg_layout = VID_LAYOUT_TOP_LEFT | VID_LAYOUT_1TO1;
    hid_fill_status(18u);
    CHECK(d[0] == 0 && d[1] == 4 && d[2] == 0 && d[3] == 3);
    CHECK(d[4] == 3 && d[5] == 2);
}

/* Status page 9: d3 = the SDRAM clock as video_get_sdram_clock() has it (since protocol 21 also 4 = 273 MHz), d4 = the
 * USB bus clock now: the stream's (0 = 250 MHz, 1 = 320, 2 = 309; 23 had 336 for both) while the pipeline runs, and the
 * normal one when it is powered down, which resets it */
static void test_status_clocks(void) {
    const uint8_t *d = &hid_resp_buf[2];
    uint8_t level;
    CHECK(HID_STATUS_PROTO_VER >= 24u);
    for (level = 0u; level < 3u; level++) {
        usb_level = level;
        vid_dbg_pwr_gated = 0u;
        sdram_clock = (uint8_t)(0xC0u | (4u - level));
        hid_fill_status(9u);
        CHECK(hid_resp_buf[0] == HID_OP_STATUS && hid_resp_buf[1] == 9u && d[3] == sdram_clock && d[4] == level);
        vid_dbg_pwr_gated = 1u;
        hid_fill_status(9u);
        CHECK(d[3] == sdram_clock && d[4] == 0u);
    }
    usb_level = 0u; vid_dbg_pwr_gated = 0u; sdram_clock = 0u;
}

/* Key | 0x80 saves the boot default of the same setting, each in its own field of the store, and changes
 * nothing that runs; the key alone changes what runs and saves nothing */
static void test_config_keys(void) {
    static const struct { uint8_t key, field, which, val; } keys[] = {
        { 0x01, 0, LATENCY, 2 }, { 0x02, 1, PILLARBOX, 1 }, { 0x04, 3, HPD, 1 }, { 0x05, 4, FIT, 0 },
        { 0x06, 5, FIRST_COPY, 0 }, { 0x09, 8, FAST_SDRAM, 1 }, { 0x0C, 9, FAST_USB, 1 },
#ifdef BOARD_MS2131
        { 0x07, 6, HDR, 1 }, { 0x08, 7, LEVEL, 0x60 },
#endif
    };
    unsigned i, f;
    codec_dbg_present = 1u;                                 /* else the level key is answered as unknown */
    for (i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        memset(store, SETTINGS_UNSET, sizeof store);
        store_sets = 0; live_set = NONE;
        hid_handle_config(keys[i].key | 0x80u, 1u, keys[i].val);
        CHECK(hid_resp_buf[0] == HID_OP_CONFIG && hid_resp_buf[1] == (keys[i].key | 0x80u));
        CHECK(hid_resp_buf[2] == keys[i].val && hid_resp_buf[3] == 1u && hid_resp_buf[4] == SETTINGS_OK);
        CHECK(store_sets == 1u && live_set == NONE);
        for (f = 0; f < SETTINGS_NUM_FIELDS; f++) CHECK(store[f] == (f == keys[i].field ? keys[i].val : SETTINGS_UNSET));
        hid_handle_config(keys[i].key | 0x80u, 0u, 0u);     /* a read saves nothing */
        CHECK(hid_resp_buf[2] == keys[i].val && store_sets == 1u);

        hid_handle_config(keys[i].key, 1u, keys[i].val);
        CHECK(live_set == keys[i].which && live_val == keys[i].val && store_sets == 1u && hid_resp_buf[3] == 1u);
    }
    /* force-usb2 is saved only (field 2): what this boot uses can't change */
    memset(store, SETTINGS_UNSET, sizeof store);
    live_set = NONE;
    hid_handle_config(0x83u, 1u, 1u);
    CHECK(store[2] == 1u && hid_resp_buf[2] == 1u);
    hid_handle_config(0x03u, 1u, 1u);
    CHECK(live_set == NONE && hid_resp_buf[2] == 0u);
    /* the answers of the two keys that came with protocol 20 */
    hid_handle_config(0x0Cu, 1u, 1u);
    CHECK(hid_resp_buf[2] == 1u);
    hid_handle_config(0x0Cu, 1u, 0u);
    CHECK(hid_resp_buf[2] == 0u);
    hid_handle_config(0x01u, 1u, 2u);
    CHECK(hid_resp_buf[2] == 2u);
    hid_handle_config(0x01u, 0u, 0u);
    CHECK(hid_resp_buf[2] == 2u);
    hid_handle_config(0x01u, 1u, 0u);
    /* a key no firmware has: answered as unknown, nothing saved */
    store_sets = 0;
    hid_handle_config(0x8Du, 1u, 1u);
    CHECK(hid_resp_buf[3] == 0u && store_sets == 0u);
}

/* --- data stages from the host (ep0_receive()): none is started for fewer bytes than the request acts on --- */
static uint8_t receive(uint8_t out, unsigned wlength) {
    uint8_t r;
    ep0_setup[6] = (uint8_t)wlength; ep0_setup[7] = (uint8_t)(wlength >> 8);
    data_trbs = 0;
    ep0_state = EP0_SETUP;
    ep0_pending_out = OUT_NONE;
    r = ep0_receive(out);
    if (r) CHECK(data_trbs == 1u && ep0_state == EP0_DATA_OUT && ep0_pending_out == out);
    else CHECK(data_trbs == 0u && ep0_state == EP0_SETUP && ep0_pending_out == OUT_NONE);  /* the caller stalls */
    return r;
}
static void test_short_data(void) {
    /* the fewest bytes each kind reads from the buffer the data stage fills, which every transfer shares */
    static const struct { uint8_t out; unsigned min; } k[] = {
        { OUT_NONE, 1u },           /* SET_SEL, the sample rate: not used, but a stage of no bytes never comes */
        { OUT_HID_SET, 8u },        /* a report without its ID */
        { OUT_UVC_PROBE, 26u },     /* the UVC 1.0 length: hosts that know no more send that */
        { OUT_UVC_COMMIT, 26u },
        { OUT_UVC_PU, 2u },
        { OUT_UAC_MUTE, 1u },
        { OUT_UAC_VOLUME, 2u },
        { OUT_FLASH_PAGE, 1u },     /* its caller takes one length only */
    };
    unsigned i, len;
    start();
    usb_is_ss = 1u;
    for (i = 0; i < sizeof k / sizeof k[0]; i++) {
        for (len = 0; len < k[i].min; len++) CHECK(!receive(k[i].out, len));
        CHECK(receive(k[i].out, k[i].min) && receive(k[i].out, k[i].min + 1u));
        CHECK(receive(k[i].out, 0x0100u) && receive(k[i].out, 0xFF00u));    /* the high byte counts too */
    }
    /* what hosts send: HID 8 or 9 (with the report ID), probe and commit 26 (UVC 1.0), 34 (1.1) or 48 (1.5) */
    CHECK(receive(OUT_HID_SET, 9u) && receive(OUT_UVC_PROBE, 34u) && receive(OUT_UVC_COMMIT, 48u));
    /* the transfer is a whole packet whatever the length */
    CHECK(receive(OUT_HID_SET, 8u) && data_trb_len == 512u);
    usb_is_ss = 0u;
    CHECK(receive(OUT_HID_SET, 8u) && data_trb_len == 64u && receive(OUT_FLASH_PAGE, 256u) && data_trb_len == 256u);
}
/* The same through the requests: each one that has a data stage from the host stalls below its length */
static void test_short_requests(void) {
    static const struct { uint8_t setup[6]; uint8_t out, min; } q[] = {
        { { 0x00, USB_REQ_SET_SEL, 0, 0, 0, 0 }, OUT_NONE, 1u },
        { { 0x21, HID_REQ_SET_REPORT, HID_REPORT_ID, 0x03, USB_IF_HID, 0 }, OUT_HID_SET, 8u },
        { { 0x21, UVC_SET_CUR, 0, UVC_VS_PROBE_CONTROL, USB_IF_UVC_VS, 0 }, OUT_UVC_PROBE, 26u },
        { { 0x21, UVC_SET_CUR, 0, UVC_VS_COMMIT_CONTROL, USB_IF_UVC_VS, 0 }, OUT_UVC_COMMIT, 26u },
        { { 0x21, UVC_SET_CUR, 0, 0x02, USB_IF_UVC_VC, UVC_PU_UNIT_ID }, OUT_UVC_PU, 2u },
        { { 0x21, UVC_SET_CUR, 0, UAC_FU_MUTE_CONTROL, USB_IF_UAC_AC, 2 }, OUT_UAC_MUTE, 1u },
        { { 0x21, UVC_SET_CUR, 0, UAC_FU_VOLUME_CONTROL, USB_IF_UAC_AC, 2 }, OUT_UAC_VOLUME, 2u },
        { { 0x22, UVC_SET_CUR, 0, 0x01, USB_EP_AUDIO_IN, 0 }, OUT_NONE, 1u },      /* the sample rate */
    };
    unsigned i;
    start();
    for (i = 0; i < sizeof q / sizeof q[0]; i++) {
        memcpy(ep0_setup, q[i].setup, 6);
        ep0_setup[6] = (uint8_t)(q[i].min - 1u); ep0_setup[7] = 0;
        stalls = data_trbs = 0;
        ep0_handle_setup();
        CHECK(stalls == 1u && data_trbs == 0u && ep0_state == EP0_SETUP && ep0_pending_out == OUT_NONE);
        ep0_setup[6] = q[i].min;
        ep0_handle_setup();
        CHECK(stalls == 1u && data_trbs == 1u && ep0_state == EP0_DATA_OUT && ep0_pending_out == q[i].out);
    }
    memset(ep0_setup, 0, sizeof ep0_setup);
    ep0_arm_setup();
}

/* Both requests reset the video endpoint on the host's side: the stream ends and the endpoint starts from scratch.
 * The other interfaces leave the video alone */
static void test_video_ep_reset(void) {
    static const struct { uint8_t setup[8]; uint8_t resets; } q[] = {
        { { 0x02, USB_REQ_CLEAR_FEATURE, 0, 0, USB_EP_VIDEO_IN, 0 }, 1u },
        { { 0x01, USB_REQ_SET_INTERFACE, 0, 0, USB_IF_UVC_VS, 0 }, 1u },
        { { 0x01, USB_REQ_SET_INTERFACE, 0, 0, USB_IF_UVC_VC, 0 }, 0u },
        { { 0x01, USB_REQ_SET_INTERFACE, 0, 0, USB_IF_UAC_AS, 0 }, 0u },
        { { 0x01, USB_REQ_SET_INTERFACE, 0, 0, USB_IF_HID, 0 }, 0u },
    };
    /* Alternate settings and interfaces that don't exist are refused, and touch nothing */
    static const uint8_t bad[][8] = {
        { 0x01, USB_REQ_SET_INTERFACE, 1, 0, USB_IF_UVC_VS, 0 },
        { 0x01, USB_REQ_SET_INTERFACE, 0, 1, USB_IF_UVC_VS, 0 },
        { 0x01, USB_REQ_SET_INTERFACE, 1, 0, USB_IF_UVC_VC, 0 },
        { 0x01, USB_REQ_SET_INTERFACE, 2, 0, USB_IF_UAC_AS, 0 },
        { 0x01, USB_REQ_SET_INTERFACE, 0, 0, USB_IF_HID + 1u, 0 },
        { 0x01, USB_REQ_SET_INTERFACE, 0, 0, USB_IF_UVC_VS, 1 },
    };
    unsigned i;
    start();
    for (i = 0; i < sizeof q / sizeof q[0]; i++) {
        memcpy(ep0_setup, q[i].setup, 8);
        stalls = 0;
        video_stops = video_clears = 0;
        ep0_handle_setup();
        CHECK(stalls == 0u && video_stops == q[i].resets && video_clears == q[i].resets);
        ep0_arm_setup();
    }
    for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        memcpy(ep0_setup, bad[i], 8);
        stalls = 0;
        video_stops = video_clears = 0;
        ep0_handle_setup();
        CHECK(stalls == 1u && !video_stops && !video_clears && audio_alt == 0u);
        ep0_arm_setup();
    }
    memset(ep0_setup, 0, sizeof ep0_setup);
    ep0_arm_setup();
}

/* A bus reset in the middle of a control transfer: the stage that runs is ended (none does while the host has not
 * asked for the status stage yet), then the stall, then the next SETUP. Nothing of it while only a SETUP waits */
static void test_reset_in_control(void) {
    static const struct { uint8_t state, armed, ends; } t[] = {
        { EP0_SETUP, 1, 0 }, { EP0_SETUP, 0, 0 }, { EP0_DATA_IN, 0, 1 }, { EP0_DATA_OUT, 0, 1 },
        { EP0_STATUS2_IN_WAIT, 0, 0 }, { EP0_STATUS3_OUT_WAIT, 0, 0 }, { EP0_STATUS3_IN_WAIT, 0, 0 },
        { EP0_STATUS_ACTIVE, 0, 1 }, { EP0_HELD, 0, 0 } };
    unsigned i;
    for (i = 0; i < sizeof t / sizeof t[0]; i++) {
        start();
        ep0_state = t[i].state; ep0_setup_armed = t[i].armed; ep0_ends = stalls = 0;
        push(1u | (DWC3_DEVT_USBRST << 8));
        usb_hid_poll();
        CHECK(ep0_ends == t[i].ends && stalls == (t[i].state != EP0_SETUP) && ep0_state == EP0_SETUP && ep0_setup_armed);
    }
}

/* 2560x1440 at 50 and 60 fps: HID requests with a data stage are answered 16 ms apart, all others at once */
static uint8_t full_rate;
uint8_t video_is_full_rate(void) { return full_rate; }
static uint16_t uframe;
uint16_t dwc3_uframe(void) { return uframe; }
static void request(uint8_t type, uint8_t req, uint8_t len) {
    memset(ep0_setup, 0, sizeof ep0_setup);
    ep0_setup[0] = type; ep0_setup[1] = req; ep0_setup[2] = 1; ep0_setup[3] = 3; ep0_setup[4] = USB_IF_HID; ep0_setup[6] = len;
}
static void test_spacing(void) {
    const uint8_t set = USB_RT_TYPE_CLASS | 1u;     /* to the interface */
    start();
    hid_cmd[0] = 0xA1u;
    full_rate = 1; uframe = 0x3FF0u; ep0_last = 0x3000u;
    request(set, HID_REQ_SET_REPORT, 8);
    CHECK(!ep0_hold() && ep0_last == 0x3FF0u);      /* the first one at once */
    uframe = 0x0010u;                               /* 32 later: the time wraps */
    CHECK(ep0_hold());
    request(set, HID_REQ_SET_IDLE, 0);    CHECK(!ep0_hold());
    request(1u, USB_REQ_GET_STATUS, 2);   CHECK(!ep0_hold());
    request(set, HID_REQ_SET_REPORT, 8);
    hid_cmd[0] = HID_OP_FLASH_READ; CHECK(!ep0_hold());
    hid_cmd[0] = 0xA1u;                             CHECK(ep0_hold());
    ep0_setup[4] = USB_IF_UVC_VC;                   CHECK(!ep0_hold());     /* picture controls: at once */
    ep0_setup[4] = USB_IF_HID;
    full_rate = 0; CHECK(!ep0_hold()); full_rate = 1;
    streaming = 0; CHECK(!ep0_hold()); streaming = 1;
    ep0_last = 0x3FF0u;
    /* held: the poll answers it when its time has come */
    ep0_state = EP0_HELD; ep0_setup_armed = 0; data_trbs = 0;
    uframe = 0x006Fu; usb_hid_poll();     CHECK(ep0_state == EP0_HELD && !data_trbs);
    uframe = 0x0070u; usb_hid_poll();     CHECK(ep0_state == EP0_DATA_OUT && data_trbs == 1u && ep0_last == 0x0070u);
    /* or at once when the stream ends */
    ep0_state = EP0_HELD; data_trbs = 0;
    usb_hid_poll();                       CHECK(ep0_state == EP0_HELD);
    streaming = 0; usb_hid_poll();        CHECK(ep0_state == EP0_DATA_OUT && data_trbs == 1u);
    full_rate = 0;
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
    test_cpu_reset();
    test_reload();
    test_status_latency();
    test_status_clocks();
    test_status_layout();
    test_config_keys();
    test_short_data();
    test_short_requests();
    test_video_ep_reset();
    test_reset_in_control();
    test_spacing();
    printf("usb_hid event queue, blank, reload, status, settings keys, short data, video endpoint reset, bus reset, request spacing: ok\n");
    return 0;
}
