/* SPDX-License-Identifier: MIT */
#ifndef FLASH_UPDATE_H
#define FLASH_UPDATE_H

#include <stdint.h>

/* The image in the flash: a header, then the code. The mask ROM only boots an image that starts with the magic */
#define FLASH_HEADER_LEN 0x30u
#define FLASH_MAGIC0     0x3Cu
#define FLASH_MAGIC1     0xC3u

/* MS2130S only: trial boot and HID firmware update (docs/MS2130S.md) */
void flash_trial_clear_header(uint8_t restart);     /* before USB. 0 at power-up */
void flash_trial_tick(uint8_t configured);          /* ~10 Hz */
void flash_trial_poll(void);                        /* main loop */
#define TRIAL_OFF    0u /* header not cleared by this boot, or an update took over */
#define TRIAL_WAIT   1u /* cleared, waiting for USB */
#define TRIAL_CHECK  2u
#define TRIAL_ERASE  3u
#define TRIAL_WRITE  4u
#define TRIAL_DONE   5u /* header valid again */
#define TRIAL_FAILED 6u /* the next power-up enters the ROM loader */
extern __xdata uint8_t trial_dbg_state;
void flash_update_begin(void);                      /* HID 0xFE */
void flash_update_abort(void);                      /* USB reset */
/* A completed HID 0xF8 write. May change the first two bytes of buf. */
void flash_update_page(uint32_t addr, __xdata uint8_t *buf, uint16_t len, uint8_t fast);

/* Progress for the fast flash requests in hid_cmd.c */
#define FLASH_UPDATE_IDLE   0u
#define FLASH_UPDATE_ACTIVE 1u
#define FLASH_UPDATE_DONE   2u /* whole image written, header valid */
#define FLASH_UPDATE_FAILED 3u
extern __xdata uint8_t  flash_update_state;
extern __xdata uint16_t flash_update_next; /* next page while active, else 0xFFFF */

#endif /* FLASH_UPDATE_H */
