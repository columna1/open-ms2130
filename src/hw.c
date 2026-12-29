/* SPDX-License-Identifier: MIT */
#include "hw.h"
#include "ms2130_regs.h"

void run_table(const __code regop_t *t) {
    uint8_t op, v;
    uint16_t reg;
    while ((op = *t++) != 0u) {
        reg = ((uint16_t)(op | 0xC0u) << 8) | *t++;
        v = *t++;
        op &= 0xC0u;
        if (op == 0x40u) {
            v |= XREG(reg);
        } else if (op) {
            v = XREG(reg) & (uint8_t)~v;
            if (op == 0xC0u) v |= *t++;
        }
        XREG(reg) = v;
    }
}

uint32_t u32_abs_diff(uint32_t a, uint32_t b) {
    return (a >= b) ? (a - b) : (b - a);
}

/*
 * Counters in __data and no 16-bit math: SDCC then makes the same loop of it (nop, djnz, djnz) whatever its version
 * and flags, and tools/outline.py finds nothing to share in it. A counter or a counted-down parameter in XDATA
 * would be written back on every pass.
 */
#define LOOPS_10US 60u      /* at 24 MHz: 54 are 9.3 us on an MS2130, measured over 1 ms steps */

void delay_10us(uint8_t n) {
    __data uint8_t i, left = n, loops = LOOPS_10US;
#if CPU_X > 1u
    if (cpu_x != 1u) loops = LOOPS_10US * CPU_X;
#endif
    do {
        i = loops;
        do {
            __asm__("nop");
        } while (--i);
    } while (--left);
}

void delay_ms(uint8_t ms) {
    while (ms--) delay_10us(100u);
}

#ifndef BOARD_MS2130S   /* its clock generator is another one: video_s.c, dwc3.c */
uint8_t reg_wait(uint16_t reg, uint8_t bits) {
    uint16_t t;
    for (t = 50000u; t; t--) {
        if ((XREG(reg) & bits) == bits) return 1u;
    }
    return 0u;
}

void pll_start(uint16_t base, uint8_t bit, uint8_t gate, const __code uint8_t *cfg) {
    uint8_t i;

    REG_PLL_RST  |= bit;
    delay_ms(4u);
    REG_PLL_PWR0 |= bit;
    delay_ms(4u);
    REG_PLL_PWR1 |= bit;
    REG_PLL_RST  &= (uint8_t)~bit;

    XREG(base) |= 0x10;
    XREG(base + 7u) = 0x2C;
    XREG(base + 8u) = 0x90;

    /* Gate the output while updating the dividers */
    XREG(base) &= (uint8_t)~0x01;
    REG_PLL_GATE &= (uint8_t)~gate;
    for (i = 1u; i <= 6u; i++) XREG(base + i) = *cfg++;
    XREG(base + 9u)  = *cfg++;
    XREG(base + 10u) = *cfg;

    XREG(base) |= 0x01;
    delay_ms(4u);
    REG_PLL_GATE |= gate;

    reg_wait(base + 11u, 0x01u);
}
#endif
