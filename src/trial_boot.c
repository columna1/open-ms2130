/* SPDX-License-Identifier: MIT */
/* Trial boot of a new image. A release is built without this file (Makefile) */
#include "trial_boot.h"
#include "flash_image.h"
#include "spi_flash.h"
#include "restart.h"
#include "usb_hid.h"

#ifdef BOARD_MS2130S
#define SUMS_AT      (0x018000uL + FLASH_HEADER_LEN)
#else                            /* behind the code, whose length is in the header */
#define SUMS_AT      (uint16_t)(((uint16_t)trial_hdr[2] << 8 | trial_hdr[3]) + FLASH_HEADER_LEN)
#define spi_flash_read_page_fast(addr, buf)  spi_flash_read(addr, buf, SPI_PAGE_SIZE)
#define spi_flash_write_page_fast(addr, buf) spi_flash_write_page(addr, buf, SPI_PAGE_SIZE)
#endif

__xdata uint8_t trial_dbg_state;    /* how far writing the header back has got, see flash_trial_poll() */
__xdata uint8_t trial_dbg_cleared;  /* 1 = this boot cleared the flash header */
static __xdata uint8_t trial_buf[SPI_PAGE_SIZE], trial_hdr[FLASH_HEADER_LEN], trial_page;
static __xdata uint16_t trial_waits;

/* Over the old one: 00 00 in any state of the flash, a valid one only after an erase */
static void write_magic(uint8_t m0, uint8_t m1) {
    trial_buf[0] = m0;
    trial_buf[1] = m1;
    spi_flash_write_page(0uL, trial_buf, 2u);
}

/*
 * Trial boot of a new image: it runs from RAM, so clear its own header magic in flash before touching
 * USB. If USB never comes up, a replug finds no valid image and the ROM's USB loader (534d:2130, on the
 * MS2130S 345f:0001) takes over, without opening the case. Only write after reading the magic, and give up after two
 * failed writes: USB must come up even when the flash does not answer.
 *
 * One with the mark has passed that, and a boot must not wear the flash. If it hangs before USB has
 * worked in this run, the MS2130S's watchdog restarts it (RESTART_HUNG), and then its header is cleared as well.
 *
 * After any other restart (restart.c) a valid header stays: the program in RAM may no longer be the
 * image in flash, and then it could not write the header back. A header that this program had cleared
 * before the restart is put back as usual.
 */
void flash_trial_clear_header(uint8_t why) {
    uint8_t seen = why, failed = 0u;
    for (uint8_t n = 0; n < 8u; n++) {
        spi_flash_read(0uL, trial_buf, FLASH_MARK_AT + 2u);
        if (flash_magic_ok(trial_buf)) {
            if (failed == 2u) return;
#ifdef BOARD_MS2130S
            if (why != RESTART_HUNG)
#endif
            if (why != RESTART_COLD || flash_mark_ok(trial_buf)) return;
            seen = 1u;
            write_magic(0u, 0u);
            if (spi_flash_error) failed++;
        } else if (seen && trial_buf[0] == 0u && trial_buf[1] == 0u) {
            trial_dbg_cleared = 1u;
            trial_dbg_state = TRIAL_WAIT;
            return;
        } else {
            spi_flash_read_uid(trial_buf); /* also takes the flash out of continuous-read mode */
        }
    }
}

/*
 * Writing the header back, with the mark. The magic needs erased flash, so the first 4 KB are rewritten: the
 * header as read back and the code from RAM, after checking that flash holds the same. Between the erase and
 * the magic, which goes last, a power cut leads to the ROM loader as before. One page per main loop pass.
 */
#ifndef CODE_BYTE
#define CODE_BYTE(a) (*(const __code uint8_t *)(a))
#endif

static uint8_t trial_byte(uint8_t i) {
    if (trial_page == 0u && i < FLASH_HEADER_LEN) return trial_hdr[i];
    return CODE_BYTE((((uint16_t)trial_page << 8) | i) - FLASH_HEADER_LEN);
}

/* Put this page into trial_buf, or compare it with what is there */
static uint8_t trial_page_data(uint8_t fill) {
    uint8_t i = 0u, b;
    do {
        b = trial_byte(i);
        if (fill) trial_buf[i] = b;
        else if (trial_buf[i] != b) return 0u;
    } while (++i);
    usb_hid_drain_long();       /* that took about 1 ms */
    return 1u;
}

/* The header has no copy in RAM: take it from flash if its checksum is right */
static uint8_t trial_load_header(void) {
    uint16_t sum;
    spi_flash_read(0uL, trial_hdr, FLASH_HEADER_LEN);
    if (spi_flash_error) return 0u;
    sum = flash_header_checksum(trial_hdr);
    spi_flash_read(SUMS_AT, trial_buf, 2u);
    return !spi_flash_error && trial_hdr[0] == 0u && trial_hdr[1] == 0u
        && trial_buf[0] == (uint8_t)(sum >> 8) && trial_buf[1] == (uint8_t)sum;
}

void flash_trial_usb_works(void) {
    if (trial_dbg_state != TRIAL_WAIT) return;
    trial_page = 0u;
    trial_dbg_state = TRIAL_CHECK;
}

void flash_trial_stop(void) {
    trial_dbg_state = TRIAL_OFF;
}

void flash_trial_poll(void) {
    if (trial_dbg_state < TRIAL_CHECK || trial_dbg_state > TRIAL_WRITE) return;
    if (trial_dbg_state == TRIAL_ERASE) {
        if (spi_flash_erase_busy()) {
            /* 65,536 passes of the main loop, far longer than an erase takes. If it still runs, the next flash
             * operation waits for it, and gives up in the end as well */
            if (!++trial_waits) goto failed;
            return;
        }
        trial_hdr[0] = 0xFFu;
        trial_hdr[1] = 0xFFu;
        trial_hdr[FLASH_MARK_AT] = FLASH_MARK0;
        trial_hdr[FLASH_MARK_AT + 1u] = FLASH_MARK1;
        trial_dbg_state = TRIAL_WRITE;
        return;
    }
    if (trial_dbg_state == TRIAL_WRITE) {
        trial_page_data(1u);
        spi_flash_write_page_fast((uint32_t)trial_page << 8, trial_buf);
        if (spi_flash_error) goto failed;
    } else if (trial_page == 0u && !trial_load_header()) goto failed;
    spi_flash_read_page_fast((uint32_t)trial_page << 8, trial_buf);
    if (spi_flash_error || !trial_page_data(0u)) goto failed;
    if (++trial_page != 16u) return;
    trial_page = 0u;
    if (trial_dbg_state == TRIAL_CHECK) spi_flash_erase_start(0uL);
    else write_magic(FLASH_MAGIC0, FLASH_MAGIC1);
    if (spi_flash_error) goto failed;
    trial_dbg_state++;      /* TRIAL_ERASE, TRIAL_DONE */
    return;
failed:
    trial_dbg_state = TRIAL_FAILED;
}
