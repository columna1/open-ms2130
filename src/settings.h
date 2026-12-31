/* SPDX-License-Identifier: MIT */
#ifndef SETTINGS_H
#define SETTINGS_H

#include <stdint.h>

/*
 * Reserve whole 64 KiB erase blocks for firmware. Put settings and EDID
 * in the first two 4 KiB sectors after those blocks.
 */
#ifdef BOARD_MS2130S
#define SETTINGS_FLASH_ADDR   0x020000uL
#define SETTINGS_MIN_CAPACITY 0x12u
#else
#define SETTINGS_FLASH_ADDR   0x010000uL
#define SETTINGS_MIN_CAPACITY 0x11u
#endif
#define SETTINGS_UNSET        0xFFu   /* field not saved: firmware uses its compiled-in default */

/* Field indexes (payload byte offsets). Never renumber: they are the on-flash layout. */
#define SETTING_LOW_LATENCY   0u      /* 0 = double-buffer tear-free, 1 = single-buffer FRC, 2 = and every other latency option on */
#define SETTING_PILLARBOX     1u      /* VID_ASPECT_*: 0 stretch, 1 pillarbox, 2 native on MS2130/MS2131 */
#define SETTING_FORCE_USB2    2u      /* 1 = connect High-Speed only (USB 2.0 testing); boot-time */
#define SETTING_HPD_ON_STREAM 3u      /* 1 = HPD high only while a UVC/UAC stream is open, 0 = always */
#define SETTING_FIT           4u      /* 0 = over-budget inputs show OUT OF RANGE, 1 = fit them (default) */
#define SETTING_FIRST_COPY    5u      /* 0 = no first-copy search, 1 = search (default) */
#define SETTING_HDR           6u      /* MS2131: 1 = pass the monitor's HDR support on to the source */
#define SETTING_OUT_LEVEL     7u      /* MS2131 output jack level, 0..0x7F (codec.h); not a boolean */
#define SETTING_FAST_SDRAM    8u      /* 1 = SDRAM at 282 MHz if the chip passes the boot test, 0 = never above 210 (default) */
#define SETTING_FAST_USB      9u      /* 1 = USB bus clock at 320 MHz for 2560x1440 with low latency, 0 = 250 (default) */
#define SETTING_LINE_IN       10u     /* MS2131S: 1 = line-in jack mixed into the USB audio, 0 = not (default) */
#define SETTINGS_NUM_FIELDS   12u

/* settings_state() */
#define SETTINGS_ST_DISABLED  0u      /* no usable flash above 64 KB: store never touched */
#define SETTINGS_ST_EMPTY     1u      /* no valid record: compiled-in defaults */
#define SETTINGS_ST_LOADED    2u      /* a valid record was loaded */

/* settings_set() / settings_reset() results */
#define SETTINGS_OK           0u
#define SETTINGS_ERR_DISABLED 1u
#define SETTINGS_ERR_WRITE    2u
#define SETTINGS_ERR_FIELD    3u

/* Read the store (needs only spi_flash_init(); call before usb_hid_init(), which reads
 * SETTING_FORCE_USB2). settings_apply() applies the rest after video_init()/audio_init(). */
void    settings_init(void);
void    settings_apply(void);
uint8_t settings_get(uint8_t field);              /* saved value or SETTINGS_UNSET */
uint8_t settings_set(uint8_t field, uint8_t val); /* persist one field (SETTINGS_UNSET clears it) */
uint8_t settings_reset(void);                     /* clear every saved field */
uint8_t settings_state(void);
uint16_t settings_slots_used(void);
uint8_t settings_flash_capacity(void);            /* JEDEC capacity byte read at boot */

/* CRC-16/CCITT-FALSE: start with crc = 0xFFFF, chain calls to cover more than 255 bytes */
uint16_t settings_crc16(uint16_t crc, const __xdata uint8_t *p, uint8_t n);

#endif /* SETTINGS_H */
