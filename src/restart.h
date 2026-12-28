/* SPDX-License-Identifier: MIT */
#ifndef RESTART_H
#define RESTART_H

#include <stdint.h>

/*
 * MS2130S only: start the firmware in code RAM again without a power cycle. On the MS2130 the
 * host writes XDATA 0xFFFF = 1 for that (open-ms2130-ctl restart), which resets the 8051. This chip
 * ignores the write, so usb_hid.c takes it as a request and the firmware jumps to address 0 itself.
 * The watchdog (watchdog.h) leaves the same way.
 *
 * restart_reload() is the start after a flash (HID_OP_RELOAD): it resets the 8051 into the mask ROM, which
 * loads the image from the flash as after a power-up. No note then, so the new run is a cold start with its
 * own trial boot (flash_update.c). With an image it does not accept, the ROM starts its USB loader.
 *
 * A note above the linker's area, which the startup code does not clear, tells main() about it:
 * three magic bytes and the reason. It is cleared at once, so it counts for one start.
 */
#define RESTART_NOTE     0x1FE4u
#define RESTART_COLD     0u    /* power-up */
#define RESTART_REQUEST  1u
#define RESTART_WATCHDOG 0x80u
extern __xdata uint8_t restart_dbg_why;   /* how this run began: one of these */
#define RESTART_DUE_RAM  1u
#define RESTART_DUE_ROM  2u
extern __xdata uint8_t restart_due;       /* time to go: usb_hid_poll() does it between two requests */

uint8_t restart_init(void);          /* first in main(): returns restart_dbg_why */
void restart_request(uint8_t val);   /* the host wrote val to 0xFFFF */
void restart_reload(void);           /* load the image in the flash and start that */
void restart_tick(void);             /* ~10 Hz */
void restart_go(void);               /* also from the watchdog's interrupt. Does not return */
void restart_go_rom(void);           /* into the mask ROM. Does not return */

#endif /* RESTART_H */
