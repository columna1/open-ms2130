/* SPDX-License-Identifier: MIT */
#ifndef HW_H
#define HW_H

#include <stdint.h>

/*
 * Hardware helpers shared by the drivers: register sequences from tables, PLL start-up, a busy wait.
 *
 * A fixed register sequence as a table takes 4 B of code per step, the same as statements 6..9 B.
 * Each entry clears bits of a register, then sets some. REG_WR replaces the whole register and doesn't
 * read it first. The table ends with REG_END.
 */
typedef struct { uint16_t reg; uint8_t clr, set; } regop_t;

#define REG_WR(reg, val)       { (reg), 0xFFu, (val) }
#define REG_SET(reg, bits)     { (reg), 0x00u, (bits) }
#define REG_CLR(reg, bits)     { (reg), (bits), 0x00u }
#define REG_MOD(reg, clr, set) { (reg), (clr), (set) }
#define REG_END                { 0u, 0u, 0u }

void run_table(const __code regop_t *t);

/*
 * Start PLL1 (0xD110, USB) or PLL2 (0xD120, SDRAM): base = its first register, bit = its bit in the
 * power and reset registers, gate = its bit in REG_PLL_GATE, cfg = registers base + 1 .. base + 6
 * (dividers). Waits for the lock.
 */
void pll_start(uint16_t base, uint8_t bit, uint8_t gate, const __code uint8_t *cfg);

/* Busy wait without serving USB, ~2.2 us per loop */
void delay_loops(uint16_t n);

#endif /* HW_H */
