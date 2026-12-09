/* SPDX-License-Identifier: MIT */
#ifndef USB_HID_H
#define USB_HID_H

#include <stdint.h>

void usb_hid_init(void);
void usb_hid_poll(void);
uint8_t usb_hid_audio_alt(void);
uint8_t usb_hid_is_superspeed(void); /* 1 = SuperSpeed link, 0 = High-Speed */

/* Process an 8-byte ms213x_flash-compatible HID feature report */
void usb_hid_handle_set_report(const __xdata uint8_t *cmd);
void usb_hid_handle_get_report(__xdata uint8_t *resp);

#endif /* USB_HID_H */
