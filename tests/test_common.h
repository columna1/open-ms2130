/* SPDX-License-Identifier: MIT */
#ifndef TEST_COMMON_H
#define TEST_COMMON_H

/*
 * What the host tests share. A test includes this first, then the source it tests. Before it, a test can define:
 *   TEST_GOES_ON    CHECK() notes a failure in `failed` and goes on, and prints to `report` (for tests that catch
 *                   the messages of a tool). Without it the first failure ends the test
 *   TEST_TOOL       it tests a host tool, not the firmware: no words of SDCC
 *   TEST_SFRS       the code under test uses SFRs (P2, EA, ...): they become variables of the test
 *   TEST_REG_ARRAY  registers are the plain array xreg[]. A test that has to react to accesses defines XREG() itself,
 *                   before it includes src/ms2130_regs.h
 * Include the real src/ms2130_regs.h, so that addresses and bits come from the firmware. Its named registers (REG_...
 * with __at) are plain variables here: a test that looks at one defines it as XREG(address) after the include.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef TEST_GOES_ON
static FILE *report;
static int failed;
#define CHECK(c) do { if (!(c)) { fprintf(report, "FAILED %s:%d: %s\n", __func__, __LINE__, #c); failed = 1; } } while (0)
#else
#define CHECK(c) do { if (!(c)) { printf("FAILED %s:%d: %s\n", __func__, __LINE__, #c); exit(1); } } while (0)
#endif

#ifndef TEST_TOOL
/* SDCC's own words (the Makefile's TEST_CC has more of them). Include system headers before: some use __asm */
#define __at(a)
#ifdef TEST_SFRS
#define __sfr  static volatile __attribute__((unused)) uint8_t
#else
#define __sfr  extern volatile uint8_t
#endif
#define __sbit __sfr
#define __reentrant
#define __asm
#define __endasm
#ifndef nop
#define nop
#endif
#endif

#ifdef TEST_REG_ARRAY
static _Alignas(4) uint8_t xreg[0x10000];
#define XREG(addr)   (xreg[(uint16_t)(addr)])
#define XREG16(addr) (*(uint16_t *)(void *)&xreg[(uint16_t)(addr)])
#define XREG32(addr) (*(uint32_t *)(void *)&xreg[(uint16_t)(addr)])
#endif

#endif /* TEST_COMMON_H */
