/* SPDX-License-Identifier: MIT */
#include "flash_update.h"
#include "flash_image.h"
#include "trial_boot.h"
#include "spi_flash.h"
#include "restart.h"

/*
 * Firmware update of the MS2130S and MS2131S. The header's magic decides whether the mask ROM may boot the image, so it
 * is only written when a whole new image with matching checksums has been programmed.
 */
#define LAST_PAGE    0x0180u     /* 0x18000: last 48 code bytes, then the checksums */
#define ERASE_END    0x019000uL
#define NO_UPDATE    0xFFFFu

__xdata uint16_t flash_update_next = NO_UPDATE; /* the only page the update accepts now */
__xdata uint8_t flash_update_state;
static __xdata uint16_t header_sum, code_sum;

void flash_update_abort(void) {
    flash_update_next = NO_UPDATE;
    flash_update_state = FLASH_UPDATE_IDLE;
}

/* ms213x_flash gives up on a control transfer after 300 ms, less than erasing the whole image
 * takes: erase only the header's sector now, the others just before their first page. */
void flash_update_begin(void) {
    flash_trial_stop();                 /* the header is the new image's business now */
    restart_usb_works();                /* and a hang of this program must not clear it */
    flash_update_next = NO_UPDATE;
    code_sum = 0u;
    flash_update_state = FLASH_UPDATE_FAILED;
    spi_flash_sector_erase(0uL);
    if (spi_flash_error) return;
    flash_update_next = 0u;
    flash_update_state = FLASH_UPDATE_ACTIVE;
}

/* Add a page to the running checksums. Returns 0 if its magic or checksums are wrong. */
static uint8_t page_check(uint16_t page, const __xdata uint8_t *buf) {
    uint16_t i = 0u;
    if (page == 0u) {
        if (!flash_magic_ok(buf)) return 0u;
        header_sum = flash_header_checksum(buf);
        i = FLASH_HEADER_LEN;
    }
    for (; i < SPI_PAGE_SIZE; i++) {
        if (page == LAST_PAGE && i == FLASH_HEADER_LEN) {
            return buf[FLASH_HEADER_LEN] == (uint8_t)(header_sum >> 8) && buf[FLASH_HEADER_LEN + 1u] == (uint8_t)header_sum
                && buf[FLASH_HEADER_LEN + 2u] == (uint8_t)(code_sum >> 8) && buf[FLASH_HEADER_LEN + 3u] == (uint8_t)code_sum;
        }
        code_sum += buf[i];
    }
    return 1u;
}

void flash_update_page(uint32_t addr, __xdata uint8_t *buf, uint16_t len, uint8_t fast) {
    uint16_t page = flash_update_next;

    if (addr >= ERASE_END) { /* not part of the image */
        spi_flash_write_page(addr, buf, len);
        return;
    }
    /* Anything but the next whole page ends the update, without the magic. The host has to
       start over with an erase. */
    flash_update_next = NO_UPDATE;
    flash_update_state = FLASH_UPDATE_FAILED;
    if (page == NO_UPDATE || len != SPI_PAGE_SIZE || addr != ((uint32_t)page << 8)) return;
    if (!page_check(page, buf)) return;
    if (page == 0u) {
        buf[0] = 0xFFu;
        buf[1] = 0xFFu;
        if (flash_mark_ok(buf)) {             /* a backup of a running card: a trial of its own again */
            buf[FLASH_MARK_AT] = 0xFFu;
            buf[FLASH_MARK_AT + 1u] = 0xFFu;
        }
    } else if (((uint8_t)page & 0x0Fu) == 0u) {
        spi_flash_sector_erase(addr);
        if (spi_flash_error) return;
    }
    if (fast) spi_flash_write_page_fast(addr, buf);
    else      spi_flash_write_page(addr, buf, SPI_PAGE_SIZE);
    if (spi_flash_error) return;
    if (page == LAST_PAGE) {
        buf[0] = FLASH_MAGIC0;
        buf[1] = FLASH_MAGIC1;
        spi_flash_write_page(0uL, buf, 2u);
        if (!spi_flash_error) flash_update_state = FLASH_UPDATE_DONE;
        return;
    }
    flash_update_next = page + 1u;
    flash_update_state = FLASH_UPDATE_ACTIVE;
}
