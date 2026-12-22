/* SPDX-License-Identifier: MIT */
#ifndef FLASH_UPDATE_H
#define FLASH_UPDATE_H

#include <stdint.h>

/* MS2130S only: one-shot boot and HID firmware update (docs/MS2130S.md) */
void flash_trial_clear_header(void);
void flash_update_begin(void);                      /* HID 0xFE */
void flash_update_abort(void);                      /* USB reset */
/* A completed HID 0xF8 write. May change the first two bytes of buf. */
void flash_update_page(uint32_t addr, __xdata uint8_t *buf, uint16_t len, uint8_t fast);

/* Progress for the fast flash requests in usb_hid.c */
#define FLASH_UPDATE_IDLE   0u
#define FLASH_UPDATE_ACTIVE 1u
#define FLASH_UPDATE_DONE   2u /* whole image written, header valid */
#define FLASH_UPDATE_FAILED 3u
extern __xdata uint8_t  flash_update_state;
extern __xdata uint16_t flash_update_next; /* next page while active, else 0xFFFF */

#endif /* FLASH_UPDATE_H */
