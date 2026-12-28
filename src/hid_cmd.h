/* SPDX-License-Identifier: MIT */
#ifndef HID_CMD_H
#define HID_CMD_H

#include <stdint.h>

/* hid_cmd.c: what the HID interface can do. usb_hid.c calls these when a request to the interface comes in */
#define HID_REPORT_LEN 8u

extern __xdata char hid_serial[];       /* USB serial number: the SPI flash's 128-bit unique ID as 32 hex digits, or
                                         * "00000001" without one */
void    hid_init(void);                 /* reads that ID, so before the host can ask for it */
void    hid_bus_reset(void);
void    hid_report_received(void);      /* SET_REPORT: carries the command out */
void    hid_send_report(void);          /* GET_REPORT: the last command's answer */
uint8_t hid_flash_request(void);        /* a vendor request (FLASH_REQ_*). 0 = stall it */
void    hid_flash_page_received(void);
extern __bit hid_reload_now;            /* 1 = the host has read the answer to HID_OP_RELOAD: time to go. A bit, because
                                         * usb_hid_poll() looks at it on every pass */

#endif /* HID_CMD_H */
