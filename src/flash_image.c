/* SPDX-License-Identifier: MIT */
#include "flash_image.h"

uint16_t flash_header_checksum(const __xdata uint8_t *p) {
    uint16_t sum = 0u;
    for (uint8_t i = 2u; i < FLASH_HEADER_LEN; i++) {
        if ((i & 0xFCu) != FLASH_MARK_AT) sum += p[i];
    }
    return sum;
}
