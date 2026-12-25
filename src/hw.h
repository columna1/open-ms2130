/* SPDX-License-Identifier: MIT */
#ifndef HW_H
#define HW_H

#include <stdint.h>

/*
 * Hardware helpers shared by the drivers: register sequences from tables, waits, PLL start-up.
 *
 * A fixed register sequence as a table takes 3 B of code per step, the same as statements 6..9 B.
 * REG_WR replaces the whole register and doesn't read it first. REG_SET and REG_CLR change some
 * bits, REG_MOD (4 B) clears some and then sets some. The table ends with REG_END.
 * (All registers are above 0xC000, so bits 15:14 of the address have room for the kind of step.)
 */
typedef uint8_t regop_t;

#define REG_OP(op, reg)        (uint8_t)((((reg) >> 8) & 0x3Fu) | ((op) << 6)), (uint8_t)(reg)
#define REG_WR(reg, val)       REG_OP(0u, reg), (val)
#define REG_SET(reg, bits)     REG_OP(1u, reg), (bits)
#define REG_CLR(reg, bits)     REG_OP(2u, reg), (bits)
#define REG_MOD(reg, clr, set) REG_OP(3u, reg), (clr), (set)
#define REG_END                0u

void run_table(const __code regop_t *t);

/*
 * Start PLL1 (0xD110, USB) or PLL2 (0xD120, SDRAM): base = its first register, bit = its bit in the
 * power and reset registers, gate = its bit in REG_PLL_GATE, cfg = registers base + 1 .. base + 6
 * (dividers). Waits for the lock.
 */
void pll_start(uint16_t base, uint8_t bit, uint8_t gate, const __code uint8_t *cfg);

/* Wait until all these bits of a register are set (a PLL's lock bits). 0 = they never were */
uint8_t reg_wait(uint16_t reg, uint8_t bits);

/* |a - b| */
uint32_t u32_abs_diff(uint32_t a, uint32_t b);

/*
 * Busy waits without serving USB. At least this long: interrupts and the calls add to it, so nothing may need an
 * exact time. n = 1..255. (delay_ms_approx() in hdmirx.c serves USB; its steps are longer than 1 ms.)
 */
void delay_10us(uint8_t n);
void delay_ms(uint8_t ms);

#endif /* HW_H */
