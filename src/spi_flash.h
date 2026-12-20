/* SPDX-License-Identifier: MIT */
#ifndef SPI_FLASH_H
#define SPI_FLASH_H

#include <stdint.h>

#define SPI_PAGE_SIZE 256
#define SPI_UID_LEN   16u

/* Link a separate SDCC copy for early boot and USB firmware recovery. */
#ifdef RESCUE_SPI
#define spi_flash_init rescue_spi_flash_init
#define spi_flash_read rescue_spi_flash_read
#define spi_flash_write_page rescue_spi_flash_write_page
#define spi_flash_chip_erase rescue_spi_flash_chip_erase
#define spi_flash_sector_erase rescue_spi_flash_sector_erase
#define spi_flash_block_erase rescue_spi_flash_block_erase
#define spi_flash_read_jedec rescue_spi_flash_read_jedec
#define spi_flash_read_uid rescue_spi_flash_read_uid
#define spi_flash_raw_read rescue_spi_flash_raw_read
#endif

void spi_flash_init(void);
void spi_flash_read(uint32_t addr, __xdata uint8_t *buf, uint16_t len);
void spi_flash_write_page(uint32_t addr, const __xdata uint8_t *buf, uint16_t len);
void spi_flash_chip_erase(void);
void spi_flash_sector_erase(uint32_t addr); /* 4 KB sector containing addr */
void spi_flash_block_erase(uint32_t addr);  /* 64 KB block containing addr */
void spi_flash_read_jedec(__xdata uint8_t *id); /* 3 bytes: manufacturer, type, capacity (log2 bytes) */
uint8_t spi_flash_read_uid(__xdata uint8_t *uid); /* SPI_UID_LEN bytes */
uint8_t spi_flash_raw_read(const __xdata uint8_t *out, uint8_t nout, uint8_t skip,
                           __xdata uint8_t *in, uint8_t nin);

#endif /* SPI_FLASH_H */
