/* SPDX-License-Identifier: MIT */
#ifndef SPI_FLASH_H
#define SPI_FLASH_H

#include <stdint.h>

#define SPI_PAGE_SIZE 256

void spi_flash_init(void);
void spi_flash_read(uint32_t addr, __xdata uint8_t *buf, uint16_t len);
void spi_flash_write_page(uint32_t addr, const __xdata uint8_t *buf, uint16_t len);
void spi_flash_chip_erase(void);

#endif /* SPI_FLASH_H */
