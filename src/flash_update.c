/* SPDX-License-Identifier: MIT */
#include "flash_update.h"
#include "spi_flash.h"
#include "restart.h"

/* How far writing the header back has got, see flash_trial_poll() */
__xdata uint8_t trial_dbg_state;

#if defined(HAS_TRIAL_BOOT) || defined(BOARD_MS2130S)   /* the S boards' firmware update needs some of it */
/*
 * Image in flash: 48-byte header, code (96 KB on the MS2130S), header and code checksums (big endian).
 * The header magic decides whether the mask ROM may boot it. It is written when a whole new image
 * with matching checksums has been programmed. The image's first boot clears it, and writes it back
 * with a mark (FLASH_MARK_AT) when USB has proven to work. An image with the mark is left alone.
 */
#ifdef BOARD_MS2130S
#define LAST_PAGE    0x0180u     /* 0x18000: last 48 code bytes, then the checksums */
#define ERASE_END    0x019000uL
#define NO_UPDATE    0xFFFFu
#define SUMS_AT      (((uint32_t)LAST_PAGE << 8) + FLASH_HEADER_LEN)
#else                            /* behind the code, whose length is in the header */
#define SUMS_AT      (uint16_t)(((uint16_t)trial_hdr[2] << 8 | trial_hdr[3]) + FLASH_HEADER_LEN)
#define spi_flash_read_page_fast(addr, buf)  spi_flash_read(addr, buf, SPI_PAGE_SIZE)
#define spi_flash_write_page_fast(addr, buf) spi_flash_write_page(addr, buf, SPI_PAGE_SIZE)
#endif

static __xdata uint8_t trial_buf[SPI_PAGE_SIZE];
static __xdata uint8_t trial_ticks, trial_page;

/* Is this the start of an image that the ROM boots? Has it had USB working? */
#define magic_ok(p) ((p)[0] == FLASH_MAGIC0 && (p)[1] == FLASH_MAGIC1)
#define mark_ok(p)  ((p)[FLASH_MARK_AT] == FLASH_MARK0 && (p)[FLASH_MARK_AT + 1u] == FLASH_MARK1)

/* Over the old one: 00 00 in any state of the flash, a valid one only after an erase */
static void write_magic(uint8_t m0, uint8_t m1) {
    trial_buf[0] = m0;
    trial_buf[1] = m1;
    spi_flash_write_page(0uL, trial_buf, 2u);
}

/* The header's checksum: all of it but the magic and bytes 0x0C to 0x0F (the mark) */
static uint16_t header_checksum(const __xdata uint8_t *p) {
    uint16_t sum = 0u;
    for (uint8_t i = 2u; i < FLASH_HEADER_LEN; i++) {
        if ((i & 0xFCu) != FLASH_MARK_AT) sum += p[i];
    }
    return sum;
}

/* Once a host has kept the device configured for TRIAL_TICKS, USB works: note it for the watchdog's restart, and if this
 * boot has cleared the header, flash_trial_poll() makes the image bootable again */
#define TRIAL_TICKS  30u     /* ~3 s */
void flash_trial_tick(uint8_t configured) {
    if (trial_ticks >= TRIAL_TICKS) return;
    if (!configured) trial_ticks = 0u;
    else if (++trial_ticks >= TRIAL_TICKS) {
        restart_usb_works();
        if (trial_dbg_state != TRIAL_WAIT) return;
        trial_page = 0u;
        trial_dbg_state = TRIAL_CHECK;
    }
}

#endif

#ifdef HAS_TRIAL_BOOT
/* 1 = this boot cleared the flash header */
__xdata uint8_t trial_dbg_cleared;
static __xdata uint8_t trial_hdr[FLASH_HEADER_LEN];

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
        if (magic_ok(trial_buf)) {
            if (failed == 2u) return;
            if (why != RESTART_HUNG && (why != RESTART_COLD || mark_ok(trial_buf))) return;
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
    return 1u;
}

/* The header has no copy in RAM: take it from flash if its checksum is right */
static uint8_t trial_load_header(void) {
    uint16_t sum;
    spi_flash_read(0uL, trial_hdr, FLASH_HEADER_LEN);
    if (spi_flash_error) return 0u;
    sum = header_checksum(trial_hdr);
    spi_flash_read(SUMS_AT, trial_buf, 2u);
    return !spi_flash_error && trial_hdr[0] == 0u && trial_hdr[1] == 0u
        && trial_buf[0] == (uint8_t)(sum >> 8) && trial_buf[1] == (uint8_t)sum;
}

void flash_trial_poll(void) {
    if (trial_dbg_state < TRIAL_CHECK || trial_dbg_state > TRIAL_WRITE) return;
    if (trial_dbg_state == TRIAL_ERASE) {
        if (spi_flash_erase_busy()) return;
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
#endif   /* HAS_TRIAL_BOOT */

#ifdef BOARD_MS2130S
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
    trial_dbg_state = TRIAL_OFF;        /* the header is the new image's business now */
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
        if (!magic_ok(buf)) return 0u;
        header_sum = header_checksum(buf);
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
        if (mark_ok(buf)) {             /* a backup of a running card: a trial of its own again */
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
        write_magic(FLASH_MAGIC0, FLASH_MAGIC1);
        if (!spi_flash_error) flash_update_state = FLASH_UPDATE_DONE;
        return;
    }
    flash_update_next = page + 1u;
    flash_update_state = FLASH_UPDATE_ACTIVE;
}
#else
/* The host erases the image to write a new one: the header is that one's business now */
void flash_trial_stop(void) {
    trial_dbg_state = TRIAL_OFF;
}
#endif
