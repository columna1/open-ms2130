/* SPDX-License-Identifier: MIT */
#ifndef WATCHDOG_H
#define WATCHDOG_H

#include <stdint.h>

/*
 * MS2130S software watchdog (src/audio_clock.c, Timer0 interrupt). When usb_hid_poll() has not run
 * for ~4 s, the firmware restarts and keeps a record at a fixed XDATA address above the
 * linker's area, which the startup code does not clear. Read it with ms2130_reg or over HID.
 */
#define WD_REC 0x1FC0u
#define wd_rec ((volatile __xdata uint8_t *)WD_REC)
/* [0..1] magic A5 5A, [2] restarts since power-up, [3] SP, [4..35] stack from SP downwards:
 * DPH DPL PSW ACC, PC high, PC low, then the callers' return addresses */
#define WD_MAX_RESTARTS 5u

extern volatile __xdata uint8_t wd_ticks[2];
#define wd_feed() (wd_ticks[1] = 0u)

void wd_init(void);   /* before the Timer0 interrupt is enabled */

#endif /* WATCHDOG_H */
