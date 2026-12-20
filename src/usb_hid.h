/* SPDX-License-Identifier: MIT */
#ifndef USB_HID_H
#define USB_HID_H

#include <stdint.h>

void usb_hid_init(void);
void usb_hid_poll(void);
#ifdef LUCC_RESCUE
void usb_hid_wait_for_trial(void);
uint8_t usb_hid_trial_running(void); /* 1 once the LUCC application has launched */
#endif
uint8_t usb_hid_audio_alt(void);
uint8_t usb_hid_is_superspeed(void); /* 1 = SuperSpeed link, 0 = High-Speed */

/* Process an 8-byte ms213x_flash-compatible HID feature report */
void usb_hid_handle_set_report(const __xdata uint8_t *cmd);
void usb_hid_handle_get_report(__xdata uint8_t *resp);

/* EP0 IN data stage builder (used by uvc_put_config): bytes past wLength are dropped */
void ep0_put(uint8_t b);
void ep0_put16(uint16_t v);   /* little-endian */
void ep0_put32(uint32_t v);
void ep0_put_bytes(const uint8_t *src, uint8_t len);

#endif /* USB_HID_H */
