/* SPDX-License-Identifier: MIT */
/* Host test for the MS2130's and MS2131's watch on a running input in src/hdmirx.c: black at the first sign of
 * another mode, never with a steady one, and back again, also through hdmirx_poll() and with what src/video.c then
 * shows. Only what these tests reach has a stand-in (LINK_REACHED in the Makefile).
 * tests/hdmirx_s_test.c runs the whole receiver code of the S boards */
#define TEST_SFRS
#define TEST_REG_ARRAY
#include "test_common.h"
#include "../src/ms2130_regs.h"
#include "../src/hdmirx.c"
/* Its 10 Hz work is not looked at here */
#define video_watchdog_poll watchdog_of_video_c
#define video_stats_poll    stats_of_video_c
#include "../src/video.c"
#include "../src/video_common.c"
#undef video_watchdog_poll
#undef video_stats_poll
uint8_t vid_dbg_pwr_gated;                     /* 0: the pipeline runs */
void video_watchdog_poll(void) {}
void video_stats_poll(void) {}

static void put32(uint16_t a, uint32_t v) { int i; for (i = 0; i < 4; i++) xreg[a + i] = (uint8_t)(v >> (8 * i)); }
/* The neighbours */
static uint16_t uframe;
uint16_t dwc3_uframe(void) { return uframe; }
void usb_hid_poll(void) {}
static uint8_t streaming;
uint8_t uvc_is_streaming(void) { return streaming; }
uint8_t audio_is_streaming(void) { return 0; }
void video_genlock_poll(void) {}
void audio_watchdog_poll(void) {}
uint8_t usb_hid_is_configured(void) { return 1; }
static unsigned trial_ticks;
void restart_usb_tick(uint8_t configured) { CHECK(configured == 1); trial_ticks++; }
uint8_t audio_poll_rate(void) { return 0; }
void audio_on_hdmi_lock(void) {}
uint8_t settings_get(uint8_t field) { (void)field; return 0xFFu; }
uint8_t hdmitx_has_monitor(void) { return 0; }
void hdmitx_tick(void) {}
void codec_tick(void) {}
static unsigned resized, changed;
void video_input_resized(void) { resized++; }
void uvc_on_input_changed(void) { changed++; }
void video_update_framerate(void) {}
uint8_t gl_avi_event(void) { return 1; }       /* InfoFrames keep coming */
uint32_t u32_abs_diff(uint32_t a, uint32_t b) { return a > b ? a - b : b - a; }
/* The capture shows black: the pattern generator is on with code 0 */
static uint8_t is_black(void) { return xreg[REG_PAT_EN] == 1u && xreg[REG_PAT_SEL] == 0u; }

/* A steady 1080p60 RGB input that is set up */
static void steady(void) {
    memset(xreg, 0, sizeof xreg);
    put32(HDMI_MD_STS, 0x7F07u); put32(HDMI_MD_HACT_PX, 1920u); put32(HDMI_MD_VAL, 1080u);
    put32(HDMI_PDEC_AVI_HB, 0x0D02u); put32(HDMI_PDEC_AVI_PB, 0x40000u);
    put32(HDMI_CKM_RESULT, 0x30000u | 25344u); put32(HDMI_PDEC_GCP, 1u);
    hdmi_locked = 1u; hdmi_last_w = hdmi_raw_w = 1920u; hdmi_last_h = 1080u; hdmi_last_cs = HDMI_CS_RGB; hdmi_dc = 0u;
    hdmi_dvi_polls = hdmi_blank = hdmi_mute_polls = hdmi_dbg_watch_hits = hdmi_dbg_watch_why = 0u;
    hdmi_watch_left = WATCH_TRIES; hdmi_dbg_no_frames = 0u; hdmi_dbg_bad_size = 0u; hdmi_unlock_cnt = 0u;
    xreg[HDMI_SETUP_CTRL + 3u] = 0x0Fu; hdmi_lock_clk = 25344u; hdmi_last_band = hdmirx_clk_band(25344u); hdmi_ilace = 0u;
    xreg[REG_IN_ACTIVE_PX_H] = 7u;
    video_streaming = 1; pattern = blank_colour = 0u; resized = changed = 0;
    video_blank(0u);
}
/* Every part of the watch, twice: the reason it found, 0 = none */
static uint8_t look(void) {
    int i;
    for (i = 0; i < 10; i++) (void)hdmirx_watch();
    CHECK(is_black() == (hdmi_dbg_watch_hits != 0u) && hdmi_dbg_watch_hits <= 1u);
    return hdmi_dbg_watch_why;
}
static unsigned ticks(void) {                  /* polls until the picture is back */
    unsigned n = 0;
    while (is_black() && n < 100u) { hdmirx_blank_tick(); n++; }
    return n;
}

/* n passes of the main loop between two 10 Hz polls, and the poll itself */
static void passes(unsigned n) { while (n--) { hdmi_poll_div = 0u; hdmirx_poll(); } }
static void poll_10hz(void) {
    uframe = (uint16_t)(uframe + HDMI_POLL_UFRAMES);
    hdmi_poll_div = 63u;
    trial_ticks = 0;
    hdmirx_poll();
    CHECK(trial_ticks == 1);                   /* without it a new image never becomes bootable */
}

/* Through the main loop's hdmirx_poll() */
static void test_mode_change(void) {
    unsigned i;
    steady();
    for (i = 0; i < 20u; i++) { passes(60); poll_10hz(); }
    CHECK(!hdmi_dbg_watch_hits && !is_black() && !resized);
    put32(HDMI_MD_HACT_PX, 1280u); put32(HDMI_MD_VAL, 720u);
    passes(40);
    CHECK(is_black() && !resized);                         /* before the poll knows */
    poll_10hz(); CHECK(is_black() && resized == 1u);        /* set up now, the frame buffer still has the old one */
    passes(60); poll_10hz(); CHECK(is_black());
    passes(60); poll_10hz(); CHECK(!is_black());
    for (i = 0; i < 20u; i++) { passes(60); poll_10hz(); }
    CHECK(!is_black() && resized == 1u && hdmi_dbg_watch_hits == 1u);

    /* a size that isn't supported: black until OUT OF RANGE, without a flash in between */
    put32(HDMI_MD_HACT_PX, 5120u);
    passes(40);
    for (i = 0; !changed; i++) { CHECK(is_black() && i < 20u); poll_10hz(); if (!changed) { CHECK(is_black()); passes(60); } }

    /* no frames come any more: the registers are stale, and what is black stays so until they do */
    steady(); put32(HDMI_MD_VAL, 720u); passes(40); CHECK(is_black());
    hdmi_dbg_no_frames = 1u; passes(200); CHECK(is_black() && hdmi_dbg_watch_hits == 1u);
    hdmi_dbg_no_frames = 0u;
    for (i = 0; i < 4u; i++) { poll_10hz(); passes(60); }
    CHECK(!is_black());
}

/* The poll takes an input whose mode detector never sets all of its bits, or whose clock is unstable now and then: a
 * few short blanks at most, and it counts anew with the next mode */
static void test_not_black_for_good(void) {
    unsigned i, dark = 0;
    steady(); put32(HDMI_MD_STS, 0x6F07u);
    for (i = 0; i < 100u; i++) { passes(60); poll_10hz(); dark += is_black(); }
    CHECK(hdmi_dbg_watch_hits == WATCH_TRIES && dark <= 2u * WATCH_TRIES && !is_black());
    put32(HDMI_MD_VAL, 720u); passes(40);
    CHECK(is_black() && hdmi_dbg_watch_why == 2u);          /* another size still counts */
    for (i = 0; i < 100u; i++) { passes(60); poll_10hz(); }
    CHECK(!is_black() && hdmi_watch_left == 0u);
}

/* What the capture shows: the user's blank or test pattern goes before the black, which goes before the picture */
static void test_pattern_order(void) {
    steady();
    CHECK(xreg[REG_PAT_EN] == 0u);
    video_blank(1u); CHECK(is_black());
    video_set_pattern(4u); CHECK(xreg[REG_PAT_EN] == 1u && xreg[REG_PAT_SEL] == 3u);
    video_blank(0u); CHECK(xreg[REG_PAT_EN] == 1u && xreg[REG_PAT_SEL] == 3u);
    video_set_blank(2u); CHECK(xreg[REG_PAT_EN] == 1u && xreg[REG_PAT_SEL] == 4u);                       /* white */
    video_blank(1u); CHECK(xreg[REG_PAT_SEL] == 4u); video_set_blank(0u); CHECK(xreg[REG_PAT_SEL] == 3u);
    video_set_pattern(0u); CHECK(is_black());
    hdmi_locked = 0u; video_pattern_update(); CHECK(xreg[REG_PAT_EN] == 1u && xreg[REG_PAT_SEL] == 1u);  /* no signal */
}

int main(void) {
    steady(); CHECK(look() == 0u);
    put32(HDMI_PDEC_GCP, 0u); CHECK(look() == 0u);                     /* a source without General Control Packets */
    steady(); put32(HDMI_MD_STS, 0x7F06u); CHECK(look() == 1u && ticks() == 2u);
    steady(); put32(HDMI_MD_HACT_PX, 1280u); CHECK(look() == 2u && ticks() == 2u);
    steady(); put32(HDMI_MD_VAL, 1200u); CHECK(look() == 2u);
    steady(); put32(HDMI_PDEC_AVI_PB, 0x20u); CHECK(look() == 3u && ticks() == 1u);
    steady(); put32(HDMI_CKM_RESULT, 0x10000u | 25344u); CHECK(look() == 5u && ticks() == 2u);

    /* deep colour and interlaced: the detector's own numbers count, as in the poll */
    steady(); hdmi_dc = 2u; hdmi_raw_w = 2880u; put32(HDMI_MD_HACT_PX, 2880u); CHECK(look() == 0u);
    steady(); hdmi_last_h = 540u; put32(HDMI_MD_VAL, 540u); put32(HDMI_MD_STS, 0x7F0Fu); CHECK(look() == 0u);
    /* DVI: the registers still hold the InfoFrame of the HDMI source before it */
    steady(); hdmi_dvi_polls = HDMI_DVI_POLLS; put32(HDMI_PDEC_AVI_PB, 0x20u); CHECK(look() == 0u);

    /* AVMUTE: black while it lasts and a little longer, but not for ever */
    steady(); put32(HDMI_PDEC_GCP, 2u); CHECK(look() == 4u);
    hdmirx_blank_tick(); hdmirx_blank_tick(); CHECK(is_black());
    put32(HDMI_PDEC_GCP, 1u); CHECK(ticks() == MUTE_HOLD - 1u);
    steady(); put32(HDMI_PDEC_GCP, 2u); CHECK(look() == 4u && ticks() == MUTE_MAX);
    hdmi_dbg_watch_hits = 0u; hdmi_dbg_watch_why = 0u; CHECK(look() == 0u);

    /* nothing to hide: no lock, or no picture on its way */
    steady(); put32(HDMI_MD_VAL, 720u); hdmi_locked = 0u; CHECK(look() == 0u);
    steady(); put32(HDMI_MD_VAL, 720u); video_streaming = 0; CHECK(look() == 0u);
    test_mode_change();
    test_not_black_for_good();
    test_pattern_order();
    printf("hdmirx watch on a running input, mode changes, incomplete timing, what is shown: ok\n");
    return 0;
}
