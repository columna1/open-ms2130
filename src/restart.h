/* SPDX-License-Identifier: MIT */
#ifndef RESTART_H
#define RESTART_H

#include <stdint.h>
#include "board.h"

/*
 * Start the firmware in code RAM again without a power cycle. The host writes XDATA 0xFFFF = 1 for that
 * (open-ms2130-ctl restart), and hid_cmd.c takes it as a request. On the MS2130 and MS2131 the same write then
 * resets the 8051. The MS2130S ignores it, so there the firmware jumps to address 0 itself, as its watchdog
 * (watchdog.h) does.
 *
 * restart_reload() is the MS2130S's start after a flash (HID_OP_RELOAD; the other boards: reload.h): it resets
 * the 8051 into the mask ROM, which loads the image from the flash as after a power-up. No note then, so the
 * new run is a cold start with its own trial boot (trial_boot.c). With an image it does not accept, the ROM
 * starts its USB loader.
 *
 * A note above the linker's area, which the startup code does not clear, tells main() about it:
 * three magic bytes and the reason. It is cleared at once, so it counts for one start. MS2130S: the byte
 * behind it is 1 once USB has worked since the power-up, and stays over restarts.
 */
#define RESTART_NOTE     0x1FE4u
#define RESTART_COLD     0u    /* power-up */
#define RESTART_REQUEST  1u
#define RESTART_WATCHDOG 0x80u /* MS2130S only: no other board has the watchdog */
#define RESTART_HUNG     0x81u /* MS2130S only: the same, and USB had not worked since the power-up */
extern __xdata uint8_t restart_dbg_why;   /* how this run began: one of these */
uint8_t restart_init(void);          /* early in main(): returns restart_dbg_why */
#if defined(BOARD_MS2130S) || defined(HAS_TRIAL_BOOT)
void restart_usb_tick(uint8_t configured);  /* ~10 Hz: once a host has kept the card configured for 3 s, USB works */
#else
#define restart_usb_tick(configured) ((void)0)
#endif
#ifdef BOARD_MS2130S
void restart_usb_works(void);        /* for the watchdog: a host has used the card for a while, or writes a new image */
#else
#define restart_usb_works() ((void)0)
#endif
void restart_request(uint8_t val);   /* the host wrote val to 0xFFFF */
void restart_go(void);               /* now, with restart_note[3] set (also from the S boards' watchdog). Does not return */

/* MS2130S only */
#define RESTART_DUE_RAM  1u
#define RESTART_DUE_ROM  2u
extern __xdata uint8_t restart_due;       /* time to go: usb_hid_poll() does it between two requests */
void restart_reload(void);           /* load the image in the flash and start that */
void restart_tick(void);             /* ~10 Hz */
void restart_go_rom(void);           /* into the mask ROM. Does not return */

#endif /* RESTART_H */
