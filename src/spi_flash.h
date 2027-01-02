/* SPDX-License-Identifier: MIT */
#ifndef SPI_FLASH_H
#define SPI_FLASH_H

#include <stdint.h>

#define SPI_PAGE_SIZE 256
#define SPI_UID_LEN   16u

/* The last operation got no answer from the flash, or the flash stayed busy. A bit, because it is read for every byte */
extern __bit spi_flash_error;
#ifdef BOARD_MS2130S
/* Whole-page transfers through the controller's 4-byte queue, like stock */
void spi_flash_read_page_fast(uint32_t addr, __xdata uint8_t *buf);
void spi_flash_write_page_fast(uint32_t addr, const __xdata uint8_t *buf);
#endif

void spi_flash_init(void);
void spi_flash_read(uint32_t addr, __xdata uint8_t *buf, uint16_t len);
void spi_flash_write_page(uint32_t addr, const __xdata uint8_t *buf, uint16_t len);
void spi_flash_chip_erase(void);
void spi_flash_sector_erase(uint32_t addr); /* 4 KB sector containing addr */
void spi_flash_erase_start(uint32_t addr);  /* the same in the background */
uint8_t spi_flash_erase_busy(void);
void spi_flash_block_erase(uint32_t addr);  /* 64 KB block containing addr */
void spi_flash_read_jedec(__xdata uint8_t *id); /* 3 bytes: manufacturer, type, capacity (log2 bytes) */
uint8_t spi_flash_read_uid(__xdata uint8_t *uid); /* SPI_UID_LEN bytes */
uint8_t spi_flash_is_filled(const __xdata uint8_t *buf, uint8_t len, uint8_t v); /* 1 = every byte is v (0xFF: erased) */
uint8_t spi_flash_raw_read(const __xdata uint8_t *out, uint8_t nout, uint8_t skip,
                           __xdata uint8_t *in, uint8_t nin);

#endif /* SPI_FLASH_H */
