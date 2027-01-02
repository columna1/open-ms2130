/* SPDX-License-Identifier: MIT */
#ifndef TRIAL_BOOT_H
#define TRIAL_BOOT_H

#include <stdint.h>
#include "board.h"

/* Trial boot of a new image (docs/DEVELOPMENT.md). None of it is in a release */
#ifdef HAS_TRIAL_BOOT
#define TRIAL_OFF    0u /* header not cleared by this boot, or an update took over */
#define TRIAL_WAIT   1u /* cleared, waiting for USB */
#define TRIAL_CHECK  2u
#define TRIAL_ERASE  3u
#define TRIAL_WRITE  4u
#define TRIAL_DONE   5u /* header valid again */
#define TRIAL_FAILED 6u /* the next power-up enters the ROM loader */
extern __xdata uint8_t trial_dbg_state;
/* The header is not back yet. And the moment in which the image's first 4 KB are written again, with the header only in RAM */
#define flash_trial_pending() (trial_dbg_state >= TRIAL_WAIT && trial_dbg_state <= TRIAL_WRITE)
#define flash_trial_writing() (trial_dbg_state >= TRIAL_CHECK && trial_dbg_state <= TRIAL_WRITE)

void flash_trial_clear_header(uint8_t why);         /* before USB, with restart_init()'s answer */
void flash_trial_usb_works(void);                   /* a host has used the card for 3 s: make the image bootable again */
void flash_trial_poll(void);                        /* main loop */
void flash_trial_stop(void);                        /* a new image is about to be written: the header is that one's business */
#else
#define flash_trial_pending()         0
#define flash_trial_writing()         0
#define flash_trial_clear_header(why) ((void)0)
#define flash_trial_usb_works()       ((void)0)
#define flash_trial_poll()            ((void)0)
#define flash_trial_stop()            ((void)0)
#endif

#endif /* TRIAL_BOOT_H */
