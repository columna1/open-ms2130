/* SPDX-License-Identifier: MIT */
#ifndef RELOAD_H
#define RELOAD_H

#include <stdint.h>

/*
 * Restart through the mask ROM's flash loader, so that the image in the SPI flash is
 * loaded again without a replug (HID_OP_RELOAD in usb_hid.c, docs/DEVELOPMENT.md). Two pieces
 * of the image sit at fixed CODE addresses, because they have to line up with the ROM's code:
 * the switch (reload.c) and the hand-over catch (reload_catch.c). The Makefile places them and
 * `make verify` checks the bytes. The addresses were measured on an MS2131 and are the same
 * on the MS2130 (tried on one card), so both builds have both pieces.
 */
#define RELOAD_SWITCH_ADDR 0xF20Bu /* the MOVX that switches to the ROM; the ROM goes on at 0xF20C */
#define RELOAD_CATCH_ADDR  0xF6E3u /* where the 8051 goes on in code RAM when the loader hands over */
#define RELOAD_CATCH_LEN   8u      /* the catch is these 8 bytes: 90 FF FF 74 01 F0 80 FE */

/* Leaves the firmware for the ROM's flash loader. Does not return. */
void reload_go(void);

#endif /* RELOAD_H */
