/* SPDX-License-Identifier: MIT */
#ifndef USB_HID_H
#define USB_HID_H

#include <stdint.h>

void usb_hid_init(void);
void usb_hid_poll(void);
/* Keeps the event buffer from overflowing in long calculations, see usb_hid.c */
void usb_hid_drain(void);
#ifdef BOARD_MS2130S
void usb_hid_drain_start_audio(void);
#endif
void usb_hid_drain_long(void);
uint8_t usb_hid_audio_alt(void);
uint8_t usb_hid_is_configured(void);
uint8_t usb_hid_is_superspeed(void); /* 1 = SuperSpeed link, 0 = High-Speed */

/* EP0 IN data stage builder (used by uvc_put_config): bytes past wLength are dropped */
void ep0_put(uint8_t b);
void ep0_put16(uint16_t v);   /* little-endian */
void ep0_put32(uint32_t v);
void ep0_put_bytes(const uint8_t *src, uint8_t len);

#endif /* USB_HID_H */
