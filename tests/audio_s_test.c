/* SPDX-License-Identifier: MIT */
/* Runs the MS2130S parts of src/audio.c and src/audio_clock.c against simulated registers. The register values are
 * those that gave a healthy receiver FIFO on the test card (docs/MS2130S.md). */
#define TEST_SFRS
#include "test_common.h"


static uint8_t regs[0x10000];
static uint8_t *simreg(unsigned addr);
#define XREG(addr) (*simreg(addr))
#define XREG16(addr) (*(uint16_t *)(void *)simreg(addr))
static uint8_t rec[64];
#include "../src/watchdog.h"
#undef wd_rec
#define wd_rec rec
#include "../src/hw.c"
#include "../src/audio.c"
#include "../src/audio_clock.c"

static uint32_t cts, n, clk = 11093, fill = 0x100;
static int fifo_reset, resets, ring, kicks, stops, active, ending, clearstalls;
static uint8_t alt;

static uint8_t *simreg(unsigned addr) {
    CHECK(addr >= 0xD280 && addr < 0x10000);
    CHECK(addr < 0xF0A0 || addr > 0xF0A5);            /* MS2130 only */
    CHECK(addr < 0xF841 || addr > 0xF847);
    CHECK(addr < 0xF100 || addr > 0xF1FF);
    return &regs[addr];
}
uint32_t dwc_hdmi_read32(uint16_t a) {
    return a == HDMI_PDEC_ACR_CTS ? cts : a == HDMI_PDEC_ACR_N ? n : a == HDMI_CKM_RESULT ? 0x30000u | clk
         : a == HDMI_AUD_FIFO_FILL ? fill : 0;
}
void dwc_hdmi_mod32(uint16_t a, uint32_t mask, uint32_t v) {
    if (a != HDMI_AUD_FIFO_CTRL) return;
    CHECK(mask == 1);
    if (!v) {                                          /* released with the clock running */
        CHECK(fifo_reset && !(regs[0xFC00] & 7) && (regs[0xFC01] & 2) && regs[0xFC10] == 1 && (regs[0xF063] & 0x14) == 0x14);
        resets++;
    }
    fifo_reset = (int)v;
}
void delay_ms_approx(uint8_t ms) { (void)ms; }
uint8_t usb_hid_audio_alt(void) { return alt; }
static uint32_t uframes;
uint16_t dwc3_uframe(void) { return (uint16_t)(uframes++ & 0x3FFF); }
static uint32_t lo = 0xFFFF, hi;
static uint32_t sample; static int sample_writes;
uint32_t dwc3_mem_read32(uint16_t a) { CHECK(a == 0xE840); return sample; }
void dwc3_mem_write32(uint16_t a, uint32_t v) {
    if (a == 0xE840 && active) { CHECK((v ^ sample) == 1); sample = v; sample_writes++; return; }
    CHECK(v == 0); if (a < lo) lo = a; if (a + 3u > hi) hi = a + 3u; }
void dwc3_ep_cmd0(uint8_t ep, uint8_t cmd) { CHECK(ep == 5 && cmd == DWC3_DEPCMD_CLEARSTALL && !ending); clearstalls++; }
void dwc3_ep_isoch_in_prepare_hw_ring(void) { CHECK(regs[0xF700] == 0); ring++; }
void dwc3_ep_isoch_in_kick_hw_ring(uint16_t uf) { (void)uf; CHECK(regs[0xF700] == 5); kicks++; active = 1; }
void dwc3_ep_isoch_in_stop(void) { CHECK(regs[0xF700] == 0); if (active) { stops++; ending = 1; } active = 0; }
uint8_t dwc3_ep_isoch_in_is_active(void) { return (uint8_t)active; }
static int early;
uint8_t dwc3_ep_isoch_in_before_start(uint16_t uf) { (void)uf; return (uint8_t)(active && early); }
uint8_t dwc3_ep_isoch_in_is_ending(void) { return (uint8_t)ending; }
void dwc3_ep_isoch_in_force_end_done(void) { ending = 0; }
void dwc3_ep_isoch_in_on_xfer_complete(void) { active = 0; }

static unsigned r16(unsigned a) { return regs[a] | regs[a + 1] << 8; }

int main(void) {
    rec[2] = 9;                                        /* random SRAM at power-up */
    regs[0xF062] = 0x10; regs[0xFC01] = 0x40; regs[0xF0B0] = 0xF4; regs[0xF063] = 0x08;
    audio_init();
    CHECK(lo == 0xE800 && hi == 0xECC7);              /* the start of both halves, all that is sent; not the EP0 overflow */
    CHECK(regs[0xF0B0] == 1 && regs[0xF0B1] == 0xF1 && !memcmp(&regs[0xF0B2], "\x0f\0\xff\x1f\xdf", 5) && regs[0xF0B8] == 0x1F);
    CHECK(regs[0xF061] == 0x60 && regs[0xF00D] == 4 && regs[0xD28E] == 2 && regs[0xD2A2] == 8 && regs[0xD2A4] == 9 && regs[0xD2A6] == 9);
    CHECK(!memcmp(&regs[0xF084], "\x40\x71\2", 3) && !memcmp(&regs[0xF025], "\x40\x71\2", 3));
    for (uint8_t i = 0; i < 2u * ACLK_CNT; i++) {     /* the servo moves the clock of the 3.5 mm output along */
        aclk_set(i % ACLK_CNT);
        CHECK(regs[0xF084] == aclk_n[i % ACLK_CNT]);
        CHECK((regs[0xF085] | regs[0xF086] << 8) == aclk_m[i % ACLK_CNT]);   /* also where bits 9:8 aren't written */
#ifdef BOARD_MS2131S
        CHECK(!memcmp(&regs[0xF084], &regs[0xF025], 3));
#else
        CHECK(!memcmp(&regs[0xF025], "\x40\x71\2", 3));
#endif
    }
    aclk_set(ACLK_NOM); aclk_adv = 0;
    CHECK(TR0 && ET0 && EA && regs[0xF051] == 1 && rec[0] == 0xA5 && rec[1] == 0x5A && rec[2] == 0);
    rec[2] = WD_MAX_RESTARTS; EA = 0; audio_init(); CHECK(!EA);
    rec[2] = 0; audio_init(); CHECK(EA); lo = 0xE800;

    /* Locked before any audio packet, then the source starts 48 kHz */
    audio_on_hdmi_lock();
    CHECK(aud_dbg_clk == 0 && resets == 1 && regs[0xFC05] == 6);
    cts = 65000; n = 6144;
    CHECK(audio_poll_rate() == 0 && resets == 2 && aud_dbg_clk == 0x81);
    CHECK(regs[0xFC00] == 0x60 && regs[0xFC08] == 0 && regs[0xFC03] == 0x20 && regs[0xFC05] == 6 && !(regs[0xF062] & 0x10));
    CHECK(!(regs[0xFC01] & 0x40) && (regs[0xF063] & 8) && (regs[0xFC3B] & 1));
    for (int i = 0; i < 20; i++) CHECK(audio_poll_rate() == 0);
    CHECK(resets == 2 && audio_get_rate() == 48000);  /* a steady source is left alone */
    n = 6272; cts = 72222; CHECK(audio_poll_rate() == 0 && resets == 2 && audio_get_rate() == 44100);
    n = 4096; cts = 65000; CHECK(audio_poll_rate() == 0 && resets == 2 && audio_get_rate() == 32000);
    n = 12288; CHECK(audio_poll_rate() == 0 && resets == 3 && aud_dbg_clk == 0x41 && regs[0xFC08] == 128 && (regs[0xFC00] & 0xF0) == 0x30 && regs[0xFC05] == 5);
    n = 6144; audio_poll_rate(); CHECK(aud_dbg_clk == 0x81);
    fill = 0x1F8; resets = 0; audio_poll_rate(); CHECK(resets == 1); fill = 0x100;   /* overflowed */
    /* Samples arrive but the FIFO stays empty: ask for a restart after 5 polls */
    fill = 0; regs[HDMI_PDEC_AUD_STS] = 0x81; regs[HDMI_AUD_FIFO_STS] = 0x1D;
    for (int i = 0; i < 4; i++) CHECK(audio_poll_rate() == 0);
    CHECK(audio_poll_rate() == 1 && aud_dbg_recovers == 1);
    fill = 0x100; regs[HDMI_AUD_FIFO_STS] = 6;

    /* USB stream */
    alt = 1; audio_watchdog_poll(); CHECK(clearstalls == 1);
    audio_on_xfer_not_ready(100);
    CHECK(audio_is_streaming() && ring == 1 && kicks == 1 && regs[0xF0B0] == 9 && !(regs[0xF0B1] & 2));
    CHECK(r16(0xF702) == 0xE800 && r16(0xF704) == 0x0800 && r16(0xF706) == 192 && r16(0xF708) == 0xF860 && r16(0xF70C) == 0xFA00);
    audio_on_hdmi_lock();                              /* a mode change restarts the ring */
    CHECK(!audio_is_streaming() && stops == 1);
    audio_on_xfer_not_ready(200); CHECK(kicks == 1);   /* not while the old transfer is ending */
    for (int i = 0; i < 5; i++) audio_watchdog_poll();
    CHECK(aud_dbg_end_timeouts == 1 && clearstalls == 2);
    audio_on_xfer_not_ready(300); CHECK(kicks == 2);

    /* Moving sound: hands off. Silence that is still being sent: the changed bit is overwritten. */
    for (int i = 0; i < 20; i++) { sample = 1000 + (uint32_t)i; audio_stall_poll(); }
    CHECK(!sample_writes);
    for (int i = 0; i < 100; i++) { sample = 0; audio_stall_poll(); }
    CHECK(sample_writes > 10 && stops == 1 && !aud_dbg_stalls && audio_is_streaming());
    /* Stands still: restarted at the third poll at the latest */
    sample = 777;
    for (int i = 0; i < 3; i++) audio_stall_poll();
    CHECK(stops == 2 && aud_dbg_stalls == 1 && !audio_is_streaming());
    ending = 0; audio_on_xfer_not_ready(400); CHECK(kicks == 3 && audio_is_streaming());
    /* The host's poll between the start command and the first microframe doesn't end the transfer, a later one does */
    early = 1; audio_on_xfer_not_ready(408); CHECK(stops == 2 && audio_is_streaming());
    early = 0; audio_on_xfer_not_ready(424); CHECK(stops == 3 && !audio_is_streaming());
    ending = 0; audio_on_xfer_not_ready(432); CHECK(kicks == 4 && audio_is_streaming());

    /* Volume and mute: 0xD2A3 attenuates, 0 = full level, FF = silent */
    CHECK(regs[0xD2A3] == 0);
    audio_set_mute(1); CHECK(audio_get_gain() == 0 && regs[0xD2A3] == 0xFF);
    audio_set_volume(-6 * 256); CHECK(regs[0xD2A3] == 0xFF);
    audio_set_mute(0); CHECK(regs[0xD2A3] == 127 && audio_get_volume() == -6 * 256);
    audio_set_volume(0); CHECK(regs[0xD2A3] == 0);
    /* blank --mute, apart from the host's mute */
    audio_set_blank_mute(2); CHECK(audio_get_gain() == 0 && regs[0xD2A3] == 0xFF && !audio_get_mute());
    audio_set_mute(1); audio_set_blank_mute(0); CHECK(regs[0xD2A3] == 0xFF);
    audio_set_mute(0); CHECK(regs[0xD2A3] == 0);
    for (int m = 0; m < 6; m++) {   /* MS2131S: the mix with the mic and line-in is muted too, the format bits stay */
        audio_set_mute(m & 1); audio_set_blank_mute((uint8_t)(m >> 1));
#ifdef BOARD_MS2131S
        CHECK(regs[0xF0B0] == (m ? 0x0D : 0x09));
        CHECK(regs[0xD2A3] == (m == 0 || m == 2 ? 0 : 0xFF));     /* m = 2: the capture alone, the 3.5 mm output goes on */
#else
        CHECK(regs[0xF0B0] == 0x09 && regs[0xD2A3] == (m ? 0xFF : 0));
#endif
    }
    audio_set_mute(0); audio_set_blank_mute(0); CHECK(regs[0xF0B0] == 0x09 && regs[0xD2A3] == 0);
    /* Clock correction: over many intervals the exact sum, for every divider */
    for (aclk_cur = 0; aclk_cur < ACLK_CNT; aclk_cur++) {
        long long ticks = 0, ufs = 0, dev = 0;
        /* 625 N / (64 M) - 1, x 2^24 */
        CHECK(llabs((625LL * aclk_n[aclk_cur] - 64LL * aclk_m[aclk_cur]) * (1 << 24) / (64LL * aclk_m[aclk_cur]) - aclk_q[aclk_cur]) <= 1);
        aclk_restart();
        for (int i = 0; i < 20000; i++) {
            aclk_dt = (i % 1000 == 999) ? 4200u : 210u + (unsigned)(i * 7919) % 11u;   /* longest accepted: 2 s */
            ticks += aclk_dt;
            aclk_duf = (uint16_t)(ticks * ACLK_PER / 3000 - ufs);
            ufs += aclk_duf;
            aclk_dev = (int32_t)aclk_dt * aclk_q[aclk_cur];
            dev += aclk_dev;
            CHECK(aclk_integrate() == 1u);
            aclk_filter();
            /* 8000 = 1 sample */
            CHECK(llabs((ticks * ACLK_PER - ufs * 3000) * 16 + (dev * ACLK_PER >> 20) - aclk_dbg_err) <= 4);
        }
        aclk_dt = 210u; aclk_duf = 1000u;                   /* the USB clock stood still or wrapped */
        CHECK(aclk_integrate() == 0u);
    }
    aclk_cur = ACLK_NOM;
    puts("MS2130S audio tests passed");
    return 0;
}
