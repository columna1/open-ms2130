/* SPDX-License-Identifier: MIT */
/* Host test for the video endpoint's event enables, the start of the audio transfer, the end of a control transfer and
 * the USB bus clock in src/dwc3.c: a simulated core that notes every endpoint command with its parameters, in order */
#define TEST_REG_ARRAY
#define TEST_SFRS
#include "test_common.h"

#define DWC3_TEST
#include "../src/ms2130_regs.h"

/* --- the simulated core: a command is the write of DEPCMD with CmdAct, after its three parameters --- */
static uint32_t core[0x1000];                  /* registers 0xC000..0xFFFF, one word each */
static struct { uint8_t ep, op; uint32_t cmd, p0, p1; } cmds[80];
static unsigned n_cmds;
static uint16_t uf_now;                        /* microframe the core is at */
#define DEPCMD_OF(a) (((a) & 0xFF0Fu) == 0xC80Cu)
#define DEPCMD_CMDACT_BIT (1uL << 10)

uint32_t dwc3_reg_read(uint16_t addr) { return core[(addr - 0xC000u) >> 2]; }
void dwc3_reg_write(uint16_t addr, uint32_t val) {
    CHECK(addr >= 0xC000u && !(addr & 3u));
    core[(addr - 0xC000u) >> 2] = val;
    if (!DEPCMD_OF(addr) || !(val & DEPCMD_CMDACT_BIT)) return;
    CHECK(n_cmds < 80u);
    cmds[n_cmds].ep = (uint8_t)((addr - 0xC80Cu) >> 4);
    cmds[n_cmds].op = (uint8_t)(val & 0x0Fu);
    cmds[n_cmds].cmd = val;
    cmds[n_cmds].p0 = core[(addr - 4u - 0xC000u) >> 2];
    cmds[n_cmds].p1 = core[(addr - 8u - 0xC000u) >> 2];
    n_cmds++;
    /* done at once, and a started transfer gets resource index 5 (bits 22:16). The start of an isochronous one
     * fails with status 2 (bits 15:12, bus expiry) if its microframe (bits 31:16) is not after the time now */
    core[(addr - 0xC000u) >> 2] = (val & 0x0FuL) != 6u ? 0uL
        : cmds[n_cmds - 1u].ep == 5u && (int16_t)((uint16_t)(val >> 16) - uf_now) <= 0 ? 2uL << 12 : 5uL << 16;
}
uint32_t dwc3_mem_read32(uint16_t addr) { (void)addr; return 0; }
void dwc3_mem_write32(uint16_t addr, uint32_t val) { (void)addr; (void)val; }

/* --- stand-ins for the neighbours --- */
static unsigned clock_steps, clock_jumps;
static uint8_t clock_was;
void delay_10us(uint8_t n) {                   /* dwc3_bus_clock() waits after every step of PLL1 */
    uint8_t now = xreg[0xD113];
    (void)n;
    clock_steps++;
    if (now != (uint8_t)(clock_was + 1u) && now != (uint8_t)(clock_was - 1u)) clock_jumps++;
    clock_was = now;
}
void pll_start(uint16_t base, uint8_t bit, uint8_t gate, const uint8_t *cfg) { (void)base; (void)bit; (void)gate; (void)cfg; }
uint8_t settings_get(uint8_t field) { (void)field; return 0xFF; }
static uint8_t fast_fill, handovers, handover_rsc;     /* 2560x1440 at 60 fps?; is the early handover on? */
uint8_t video_is_fast_fill(void) { return fast_fill; }
void handover_start(uint8_t rsc, uint8_t fast) { handovers = 1u + fast; handover_rsc = rsc; }
void handover_stop(void) { handovers = 0; }
void handover_isr(void) {}

#include "../src/dwc3.c"

static unsigned gone_ms;                       /* how long the card was off the bus */
void delay_ms(uint8_t ms) { if (!(core[(DWC3_DCTL - 0xC000u) >> 2] & DWC3_DCTL_RUN_STOP)) gone_ms += ms; }

/* DEPCFG as the DWC3 databook has it. Parameter 1: bit 8 XferCompleteEn, bit 10 XferNotReadyEn, bit 13
 * EPCmdCmpltEn, bits 29:25 the USB endpoint number and direction (0x83 = number 3, IN = 7).
 * Parameter 0: bits 31:30 the action, 2 = modify (keep the data sequence of the endpoint) */
#define EV_COMPLETE   (1uL << 8)
#define EV_NOT_READY  (1uL << 10)
#define EV_CMD_DONE   (1uL << 13)
#define OP_DEPCFG     1u
#define OP_CLEARSTALL 5u
#define OP_START      6u
#define OP_END        8u
#define VIDEO_EP      7u

/* The n-th command since the last forget() */
static void forget(void) { n_cmds = 0; }
static uint16_t enables(unsigned n) {
    CHECK(n < n_cmds && cmds[n].ep == VIDEO_EP && cmds[n].op == OP_DEPCFG);
    CHECK((cmds[n].p1 >> 25) == VIDEO_EP);
    return (uint16_t)cmds[n].p1;
}

/* XferNotReady says that the host waits for data, which starts a stream. While the packetizer feeds the endpoint
 * it comes for nearly every payload (~6000 per second at 2560x1440) and fills the 64-entry event buffer: it is
 * on while the endpoint is idle and off while a transfer runs, and only ever changed between transfers */
static void test_video_endpoint_events(void) {
    uint32_t p0;
    forget();
    dwc3_ep_bulk_in_cfg(1024u, 15u);                        /* SET_CONFIGURATION at SuperSpeed */
    CHECK(enables(0) == (EV_COMPLETE | EV_NOT_READY | EV_CMD_DONE));
    p0 = cmds[0].p0;
    CHECK((p0 >> 30) == 0u && ((p0 >> 3) & 0x7FFu) == 1024u && ((p0 >> 22) & 0x0Fu) == 15u);

    /* the stream starts: the event goes off before the transfer starts, nothing else of the endpoint changes */
    forget();
    dwc3_ep_bulk_in_kick_hw_ring();
    CHECK(n_cmds == 2u && cmds[1].ep == VIDEO_EP && cmds[1].op == OP_START);
    CHECK(enables(0) == (EV_COMPLETE | EV_CMD_DONE));
    CHECK((cmds[0].p0 >> 30) == 2u && (cmds[0].p0 & 0x3FFFFFFFuL) == p0);

    /* while it runs, and while it ends, the enables stay as they are */
    forget();
    dwc3_ep_bulk_in_kick_hw_ring();
    CHECK(n_cmds == 0u);
    dwc3_ep_bulk_in_stop();
    CHECK(n_cmds == 1u && cmds[0].op == OP_END && ((cmds[0].cmd >> 16) & 0x7Fu) == 5u);
    CHECK(dwc3_ep_bulk_in_is_ending());
    dwc3_ep_bulk_in_kick_hw_ring();
    dwc3_ep_bulk_in_clear_halt();                           /* the host's CLEAR_FEATURE: waits for the end */
    CHECK(n_cmds == 1u);

    /* the end is through: the event is back on, and only then the stall is cleared (that is what makes the
     * core say again that the host waits) */
    forget();
    dwc3_ep_bulk_in_on_cmd_complete();
    CHECK(n_cmds == 2u && cmds[1].ep == VIDEO_EP && cmds[1].op == OP_CLEARSTALL);
    CHECK(enables(0) == (EV_COMPLETE | EV_NOT_READY | EV_CMD_DONE));
    CHECK((cmds[0].p0 >> 30) == 2u && (cmds[0].p0 & 0x3FFFFFFFuL) == p0);
    CHECK(!dwc3_ep_bulk_in_is_ending());

    /* a command completion without an end (the clear stall's own) changes nothing */
    forget();
    dwc3_ep_bulk_in_on_cmd_complete();
    CHECK(n_cmds == 0u);

    /* and the next stream switches it off again */
    dwc3_ep_bulk_in_kick_hw_ring();
    CHECK(n_cmds == 2u && enables(0) == (EV_COMPLETE | EV_CMD_DONE) && cmds[1].op == OP_START);
    CHECK(cmds[1].p1 == DWC3_DMA_BULK_TRB);                  /* every stream starts at the first half's TRB */
}

/* Before a restart through the ROM: off the bus, and long enough that the host has given the link up */
static void test_leave(void) {
    core[(DWC3_DCTL - 0xC000u) >> 2] = DWC3_DCTL_RUN_STOP;
    gone_ms = 0;
    dwc3_leave();
    CHECK(!(core[(DWC3_DCTL - 0xC000u) >> 2] & DWC3_DCTL_RUN_STOP) && gone_ms >= 1000u);
}

/* PLL1: 24 MHz / 3 x N / 3 with N = 2 x 0xD113 + 2 (0xD112 = 1), so MHz = 16 x (0xD113 + 1) / 3:
 * 0x2E = 250.7 MHz, 0x3B = 320.0 MHz, 0x39 = 309.3 MHz (2560x1440 at 60 fps). Moved one step (5.3 MHz) at a
 * time, with a wait after each, between any two of the three levels */
#define N_250 0x2Eu
#define N_320 0x3Bu
#define N_309 0x39u
static void test_bus_clock(void) {
    static const uint8_t n[3] = { N_250, N_320, N_309 };
    static const uint8_t walk[] = { 0, 1, 1, 0, 2, 2, 1, 2, 0 };
    unsigned i, steps = 0;
    uint8_t at = N_250;
    xreg[0xD113] = clock_was = N_250;                       /* as pll_start() leaves it */
    clock_steps = clock_jumps = 0;
    for (i = 0; i < sizeof walk; i++) {
        uint8_t to = n[walk[i]];
        dwc3_bus_clock(walk[i]);
        steps += to > at ? to - at : at - to;
        at = to;
        CHECK(xreg[0xD113] == to && clock_steps == steps && !clock_jumps);
    }
    CHECK(steps == 13u + 13u + 11u + 2u + 2u + 11u);
    /* the numbers themselves: 16 x (n + 1) / 3 MHz */
    CHECK(16u * (N_250 + 1u) / 3u == 250u && 16u * (N_320 + 1u) / 3u == 320u && 16u * (N_309 + 1u) / 3u == 309u);
}

/* The audio transfer starts at a 1 ms boundary after the event's microframe. The event may have waited: then the
 * core refuses microframes that are over, and the next ones are tried, up to 64 ms */
#define FIRST_UF() ((uint16_t)(cmds[n_cmds - 1u].cmd >> 16))
static void test_audio_start(void) {
    static const uint16_t late[] = { 0u, 7u, 16u, 80u, 400u };
    unsigned i;
    for (i = 0; i < sizeof late / sizeof late[0]; i++) {
        uint16_t ev = (uint16_t)(0xFF00u + i * 100u);       /* wraps on the way */
        uf_now = (uint16_t)(ev + late[i]);
        forget();
        dwc3_ep_isoch_in_kick_hw_ring(ev);
        CHECK(dwc3_ep_isoch_in_is_active() && n_cmds && cmds[n_cmds - 1u].op == OP_START);
        CHECK(!(FIRST_UF() & 7u) && (uint16_t)(FIRST_UF() - uf_now - 1u) < 16u);
        /* the host's polls until then are no starved stream, later ones are */
        CHECK(dwc3_ep_isoch_in_before_start(uf_now) && dwc3_ep_isoch_in_before_start((uint16_t)(FIRST_UF() - 1u)));
        CHECK(!dwc3_ep_isoch_in_before_start(FIRST_UF()) && !dwc3_ep_isoch_in_before_start((uint16_t)(FIRST_UF() + 800u)));
        dwc3_ep_isoch_in_stop();
        CHECK(!dwc3_ep_isoch_in_before_start(uf_now));
        dwc3_ep_isoch_in_on_cmd_complete();
    }
    /* too old: no transfer, and the caller waits for the next event */
    uf_now = 2000u;
    forget();
    dwc3_ep_isoch_in_kick_hw_ring(1000u);
    CHECK(!dwc3_ep_isoch_in_is_active() && n_cmds == 64u);
}

/* A bus reset in the middle of a control transfer: the transfer that was started last ends, with its own
 * resource index, and nobody waits for an event of it */
static void ends_ep0(uint8_t ep) {
    forget();
    dwc3_ep0_stop();
    CHECK(n_cmds == 1u && cmds[0].ep == ep && cmds[0].op == OP_END && ((cmds[0].cmd >> 16) & 0x7Fu) == 5u);
    CHECK((cmds[0].cmd & DWC3_DEPCMD_FORCERM) && !(cmds[0].cmd & DWC3_DEPCMD_CMDIOC));
}
static void test_ep0_end(void) {
    dwc3_ep0_start_trb(0, DWC3_DMA_EP0_DATA, 512u, DWC3_TRBCTL_CONTROL_DATA);
    ends_ep0(0);
    dwc3_ep0_start_trb(1, DWC3_DMA_EP0_DATA, 18u, DWC3_TRBCTL_CONTROL_DATA);
    ends_ep0(1);
    dwc3_ep0_start_trb(0, DWC3_DMA_EP0_DATA, 0u, DWC3_TRBCTL_CONTROL_STATUS3);
    ends_ep0(0);
    dwc3_ep0_start_data_in_chained(100u);
    ends_ep0(1);
}

/* The early handover runs only where the packetizer is fast enough, with the resource index of the transfer, and ends before it */
static void test_handover(void) {
    dwc3_ep_bulk_in_cfg(1024u, 15u);
    fast_fill = 0; handovers = 0;
    dwc3_ep_bulk_in_kick_hw_ring();
    CHECK(handovers == 1);                     /* known to it, but not on */
    dwc3_ep_bulk_in_stop();
    CHECK(!handovers);
    dwc3_ep_bulk_in_on_cmd_complete();
    fast_fill = 1;
    dwc3_ep_bulk_in_kick_hw_ring();
    CHECK(handovers == 2 && handover_rsc == 5u);
    dwc3_ep_bulk_in_stop();
    CHECK(!handovers);
    dwc3_ep_bulk_in_on_cmd_complete();
    /* its interrupt is off during a command and back on after it */
    ET1 = 1;
    dwc3_ep_cmd0(0u, DWC3_DEPCMD_SETSTALL);
    CHECK(ET1);
    ET1 = 0;
    dwc3_ep_cmd0(0u, DWC3_DEPCMD_SETSTALL);
    CHECK(!ET1);
    fast_fill = 0;
}

int main(void) {
    test_handover();
    n_cmds = 0;
    test_ep0_end();
    test_video_endpoint_events();
    test_leave();
    test_bus_clock();
    test_audio_start();
    printf("dwc3 video endpoint events, bus clock, audio start, end of a control transfer: ok\n");
    return 0;
}
