/* SPDX-License-Identifier: MIT */
/*
 * Leave the firmware for the mask ROM's flash loader (see reload.h).
 *
 * XDATA 0xFF11 bit 0 chooses what the 8051 executes: 1 = code RAM (the firmware), 0 = the mask
 * ROM. Clearing it works at once and for the whole CODE space: the instruction after the write
 * already comes from the ROM, at the address that follows the write. So where the write sits
 * decides what the ROM does next. Measured on an MS2131: from 0xF20B the ROM goes on at 0xF20C,
 * the start of its flash loader, the code that runs after power-on. It reads the image from the
 * SPI flash, checks both checksums, copies the code to code RAM and starts it. With an image it
 * does not accept, it starts the ROM's own USB device (534d:2130) instead, which the flash tool
 * can write to.
 *
 * The MS2130 takes the same code at the same address: tried on one card, where the reload
 * started the image in the flash.
 *
 * This whole file goes into the segment RLDSW, which the Makefile puts at RELOAD_SWITCH_ADDR:
 * reload_switch() has to stay the first function in it.
 */
#include "reload.h"
#include "ms2130_regs.h"

#pragma codeseg RLDSW

/*
 * 0xF20B, entered with DPTR = 0xFF11 and A = 0: the write that switches to the ROM.
 * The six NOPs are a margin for a switch that takes effect some instructions late. That was
 * not seen on a card, where the switch was immediate; they are kept because the runs that
 * worked had them.
 * The loop behind them only runs when the chip did not switch at all. It stops here on
 * purpose: a reset from this point would start the old firmware from code RAM again, and the
 * host would take that for the new one. A card that stays away is reported as such.
 */
void reload_switch(void) __naked {
    __asm
    movx  @dptr, a
    nop
    nop
    nop
    nop
    nop
    nop
00001$:
    sjmp  00001$
    __endasm;
}

/*
 * The state the loader was started from in the runs that worked on a card, and nothing more:
 *   - interrupts off (IE = 0): the ROM has other interrupt vectors than the firmware
 *   - timers 0 and 1 stopped (TCON bits 4 and 6)
 *   - P3.5 = 1: the SPI data input is not driven by the 8051
 *   - PSW = 0: register bank 0, the state after a reset
 *   - r0 = 0x7F, A = 0: part of the margin in reload_switch()
 *   - DPTR = 0xFF11 for the write there
 * The stack pointer is left as it is, and so are the SPI controller and the flash pins:
 * preparing them here made no difference on a card, so it is left out.
 * USB stays as it is: the card leaves the bus when the loader hands over (reload_catch.c).
 */
void reload_go(void) __naked {
    __asm
    clr   _EA
    mov   _IE, #0x00
    anl   _TCON, #0xAF
    orl   _P3, #0x20
    mov   psw, #0x00
    mov   r0, #0x7F
    mov   dptr, #0xFF11
    clr   a
    ljmp  _reload_switch
    __endasm;
}
