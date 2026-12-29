/* SPDX-License-Identifier: MIT */
/* Host test for cpu_clock_init() and cpu_clock_fast() in src/cpu_clock.c: the 8051 hangs when it is switched to a PLL
 * that doesn't run, so every access is checked in order */
#include <stdint.h>
#define TEST_SFRS
#include "test_common.h"

static uint8_t regs[0x10000];
static uint8_t locks;                          /* does the PLL lock? */
static uint8_t *reg_at(uint16_t a) {
    /* running from the PLL: nothing of it may be touched */
    if ((a >= 0xD100 && a < 0xD10B) || a == 0xF00E || (a >= 0xF026 && a <= 0xF028)) CHECK(!(regs[0xFF13] & 1));
    if (a == 0xD10B) regs[a] = locks && (regs[0xD100] & 1) && (regs[0xF00E] & 8) && !(regs[0xF028] & 4)
                               && (regs[0xF026] & 4) && (regs[0xF027] & 4);
    return &regs[a];
}
#define XREG(a)   (*reg_at(a))
#define XREG16(a) (*(uint16_t *)(void *)&regs[a])
#include "../src/ms2130_regs.h"
#define REG_PLL_GATE XREG(0xF00E)
#define REG_PLL_PWR0 XREG(0xF026)
#define REG_PLL_PWR1 XREG(0xF027)
#define REG_PLL_RST  XREG(0xF028)
#define __asm__(x) ((void)0)
#include "../src/hw.c"
#include "../src/cpu_clock.c"

int main(void) {
    for (int was = 0; was < 2; was++) {        /* 1 = the 8051 still ran from the PLL */
        for (locks = 0; locks < 2; locks++) {
            regs[0xFF13] = (uint8_t)was;
            regs[0xF026] = regs[0xF027] = 0x03; regs[0xF00E] = 0x06;     /* PLL1 and PLL2 run */
            cpu_x = 1;                         /* as every start sets it */
            cpu_clock_init();
            CHECK(regs[0xFF13] == 0 && cpu_x == 1);                      /* power-up is always at 24 MHz */
            CHECK((regs[0xF026] & 3) == 3 && (regs[0xF027] & 3) == 3 && !(regs[0xF028] & 3) && (regs[0xF00E] & 6) == 6);
            CHECK(cpu_clock_fast() == locks && regs[0xFF13] == locks && cpu_x == (locks ? CPU_X : 1));
            CHECK(cpu_clock_fast() == 0 && regs[0xFF13] == locks);       /* the next stream: nothing to do */
        }
    }
    {   /* the dividers: 24 MHz / M x N / P */
        unsigned m = regs[0xD101] + 1u, n = (regs[0xD103] * 2u + regs[0xD102]) + 1u, p = (regs[0xD104] & 0x0Fu) + 1u;
        printf("PLL0: 24 / %u x %u / %u = %u MHz\n", m, n, p, 24u * n / m / p);
        CHECK(24u * n == 24u * CPU_X * m * p);
    }
    printf("cpu clock: ok\n");
    return 0;
}
