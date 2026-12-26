/* SPDX-License-Identifier: MIT */
#include "spi_flash.h"
#include "ms2130_regs.h"
#include "usb_hid.h"

/*
 * Hardware SPI NOR flash driver for MS2130 (25-series SPI flash):
 *   - CS#  : P2.2 (SFR bit 0xA2, 0 = active, 1 = idle)
 *   - Data : SFR 0xC9 (SPIDAT)
 *   - Done : SFR 0xC8 bit 7 (SPIF = bit 0xCF, write 1 to clear)
 *   - Mode : SFR 0xCA bits 7:6 cleared for 1-byte transfer mode
 *   - Mux  : XDATA 0xF01F = 0x10
 */

#define SPI_OUT_MASK        ((1u << 4) | (1u << 3) | (1u << 2))
#define SPI_IN_MASK         (1u << 5)

/* Standard JEDEC 25-series SPI NOR flash opcodes */
#define SPI_CMD_PAGE_PROG   0x02u
#define SPI_CMD_READ_DATA   0x03u
#define SPI_CMD_READ_SR     0x05u
#define SPI_CMD_WRITE_EN    0x06u
#define SPI_CMD_CHIP_ERASE  0xC7u
#define SPI_CMD_SECTOR_ERASE 0x20u /* 4 KB */
#define SPI_CMD_BLOCK_ERASE 0xD8u  /* 64 KB */
#define SPI_CMD_READ_JEDEC  0x9Fu
#define SPI_CMD_READ_UID    0x4Bu
#define SPI_SR_WIP          0x01u

#ifdef BOARD_MS2130S
/*
 * The S build must reach USB with a flash that does not answer, so every wait is bounded. After
 * an error the rest of that operation returns at once, the next one starts afresh.
 * The S CPU clock is not known: allow far more polls than a 4 KB erase (up to ~0.4 s) can need.
 * A ready or busy flash never answers 0xFF, that is an open bus.
 */
#define SPI_BUSY_POLLS     500000uL
#define SPI_NO_ANSWER      255u
__xdata uint8_t spi_flash_error = 0u;
static __xdata uint8_t spi_erasing = 0u;   /* spi_flash_erase_start() not finished yet */
static void spi_op_begin(void);
#define SPI_OP_BEGIN()     spi_op_begin()
#else
#define SPI_OP_BEGIN()     SPICFG &= 0x3F
#endif

/* Runs for every byte of a firmware update. The timeout counts in __data like delay_10us(): in XDATA it would be
 * written back on every pass, depending on the compiler's version and flags */
static uint8_t spi_xfer(uint8_t out) {
    __data uint8_t i = 0u, left = 0u;       /* 256 * 256 polls */
#ifdef BOARD_MS2130S
    if (spi_flash_error) return 0xFF;
#endif
    SPIDAT = out;
    do {
        do {
            if (SPIF) {
                SPIF = 1; /* write-1-to-clear (SETB 0xCF) */
                return SPIDAT;
            }
        } while (--i);
    } while (--left);
#ifdef BOARD_MS2130S
    spi_flash_error = 1u;
#endif
    return 0xFF;
}

/* Select the flash and send an opcode */
static void spi_begin(uint8_t op) {
    SPI_CS = 0;
    spi_xfer(op);
}

/* The same with a 24-bit address */
static void spi_begin_addr(uint8_t op, uint32_t addr) {
    spi_begin(op);
    spi_xfer((uint8_t)(addr >> 16));
    spi_xfer((uint8_t)(addr >> 8));
    spi_xfer((uint8_t)addr);
}

/* Clock in len bytes and end the transaction */
static void spi_read_end(__xdata uint8_t *buf, uint16_t len) {
    while (len--) {
        *buf++ = spi_xfer(0xFF);
        if (!((uint8_t)len & 0x0Fu)) usb_hid_drain_long();
    }
    SPI_CS = 1;
}

#ifdef BOARD_MS2130S
static void spi_wait_busy(void) {
    static __xdata uint32_t polls;
    uint8_t st, silent = 0u;
    for (polls = 0uL; polls < SPI_BUSY_POLLS; polls++) {
        usb_hid_drain_long();   /* an erase takes far longer than a video stream's events can wait */
        spi_begin(SPI_CMD_READ_SR);
        st = spi_xfer(0xFF);
        SPI_CS = 1;
        if (spi_flash_error) return;
        if (!(st & SPI_SR_WIP)) return;
        silent = (st == 0xFFu) ? silent + 1u : 0u;
        if (silent == SPI_NO_ANSWER) break;
    }
    spi_flash_error = 1u;
}

/* An operation during a background erase waits for the erase first */
static void spi_op_begin(void) {
    spi_flash_error = 0u;
    SPICFG &= 0x3F;
    if (spi_erasing) {
        spi_erasing = 0u;
        spi_wait_busy();
        spi_flash_error = 0u;
    }
}

/* End a program or erase command and wait until the flash has done it */
static void spi_end_busy(void) {
    SPI_CS = 1;
    spi_wait_busy();
}
#else
/* End a program or erase command and wait until the flash has done it */
static void spi_end_busy(void) {
    uint8_t st;
    SPI_CS = 1;
    do {
        usb_hid_drain_long();   /* an erase takes far longer than a video stream's events can wait */
        spi_begin(SPI_CMD_READ_SR);
        st = spi_xfer(0xFF);
        SPI_CS = 1;
    } while (st & SPI_SR_WIP);
}
#endif

static void spi_write_enable(void) {
    spi_begin(SPI_CMD_WRITE_EN);
    SPI_CS = 1;
}

void spi_flash_init(void) {
    REG_SPI_MUX = 0x00;
    P3 = (uint8_t)((P3 | SPI_IN_MASK) & ~SPI_OUT_MASK);
    P2 |= SPI_OUT_MASK;
    REG_SPI_MUX = 0x10;
    SPI_CTRL2 = (uint8_t)((SPI_CTRL2 & 0xBFu) | 0xD0u);
    SPICFG &= 0x3F; /* single-byte SPI mode */
    SPICON = 0xC0;  /* enable hardware SPI & clear SPIF */
    SPI_CS = 1;
}

void spi_flash_read(uint32_t addr, __xdata uint8_t *buf, uint16_t len) {
    SPI_OP_BEGIN();
    spi_begin_addr(SPI_CMD_READ_DATA, addr);
    spi_read_end(buf, len);
}

void spi_flash_write_page(uint32_t addr, const __xdata uint8_t *buf, uint16_t len) {
    SPI_OP_BEGIN();
    while (len) {
        spi_write_enable();
        spi_begin_addr(SPI_CMD_PAGE_PROG, addr);
        /* Never cross a 256-byte NOR flash page boundary in one PP command */
        do {
            spi_xfer(*buf++);
            addr++;
            len--;
            if (!((uint8_t)addr & 0x0Fu)) usb_hid_drain_long();   /* a full page is 256 bytes in a row */
        } while (len && (uint8_t)addr != 0u);
        spi_end_busy();
    }
}

#ifdef BOARD_MS2130S
/* SPICFG bits 7:6 make SPIDAT a queue: four writes start one 32-bit transfer, then SPIF rises
 * once and four reads return the answer. Opcode and address still go out byte by byte, with the
 * queue switched on inside the transaction. Stock toggles SPI_CTRL2 bit 6 at both switches. */
static void spi_queue(uint8_t on) {
    if (on) SPICFG |= 0xC0;
    else    SPICFG &= 0x3F;
    SPI_CTRL2 &= 0xBFu;
    SPI_CTRL2 |= 0xD0u;
}

static void spi_queue_wait(void) {
    for (uint16_t t = 0; t < 30000u; t++) {
        if (SPIF) {
            SPICON = 0xC0;
            return;
        }
    }
    spi_flash_error = 1u;
}

static void spi_page_cmd(uint8_t op, uint32_t addr) {
    spi_begin_addr(op, addr);
    spi_queue(1u);
}

void spi_flash_read_page_fast(uint32_t addr, __xdata uint8_t *buf) {
    SPI_OP_BEGIN();
    spi_page_cmd(SPI_CMD_READ_DATA, addr);
    for (uint8_t n = 64u; n != 0u && !spi_flash_error; n--) {
        SPIDAT = 0xFF;
        SPIDAT = 0xFF;
        SPIDAT = 0xFF;
        SPIDAT = 0xFF;
        spi_queue_wait();
        *buf++ = SPIDAT;
        *buf++ = SPIDAT;
        *buf++ = SPIDAT;
        *buf++ = SPIDAT;
    }
    SPI_CS = 1;
    spi_queue(0u);
}

void spi_flash_write_page_fast(uint32_t addr, const __xdata uint8_t *buf) {
    SPI_OP_BEGIN();
    spi_write_enable();
    spi_page_cmd(SPI_CMD_PAGE_PROG, addr);
    for (uint8_t n = 64u; n != 0u && !spi_flash_error; n--) {
        SPIDAT = *buf++;
        SPIDAT = *buf++;
        SPIDAT = *buf++;
        SPIDAT = *buf++;
        spi_queue_wait();
    }
    SPI_CS = 1;
    spi_queue(0u);
    spi_wait_busy();
}
#endif

void spi_flash_chip_erase(void) {
    SPI_OP_BEGIN();
    spi_write_enable();
    spi_begin(SPI_CMD_CHIP_ERASE);
    spi_end_busy();
}

#ifdef BOARD_MS2130S
/* Sector erase without the wait, which can take longer than the main loop should stand still */
void spi_flash_erase_start(uint32_t addr) {
    SPI_OP_BEGIN();
    spi_write_enable();
    spi_begin_addr(SPI_CMD_SECTOR_ERASE, addr);
    SPI_CS = 1;
    spi_erasing = 1u;
}

uint8_t spi_flash_erase_busy(void) {
    uint8_t st;
    if (!spi_erasing) return 0u;
    spi_begin(SPI_CMD_READ_SR);
    st = spi_xfer(0xFF);
    SPI_CS = 1;
    if (!spi_flash_error && (st & SPI_SR_WIP)) return 1u;
    spi_erasing = 0u;
    return 0u;
}
#endif

static void spi_erase_cmd(uint8_t op, uint32_t addr) {
    SPI_OP_BEGIN();
    spi_write_enable();
    spi_begin_addr(op, addr);
    spi_end_busy();
}

void spi_flash_sector_erase(uint32_t addr) {
    spi_erase_cmd(SPI_CMD_SECTOR_ERASE, addr);
}

void spi_flash_block_erase(uint32_t addr) {
    spi_erase_cmd(SPI_CMD_BLOCK_ERASE, addr);
}

void spi_flash_read_jedec(__xdata uint8_t *id) {
    SPI_OP_BEGIN();
    spi_begin(SPI_CMD_READ_JEDEC);
    spi_read_end(id, 3u);
}

uint8_t spi_flash_is_filled(const __xdata uint8_t *buf, uint8_t len, uint8_t v) {
    while (len--) {
        if (*buf++ != v) return 0u;
    }
    return 1u;
}

/*
 * The mask ROM may leave the flash in quad/dual "continuous read" (XIP) mode, in which the
 * first byte of the next CS cycle is taken as address/mode bits instead of an opcode. Clock
 * 0xFF bytes in one CS cycle to drop out of it (Winbond/GigaDevice/XMC "mode bit reset").
 */
static void spi_mode_reset(void) {
    SPI_CS = 0;
    for (uint8_t i = 0; i < 8u; i++) {
        spi_xfer(0xFF);
    }
    SPI_CS = 1;
}

/*
 * Read-only raw SPI transaction for debugging (HID 0xDA): sends out[0..nout-1], clocks `skip`
 * bytes, then reads nin bytes. Only allowlisted ID/status/SFDP opcodes are accepted.
 */
uint8_t spi_flash_raw_read(const __xdata uint8_t *out, uint8_t nout, uint8_t skip,
                           __xdata uint8_t *in, uint8_t nin) {
    uint8_t op = out[0];
    if (nout == 0u || nout > 5u) return 0u;
    if (op != 0x9Fu && op != 0x4Bu && op != 0x5Au && op != 0x90u && op != 0x05u
        && op != 0x35u && op != 0x15u && op != 0xABu && op != 0xFFu) {
        return 0u;
    }
    SPI_OP_BEGIN();
    SPI_CS = 0;
    for (uint8_t i = 0; i < nout; i++) spi_xfer(out[i]);
    while (skip--) spi_xfer(0xFF);
    spi_read_end(in, nin);
    return 1u;
}

/*
 * Read the factory-programmed Unique ID: 0x4B, three address bytes, one dummy byte, then
 * SPI_UID_LEN bytes. The address bytes MUST be 0x00: Zbit parts (JEDEC 5E 60 14, seen on
 * MS2130 sticks) treat them as an offset into a 128-bit UID area and return all-0x00 for
 * 0xFFFFFF; Winbond/GigaDevice treat the same 4 bytes as don't-care dummies. 64-bit-UID
 * parts return padding after byte 8, which is still stable per chip.
 * Returns 0 if the part answered all-0x00 or all-0xFF (no UID support / not wired).
 */
static uint8_t spi_read_uid_once(__xdata uint8_t *uid) {
    spi_begin_addr(SPI_CMD_READ_UID, 0uL);
    spi_xfer(0xFF); /* dummy */
    spi_read_end(uid, SPI_UID_LEN);
    return (!spi_flash_is_filled(uid, SPI_UID_LEN, 0xFFu) && !spi_flash_is_filled(uid, SPI_UID_LEN, 0x00u)) ? 1u : 0u;
}

uint8_t spi_flash_read_uid(__xdata uint8_t *uid) {
    SPI_OP_BEGIN();
    spi_mode_reset();
    if (spi_read_uid_once(uid)) return 1u;
    return spi_read_uid_once(uid);
}
