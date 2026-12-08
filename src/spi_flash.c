/* SPDX-License-Identifier: MIT */
#include "spi_flash.h"
#include "ms2130_regs.h"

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
#define SPI_SR_WIP          0x01u

static uint8_t spi_xfer(uint8_t out) {
    SPIDAT = out;
    for (uint16_t t = 0; t < 30000u; t++) {
        if (SPIF) {
            SPIF = 1; /* write-1-to-clear (SETB 0xCF) */
            return SPIDAT;
        }
    }
    return 0xFF;
}

static void spi_wait_busy(void) {
    uint8_t st;
    do {
        SPI_CS = 0;
        spi_xfer(SPI_CMD_READ_SR);
        st = spi_xfer(0xFF);
        SPI_CS = 1;
    } while (st & SPI_SR_WIP);
}

static void spi_write_enable(void) {
    SPI_CS = 0;
    spi_xfer(SPI_CMD_WRITE_EN);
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
    SPICFG &= 0x3F;
    SPI_CS = 0;
    spi_xfer(SPI_CMD_READ_DATA);
    spi_xfer((uint8_t)(addr >> 16));
    spi_xfer((uint8_t)(addr >> 8));
    spi_xfer((uint8_t)(addr & 0xFF));
    for (uint16_t i = 0; i < len; i++) {
        buf[i] = spi_xfer(0xFF);
    }
    SPI_CS = 1;
}

void spi_flash_write_page(uint32_t addr, const __xdata uint8_t *buf, uint16_t len) {
    uint16_t done = 0;
    SPICFG &= 0x3F;
    while (done < len) {
        /* Never cross a 256-byte NOR flash page boundary in one PP command */
        uint16_t page_rem = (uint16_t)(SPI_PAGE_SIZE - (addr & 0xFFu));
        uint16_t chunk = (uint16_t)(len - done);
        if (chunk > page_rem) chunk = page_rem;

        spi_write_enable();
        SPI_CS = 0;
        spi_xfer(SPI_CMD_PAGE_PROG);
        spi_xfer((uint8_t)(addr >> 16));
        spi_xfer((uint8_t)(addr >> 8));
        spi_xfer((uint8_t)(addr & 0xFF));
        for (uint16_t i = 0; i < chunk; i++) {
            spi_xfer(buf[done + i]);
        }
        SPI_CS = 1;
        spi_wait_busy();

        addr += chunk;
        done += chunk;
    }
}

void spi_flash_chip_erase(void) {
    SPICFG &= 0x3F;
    spi_write_enable();
    SPI_CS = 0;
    spi_xfer(SPI_CMD_CHIP_ERASE);
    SPI_CS = 1;
    spi_wait_busy();
}
