/* SPDX-License-Identifier: MIT */
#ifndef FLASH_IMAGE_H
#define FLASH_IMAGE_H

#include <stdint.h>

/*
 * The image in the flash: 48-byte header, code (96 KB on the MS2130S), header and code checksums (big endian).
 * The mask ROM only boots an image that starts with the magic.
 */
#define FLASH_HEADER_LEN 0x30u
#define FLASH_MAGIC0     0x3Cu
#define FLASH_MAGIC1     0xC3u
/* "This image has had USB working" (trial_boot.c) in the header bytes that its checksum leaves out. The stock build
 * date is there in stock images (0x14 first), FF in a new one of ours */
#define FLASH_MARK_AT    0x0Cu
#define FLASH_MARK0      0x4Fu
#define FLASH_MARK1      0x4Bu

/* Is this the start of an image that the ROM boots? Has it had USB working? */
#define flash_magic_ok(p) ((p)[0] == FLASH_MAGIC0 && (p)[1] == FLASH_MAGIC1)
#define flash_mark_ok(p)  ((p)[FLASH_MARK_AT] == FLASH_MARK0 && (p)[FLASH_MARK_AT + 1u] == FLASH_MARK1)

uint16_t flash_header_checksum(const __xdata uint8_t *p);     /* the magic and the bytes around the mark don't count */

#endif /* FLASH_IMAGE_H */
