/* SPDX-License-Identifier: MIT */
/* Host test for src/handover.c: the packetizer and the USB core on a time axis, with pauses of USB and interrupts that come
 * late. The core must never send more of a half than the packetizer has filled */
#include <stdint.h>
#define TEST_SFRS
#include "test_common.h"

static uint8_t sram[0x10000], regs[0x10000];
static double now;                             /* us */
static double fill_t;                          /* when the packetizer started on the half it fills */
#define CLK 154.67                             /* header clocks per us */
static uint8_t *reg_at(uint16_t a) {
    uint32_t c = (uint32_t)(uint64_t)((now - fill_t) * CLK);
    regs[0xF138] = (uint8_t)c; regs[0xF139] = (uint8_t)(c >> 8); regs[0xF13A] = (uint8_t)(c >> 16);
    return &regs[a];
}
#define XREG(a) (*reg_at(a))
#include "../src/ms2130_regs.h"
static uint8_t *mem_at(uint8_t n) { return &sram[((uint16_t)DWC3_MEM_ADDR_H << 8 | DWC3_MEM_ADDR_L) + n]; }
#define DWC3_MEM_D0 (*mem_at(0))
#define DWC3_MEM_D1 (*mem_at(1))
#define DWC3_MEM_D2 (*mem_at(2))
#define DWC3_MEM_D3 (*mem_at(3))
/* the USB core's register window: DSTS has the USB time in bits 16:3, everything else keeps what was written */
static uint8_t win[4];
static uint8_t *win_at(uint8_t n) {
    if (DWC3_REG_ADDR_H == 0xC7 && DWC3_REG_ADDR_L == 0x0C) {
        uint32_t t = ((uint32_t)(now / 125) & 0x3FFFu) << 3;
        win[0] = (uint8_t)t; win[1] = (uint8_t)(t >> 8); win[2] = (uint8_t)(t >> 16);
    }
    return &win[n];
}
#define DWC3_REG_D0 (*win_at(0))
#define DWC3_REG_D1 (*win_at(1))
#define DWC3_REG_D2 (*win_at(2))
#define DWC3_REG_D3 (*win_at(3))
#include "../src/handover.c"

#define FULL  240                              /* full payloads of a frame, then a short one and one that is only a header */
static uint8_t *const ctrl[2] = { &sram[0xF83C], &sram[0xF84C] }, *const len[2] = { &sram[0xF839], &sram[0xF849] };
static uint32_t rnd_s = 1;
static double rnd(void) { rnd_s = rnd_s * 1103515245u + 12345u; return ((rnd_s >> 8) & 0xFFFF) / 65536.0; }

static void stamp(int h, int fid) {
    uint32_t c = (uint32_t)(uint64_t)(now * CLK);          /* wraps after 28 s, as the real one does */
    sram[h * 0x7800 + 7] = (uint8_t)(c >> 8);
    sram[h * 0x7800 + 1] = (uint8_t)(0x8C | fid);
}

/* Returns the share of the full payloads that were handed over early. send_us = what the host needs for a half */
static double late_us = 250;                   /* longest delay of an interrupt */
static double stream(int frames, double send_us, double pause_chance, double late_chance, double wait_chance) {
    int fh = 0, fi = 0, fid = 0, filling = 1;  /* packetizer: half, payload of the frame, frame ID */
    int sh = 0, sending = 0;                   /* core: the half that is or will be sent */
    double sent = 0, pause = 0, full_t[2] = { 0, 0 }, start_t[2] = { 0, 0 }, dur[2] = { 0, 0 }, isr_t, step = 0.5;
    unsigned early = 0, all = 0;
    int idx[2] = { 0, 1 }, f = 0;
    double free_t = 0;                         /* the packetizer starts no earlier than this */

    memset(sram, 0, sizeof sram);
    now = 1000; fill_t = now;
    stamp(0, 0);
    start_t[0] = now + 530; dur[0] = 65; full_t[0] = start_t[0] + 65;
    ET1 = 0;
    handover_start(5, 1);
    CHECK(ET1 && TR1);
    isr_t = now + 40;
    while (f < frames) {
        now += step;
        /* the packetizer: full, on to the other half as soon as that is free */
        if (filling && now >= full_t[fh]) {
            *ctrl[fh] = 0x19; *len[fh] = fi < FULL ? 0x78 : 0x0B;
            filling = 0; fh ^= 1;
            if (++fi > FULL + 1) { fi = 0; fid ^= 1; f++; }
            free_t = now + (rnd() < wait_chance ? 90 * rnd() : 0);
        }
        if (!filling && !(*ctrl[fh] & 1) && now >= free_t) {
            filling = 1; fill_t = now; stamp(fh, fid); idx[fh] = fi;
            start_t[fh] = now + (fi ? 0 : 530);          /* the first one waits for the blanking */
            dur[fh] = fi < FULL ? 65 : fi == FULL ? 6 : 0.5;
            full_t[fh] = start_t[fh] + dur[fh];
        }
        /* the core */
        if (pause > 0) pause -= step;
        else if (sending) {
            double pos = (sent += step / send_us) + 0.1;           /* it reads 3 packets ahead */
            if (filling && fh == sh) {
                if (pos > 1) pos = 1;
                CHECK(now >= start_t[sh] && (now - start_t[sh]) / dur[sh] >= pos);        /* never ahead of the packetizer */
            }
            if (sent >= (idx[sh] < FULL ? 1.0 : 0.1)) {
                *ctrl[sh] = 0x18; *len[sh] = 0;
                if (rnd() < 0.7) stamp(sh, fid);         /* new already now, although the other half is still being filled */
                sending = 0; sh ^= 1;
                if (rnd() < pause_chance) pause = 50 + 700 * rnd();
            }
        } else if (*ctrl[sh] & 1) { sending = 1; sent = 0; }
        /* the interrupt */
        if (ET1 && TR1 && now >= isr_t) {
            uint8_t own0 = *ctrl[0] & 1, own1 = *ctrl[1] & 1;
            DWC3_REG_ADDR_H = 0;
            handover_isr();
            CHECK(TR1 && !TF1 && T1_CNT2 == 0xFF && T1_CNT3 == 0xFF);
            isr_t = now + (65536 - (T1_CNT1 << 8 | T1_CNT0)) / (24.0 * CPU_X) + (rnd() < late_chance ? late_us * rnd() : 3 * rnd());
            if (DWC3_REG_ADDR_H == 0xC8) {                 /* handed one over: the one being filled, and only a full one */
                int h = (*ctrl[1] & 1) && !own1;
                CHECK((*ctrl[0] & 1) - own0 + (*ctrl[1] & 1) - own1 == 1);
                CHECK(filling && h == fh && fi >= 1 && fi < FULL && *len[h] == 0x78);
                CHECK(DWC3_REG_ADDR_H == 0xC8 && DWC3_REG_ADDR_L == 0x7C && DWC3_REG_D0 == 7 && DWC3_REG_D1 == 4 && DWC3_REG_D2 == 5);
                early++;
            }
        }
    }
    all = (unsigned)frames * FULL;
    handover_stop();
    CHECK(!ET1 && !TR1);
    return (double)early / all;
}

int main(void) {
    double e;
    e = stream(300, 67, 0, 0, 0);            printf("handover_test: calm %.1f %%", 100 * e);                    CHECK(e > 0.93);
    e = stream(300, 72, 0, 0, 0);            printf(", slow host %.1f %%", 100 * e);                            CHECK(e > 0.93);
    e = stream(2000, 67, 0.01, 0.01, 0.01);  printf(", with pauses and late interrupts %.1f %%", 100 * e);      CHECK(e > 0.5);
    e = stream(2000, 66, 0.1, 0.1, 0.1);     printf(", with many of them %.1f %%", 100 * e);
    /* delays of any length, also over more than one frame (a slow command to the USB core) */
    for (late_us = 300; late_us < 30000; late_us *= 1.7) stream(300, 67, 0.01, 0.003, 0.01);
    /* A slower output pauses it, the old one brings it back, but not after a stop */
    handover_start(5, 1);
    handover_rate(1);  CHECK(ET1 && TR1);
    handover_rate(0);  CHECK(!ET1 && !TR1);
    handover_rate(1);  CHECK(ET1 && TR1 && !ho_left && ho_skip);
    handover_stop();
    handover_rate(1);  CHECK(!ET1 && !TR1);
    /* a stream that started before the input was at 60 Hz */
    handover_start(5, 0);  CHECK(!ET1 && !TR1);
    handover_rate(1);      CHECK(ET1 && TR1);
    handover_stop();
    ho_dbg_on = 0;
    handover_start(5, 1);
    CHECK(!ET1);
    puts(": OK");
    return 0;
}
