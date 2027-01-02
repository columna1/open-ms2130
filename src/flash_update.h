/* SPDX-License-Identifier: MIT */
#ifndef FLASH_UPDATE_H
#define FLASH_UPDATE_H

#include <stdint.h>
#include "board.h"

/* The image in the flash: a header, then the code. The mask ROM only boots an image that starts with the magic */
#define FLASH_HEADER_LEN 0x30u
#define FLASH_MAGIC0     0x3Cu
#define FLASH_MAGIC1     0xC3u
/* "This image has had USB working" in the header bytes that its checksum leaves out. The stock build
 * date is there in stock images (0x14 first), FF in a new one of ours */
#define FLASH_MARK_AT    0x0Cu
#define FLASH_MARK0      0x4Fu
#define FLASH_MARK1      0x4Bu

/* Trial boot (docs/MS2130S.md) */
#ifdef HAS_TRIAL_BOOT
void flash_trial_clear_header(uint8_t why);         /* before USB, with restart_init()'s answer */
void flash_trial_poll(void);                        /* main loop */
#else
#define flash_trial_clear_header(why) ((void)0)
#define flash_trial_poll()            ((void)0)
#endif
#if defined(HAS_TRIAL_BOOT) || defined(BOARD_MS2130S)
void flash_trial_tick(uint8_t configured);          /* ~10 Hz. The S boards' watchdog needs it, too */
#else
#define flash_trial_tick(configured)  ((void)0)
#endif
#define TRIAL_OFF    0u /* header not cleared by this boot, or an update took over */
#define TRIAL_WAIT   1u /* cleared, waiting for USB */
#define TRIAL_CHECK  2u
#define TRIAL_ERASE  3u
#define TRIAL_WRITE  4u
#define TRIAL_DONE   5u /* header valid again */
#define TRIAL_FAILED 6u /* the next power-up enters the ROM loader */
extern __xdata uint8_t trial_dbg_state;
void flash_trial_stop(void);                        /* MS2130, MS2131: the host is about to erase the image */

/* MS2130S only: HID firmware update */
void flash_update_begin(void);                      /* HID 0xFE */
void flash_update_abort(void);                      /* USB reset */
/* A completed HID 0xF8 write. May change the magic and the mark in buf. */
void flash_update_page(uint32_t addr, __xdata uint8_t *buf, uint16_t len, uint8_t fast);

/* Progress for the fast flash requests in hid_cmd.c */
#define FLASH_UPDATE_IDLE   0u
#define FLASH_UPDATE_ACTIVE 1u
#define FLASH_UPDATE_DONE   2u /* whole image written, header valid */
#define FLASH_UPDATE_FAILED 3u
extern __xdata uint8_t  flash_update_state;
extern __xdata uint16_t flash_update_next; /* next page while active, else 0xFFFF */

#endif /* FLASH_UPDATE_H */
