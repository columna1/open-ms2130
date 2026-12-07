#ifndef MS2130_REGS_H
#define MS2130_REGS_H

#include <stdint.h>

/* Standard 8051 SFRs */
__sfr  __at(0x81) SP;
__sfr  __at(0x82) DPL;
__sfr  __at(0x83) DPH;
__sfr  __at(0x87) PCON;
__sfr  __at(0x88) TCON;
__sfr  __at(0x89) TMOD;
__sfr  __at(0xA0) P2;
__sbit __at(0xA0) P2_0;
__sbit __at(0xA2) SPI_CS;   /* P2.2 = external SPI NOR flash CS# (active low) */
__sfr  __at(0xA8) IE;
__sbit __at(0xA8) EX0;      /* External Interrupt 0 = DWC3 USB3 IRQ */
__sbit __at(0xAF) EA;       /* Global Interrupt Enable */
__sfr  __at(0xB0) P3;
__sbit __at(0xB0) P3_0;
__sfr  __at(0xB1) P3_DIR;
__sbit __at(0xB1) P3_1;
__sfr  __at(0xD0) PSW;

/* Hardware SPI Controller SFRs (verified from 0xBD17 / 0xBBF6 / 0x5CF2) */
__sfr  __at(0xC7) SPI_CTRL2;
__sfr  __at(0xC8) SPICON;   /* Bit 7 (0xCF) = SPIF (write 1 to clear) */
__sbit __at(0xCF) SPIF;
__sfr  __at(0xC9) SPIDAT;   /* Hardware SPI shift/FIFO data register */
__sfr  __at(0xCA) SPICFG;   /* Bits 7:6 = 4-byte burst mode (0 = 1-byte mode) */

/* Synopsys DWC3 Register Bridge SFRs (verified from 0x38E1 / 0xA08E / 0xAFB6) */
__sfr  __at(0xD1) DWC3_REG_D0;
__sfr  __at(0xD2) DWC3_REG_D1;
__sfr  __at(0xD3) DWC3_REG_D2;
__sfr  __at(0xD4) DWC3_REG_D3;
__sfr  __at(0xD5) DWC3_REG_ADDR_L;
__sfr  __at(0xD6) DWC3_REG_ADDR_H;

/* Synopsys DWC3 DMA RAM Bridge SFRs (verified from 0x38D4 / 0x8461 / 0x91C6) */
__sfr  __at(0xD9) DWC3_MEM_D0;
__sfr  __at(0xDA) DWC3_MEM_D1;
__sfr  __at(0xDB) DWC3_MEM_D2;
__sfr  __at(0xDC) DWC3_MEM_D3;
__sfr  __at(0xDD) DWC3_MEM_ADDR_L;
__sfr  __at(0xDE) DWC3_MEM_ADDR_H;

/* Top-level Clocks, PLL1 (USB3 250MHz), USB PHY & SPI Pin Mux */
__xdata __at(0xF005) volatile uint8_t REG_CLK_USB0;
__xdata __at(0xF008) volatile uint8_t REG_CLK_SYS0;
__xdata __at(0xF00B) volatile uint8_t REG_CLK_USB1;
__xdata __at(0xF00E) volatile uint8_t REG_PLL_GATE;
__xdata __at(0xF01F) volatile uint8_t REG_SPI_MUX;
__xdata __at(0xF026) volatile uint8_t REG_PLL_PWR0;
__xdata __at(0xF027) volatile uint8_t REG_PLL_PWR1;
__xdata __at(0xF028) volatile uint8_t REG_PLL_RST;
__xdata __at(0xF030) volatile uint8_t REG_VID_ROUTE0;
__xdata __at(0xF039) volatile uint8_t REG_VID_ROUTE9;
__xdata __at(0xF082) volatile uint8_t REG_USB_MISC;

/* PLL #1 (250 MHz USB3 system PLL, base 0xD110) */
__xdata __at(0xD110) volatile uint8_t REG_PLL1_CTRL;
__xdata __at(0xD111) volatile uint8_t REG_PLL1_CFG1;
__xdata __at(0xD112) volatile uint8_t REG_PLL1_CFG2;
__xdata __at(0xD113) volatile uint8_t REG_PLL1_CFG3;
__xdata __at(0xD114) volatile uint8_t REG_PLL1_CFG4;
__xdata __at(0xD115) volatile uint8_t REG_PLL1_CFG5;
__xdata __at(0xD116) volatile uint8_t REG_PLL1_CFG6;
__xdata __at(0xD117) volatile uint8_t REG_PLL1_CFG7;
__xdata __at(0xD118) volatile uint8_t REG_PLL1_CFG8;
__xdata __at(0xD119) volatile uint8_t REG_PLL1_CFG9;
__xdata __at(0xD11A) volatile uint8_t REG_PLL1_CFGA;
__xdata __at(0xD11B) volatile uint8_t REG_PLL1_STAT;

__xdata __at(0xF12A) volatile uint8_t REG_VPLL_2A;

__xdata __at(0xF209) volatile uint8_t REG_USBPHY_09;
__xdata __at(0xF215) volatile uint8_t REG_USBPHY_15;
__xdata __at(0xF221) volatile uint8_t REG_USBPHY_21;

/* SDRAM & FRC (0xF5xx) */
__xdata __at(0xF581) volatile uint8_t REG_SDRAM_CTRL;
__xdata __at(0xF582) volatile uint8_t REG_FRC_MODE;
__xdata __at(0xF589) volatile uint8_t REG_SDRAM_BUF1_END_HI;
__xdata __at(0xF58E) volatile uint8_t REG_FRC_SYNC;
__xdata __at(0xF596) volatile uint8_t REG_SDRAM_BUF1_START_HI;

/* Output Timing Generator & Video Processing (0xF6xx) */
__xdata __at(0xF620) volatile uint8_t REG_TG_LATCH;
__xdata __at(0xF622) volatile uint8_t REG_TG_HTOT_L;
__xdata __at(0xF623) volatile uint8_t REG_TG_HTOT_H;
__xdata __at(0xF624) volatile uint8_t REG_TG_VTOT_L;
__xdata __at(0xF625) volatile uint8_t REG_TG_VTOT_H;
__xdata __at(0xF630) volatile uint8_t REG_TG_HDE_END_L;
__xdata __at(0xF631) volatile uint8_t REG_TG_HDE_END_H;
__xdata __at(0xF634) volatile uint8_t REG_TG_VDE_END_L;
__xdata __at(0xF635) volatile uint8_t REG_TG_VDE_END_H;
__xdata __at(0xF6B0) volatile uint8_t REG_SHARPEN_CTRL;
__xdata __at(0xF6BE) volatile uint8_t REG_LUMA_PROC;
__xdata __at(0xF6BF) volatile uint8_t REG_CHROMA_PROC;

/* Direct XDATA helpers */
static inline uint8_t xdata_read(uint16_t addr) {
    return *((__xdata volatile uint8_t *)addr);
}

static inline void xdata_write(uint16_t addr, uint8_t val) {
    *((__xdata volatile uint8_t *)addr) = val;
}

#endif /* MS2130_REGS_H */
