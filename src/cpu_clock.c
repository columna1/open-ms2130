/* SPDX-License-Identifier: MIT */
/* The 8051's clock of an MS2130: 24 MHz, and 48 from the first video stream on (see hw.h) */
#include "hw.h"
#include "ms2130_regs.h"

__xdata uint8_t cpu_x = 1u;

/* 24 MHz / 3 x 36 / 6, the values the stock firmware has for a VCO of 288 MHz */
static const __code uint8_t pll0_cfg[8] = { 0x02, 0x01, 0x11, 0xD5, 0x02, 0x00, 0x08, 0x01 };

void cpu_clock_init(void) {
    XREG(REG_CPU_CLK) = 0u;                  /* never touch the PLL while the 8051 runs from it */
    pll_start(0xD100u, 0x04u, 0x08u, pll0_cfg);
}

uint8_t cpu_clock_fast(void) {
    if (cpu_x != 1u || !(XREG(0xD10B) & 0x01u)) return 0u;
    XREG(REG_CPU_CLK) = 1u;
    cpu_x = CPU_X;
    return 1u;
}
