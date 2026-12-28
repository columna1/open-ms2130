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
void usb_hid_retry_tick(void);                 /* ~10 Hz */
uint8_t usb_hid_is_superspeed(void); /* 1 = SuperSpeed link, 0 = High-Speed */

#if defined(BOARD_MS2131S)     /* it also has BOARD_MS2130S */
#define USB_PID 0x2133u
#elif defined(BOARD_MS2130S)
#define USB_PID 0x2132u
#elif defined(BOARD_MS2131)
#define USB_PID 0x2131u
#else
#define USB_PID 0x2130u
#endif

/* --- EP0, for the modules that answer requests (uvc.c, hid_cmd.c) --- */

/* bmRequestType, and the interface that hid_cmd.c answers for */
#define USB_RT_DIR_IN           0x80u
#define USB_RT_RECIP_MASK       0x1Fu
#define USB_RT_RECIP_IF         0x01u
#define USB_IF_HID              4u
extern __xdata uint8_t ep0_setup[8];    /* the request */

/* Each request that isn't stalled ends with one of these */
void ep0_end(void);             /* send what came through ep0_put*() since ep0_begin() */
void ep0_data_in(uint16_t len); /* send len bytes that are in DWC3_DMA_EP0_DATA already */
void ep0_receive_page(void);    /* take a flash page from the host: hid_flash_page_received() */
void ep0_no_data(void);         /* the request has no data stage */

/* IN data stage builder: bytes past wLength are dropped */
void ep0_begin(void);
void ep0_put(uint8_t b);
void ep0_put16(uint16_t v);   /* little-endian */
void ep0_put32(uint32_t v);
void ep0_put_bytes(const uint8_t *src, uint8_t len);

#endif /* USB_HID_H */
