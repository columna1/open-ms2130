/* SPDX-License-Identifier: MIT */
#include "hw.h"
#include "ms2130_regs.h"

void run_table(const __code regop_t *t) {
    uint8_t v;
    for (; t->reg != 0u; t++) {
        v = 0u;
        if (t->clr != 0xFFu) v = XREG(t->reg) & (uint8_t)~t->clr;
        XREG(t->reg) = v | t->set;
    }
}

void delay_loops(uint16_t n) {
    while (n--) {
        __asm__("nop");
    }
}

void pll_start(uint16_t base, uint8_t bit, uint8_t gate, const __code uint8_t *cfg) {
    uint8_t i;

    REG_PLL_RST  |= bit;
    delay_loops(2000);
    REG_PLL_PWR0 |= bit;
    delay_loops(2000);
    REG_PLL_PWR1 |= bit;
    REG_PLL_RST  &= (uint8_t)~bit;

    XREG(base) |= 0x10;
    XREG(base + 7u) = 0x2C;
    XREG(base + 8u) = 0x90;

    /* Gate the output while updating the dividers */
    XREG(base) &= (uint8_t)~0x01;
    REG_PLL_GATE &= (uint8_t)~gate;
    for (i = 1u; i <= 6u; i++) XREG(base + i) = *cfg++;
    XREG(base + 9u)  = 0x10;
    XREG(base + 10u) = 0x04;

    XREG(base) |= 0x01;
    delay_loops(2000);
    REG_PLL_GATE |= gate;

    for (uint16_t t = 0; t < 50000u; t++) {
        if (XREG(base + 11u) & 0x01) break;     /* locked */
    }
}
