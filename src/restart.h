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
 * A note above the linker's area, which the startup code does not clear, tells main() about it:
 * three magic bytes and the reason. It is cleared at once, so it counts for one start.
 */
#define RESTART_NOTE     0x1FE4u
#define RESTART_COLD     0u    /* power-up */
#define RESTART_REQUEST  1u
#define RESTART_WATCHDOG 0x80u
extern __xdata uint8_t restart_dbg_why;   /* how this run began: one of these */
extern __xdata uint8_t restart_due;       /* time to go: usb_hid_poll() does it between two requests */

uint8_t restart_init(void);          /* first in main(): returns restart_dbg_why */
void restart_request(uint8_t val);   /* the host wrote val to 0xFFFF */
void restart_tick(void);             /* ~10 Hz */
void restart_go(void);               /* also from the watchdog's interrupt. Does not return */

#endif /* RESTART_H */
