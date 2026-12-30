/* SPDX-License-Identifier: MIT */
/*
 * The hand-over catch (see reload.h). This file is the segment RLDCATCH, which the
 * Makefile puts at RELOAD_CATCH_ADDR. An image has to reach up to its end, which is why it is as long as it
 * is. On the MS2130 it is the last thing in it, on the MS2131 edid.c follows.
 *
 * When the ROM's flash loader has copied a good image to code RAM, it writes 0xFF11 = 1 (run
 * from code RAM) and then 0xFFFF = 1 (reset), and the firmware starts at 0. That is how it
 * goes after power-on. Measured on an MS2131: when the loader was started by
 * reload_go(), the write to 0xFF11 switches at once, the ROM's reset write never runs, and the
 * 8051 goes on in code RAM at the address after the write, 0xF6E3. An image that ends below
 * that address has whatever the code RAM held before there, and the card hangs until a replug.
 * With these instructions there, doing the reset the ROM did not get to, the new firmware
 * started normally and its registers at main() were the same as after power-on. On an MS2130
 * the same bytes at the same address brought the card back with the image from the flash.
 *
 * Nothing is assumed about the registers at that point: both DPTR and A are loaded here. The
 * second instruction starts at 0xF6E6, so an 8051 that arrives there (one instruction late,
 * with DPTR = 0xFFFF already) still does the reset. Not seen on a card: the one entry seen was
 * 0xF6E3. The loop is never reached.
 *
 * The flash tool and the firmware's reload command look for these 8 bytes in an image before
 * they start a reload (RELOAD_CATCH_LEN). Do not change them without changing both.
 */
#include "reload.h"

#pragma codeseg RLDCATCH

void reload_catch(void) __naked {
    __asm
    mov   dptr, #0xFFFF
    mov   a, #0x01
    movx  @dptr, a
00001$:
    sjmp  00001$
    __endasm;
}
