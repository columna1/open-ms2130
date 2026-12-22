/* SPDX-License-Identifier: MIT */
#include "flash_update.h"
#include "spi_flash.h"

/*
 * MS2130S image in flash: 48-byte header, 96 KB code, header and code checksums (big endian).
 * The header magic decides whether the mask ROM may boot it, so it is cleared at every boot
 * and only written back once a whole image with matching checksums has been programmed.
 */
#define HEADER_LEN   0x30u
#define MAGIC0       0x3Cu
#define MAGIC1       0xC3u
#define LAST_PAGE    0x0180u     /* 0x18000: last 48 code bytes, then the checksums */
#define ERASE_END    0x019000uL
#define NO_UPDATE    0xFFFFu

/* 1 = this boot cleared the flash header, so the next power-up should enter the mask ROM loader */
__xdata uint8_t trial_dbg_cleared = 0u;
static __xdata uint8_t trial_buf[SPI_UID_LEN];

/*
 * One-shot boot: the image runs from RAM, so clear its own header magic in flash before touching
 * USB. If USB never comes up, a replug finds no valid image and the ROM's USB loader (345f:0001)
 * takes over, without opening the case. Only write after reading the magic, and give up after two
 * failed writes: USB must come up even when the flash does not answer.
 */
void flash_trial_clear_header(void) {
    uint8_t seen = 0u, failed = 0u;
    for (uint8_t n = 0; n < 8u; n++) {
        spi_flash_read(0uL, trial_buf, 2u);
        if (trial_buf[0] == MAGIC0 && trial_buf[1] == MAGIC1) {
            if (failed == 2u) return;
            seen = 1u;
            trial_buf[0] = 0u;
            trial_buf[1] = 0u;
            spi_flash_write_page(0uL, trial_buf, 2u);
            if (spi_flash_error) failed++;
        } else if (seen && trial_buf[0] == 0u && trial_buf[1] == 0u) {
            trial_dbg_cleared = 1u;
            return;
        } else {
            spi_flash_read_uid(trial_buf); /* also takes the flash out of continuous-read mode */
        }
    }
}

__xdata uint16_t flash_update_next = NO_UPDATE; /* the only page the update accepts now */
__xdata uint8_t flash_update_state = FLASH_UPDATE_IDLE;
static __xdata uint16_t header_sum, code_sum;

void flash_update_abort(void) {
    flash_update_next = NO_UPDATE;
    flash_update_state = FLASH_UPDATE_IDLE;
}

/* ms213x_flash gives up on a control transfer after 300 ms, less than erasing the whole image
 * takes: erase only the header's sector now, the others just before their first page. */
void flash_update_begin(void) {
    flash_update_next = NO_UPDATE;
    header_sum = 0u;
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
        if (buf[0] != MAGIC0 || buf[1] != MAGIC1) return 0u;
        for (i = 2u; i < HEADER_LEN; i++) {
            if (i < 0x0Cu || i > 0x0Fu) header_sum += buf[i];
        }
    }
    for (; i < SPI_PAGE_SIZE; i++) {
        if (page == LAST_PAGE && i == HEADER_LEN) {
            return buf[0x30] == (uint8_t)(header_sum >> 8) && buf[0x31] == (uint8_t)header_sum
                && buf[0x32] == (uint8_t)(code_sum >> 8) && buf[0x33] == (uint8_t)code_sum;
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
    } else if (((uint8_t)page & 0x0Fu) == 0u) {
        spi_flash_sector_erase(addr);
        if (spi_flash_error) return;
    }
    if (fast) spi_flash_write_page_fast(addr, buf);
    else      spi_flash_write_page(addr, buf, SPI_PAGE_SIZE);
    if (spi_flash_error) return;
    if (page == LAST_PAGE) {
        buf[0] = MAGIC0;
        buf[1] = MAGIC1;
        spi_flash_write_page(0uL, buf, 2u);
        if (!spi_flash_error) flash_update_state = FLASH_UPDATE_DONE;
        return;
    }
    flash_update_next = page + 1u;
    flash_update_state = FLASH_UPDATE_ACTIVE;
}
