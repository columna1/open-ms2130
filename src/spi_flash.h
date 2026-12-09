/* SPDX-License-Identifier: MIT */
#ifndef SPI_FLASH_H
#define SPI_FLASH_H

#include <stdint.h>

#define SPI_PAGE_SIZE 256
#define SPI_UID_LEN   16u

void spi_flash_init(void);
void spi_flash_read(uint32_t addr, __xdata uint8_t *buf, uint16_t len);
void spi_flash_write_page(uint32_t addr, const __xdata uint8_t *buf, uint16_t len);
void spi_flash_chip_erase(void);
uint8_t spi_flash_read_uid(__xdata uint8_t *uid); /* SPI_UID_LEN bytes */
uint8_t spi_flash_raw_read(const __xdata uint8_t *out, uint8_t nout, uint8_t skip,
                           __xdata uint8_t *in, uint8_t nin);

#endif /* SPI_FLASH_H */
