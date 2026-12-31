/* SPDX-License-Identifier: MIT */
#ifndef MS2130_REGS_H
#define MS2130_REGS_H

#include <stdint.h>

/* Standard 8051 SFRs */
__sfr  __at(0x81) SP;
__sfr  __at(0x82) DPL;
__sfr  __at(0x83) DPH;
__sfr  __at(0x88) TCON;
__sbit __at(0x8C) TR0;      /* TCON.4 Timer0 run */
__sbit __at(0x8E) TR1;      /* TCON.6 Timer1 run */
__sbit __at(0x8F) TF1;      /* TCON.7 Timer1 overflow */
__sfr  __at(0x80) P0;
__sfr  __at(0xA0) P2;
__sbit __at(0xA0) P2_0;
__sbit __at(0xA2) SPI_CS;   /* P2.2 = external SPI NOR flash CS# (active low) */
__sfr  __at(0xA8) IE;
__sbit __at(0xA9) ET0;      /* Timer0 interrupt enable */
__sbit __at(0xAB) ET1;      /* Timer1 interrupt enable */
/* Timer1: 32 bits, counts CPU clocks up and interrupts at the overflow */
__sfr  __at(0xBC) T1_CNT0;
__sfr  __at(0xBD) T1_CNT1;
__sfr  __at(0xBE) T1_CNT2;
__sfr  __at(0xBF) T1_CNT3;
__sbit __at(0xAF) EA;       /* Global Interrupt Enable */
__sfr  __at(0xB0) P3;
__sbit __at(0xB0) P3_0;
__sfr  __at(0xB1) P3_DIR;
__sfr  __at(0xD0) PSW;

/* Hardware SPI Controller SFRs */
__sfr  __at(0xC7) SPI_CTRL2;
__sfr  __at(0xC8) SPICON;   /* Bit 7 (0xCF) = SPIF (write 1 to clear) */
__sbit __at(0xCF) SPIF;
__sfr  __at(0xC9) SPIDAT;   /* Hardware SPI shift/FIFO data register */
#ifdef BOARD_MS2130S
/* Found on one MS2130S (docs/MS2130S.md). They read 01 and 00 while the firmware runs. */
__sfr  __at(0xFA) BOOT_FROM_RAM; /* bit 0: a reset starts 1 = the program in code RAM, 0 = the mask ROM */
__sfr  __at(0xFE) CPU_RESET;     /* 1 = reset the 8051; SRAM and the peripherals keep their state */
#endif
__sfr  __at(0xCA) SPICFG;   /* Bits 7:6 = 4-byte burst mode (0 = 1-byte mode) */

/* Synopsys DWC3 Register Bridge SFRs */
__sfr  __at(0xD1) DWC3_REG_D0;
__sfr  __at(0xD2) DWC3_REG_D1;
__sfr  __at(0xD3) DWC3_REG_D2;
__sfr  __at(0xD4) DWC3_REG_D3;
__sfr  __at(0xD5) DWC3_REG_ADDR_L;
__sfr  __at(0xD6) DWC3_REG_ADDR_H;

/* Synopsys DWC3 DMA RAM Bridge SFRs */
__sfr  __at(0xD9) DWC3_MEM_D0;
__sfr  __at(0xDA) DWC3_MEM_D1;
__sfr  __at(0xDB) DWC3_MEM_D2;
__sfr  __at(0xDC) DWC3_MEM_D3;
__sfr  __at(0xDD) DWC3_MEM_ADDR_L;
__sfr  __at(0xDE) DWC3_MEM_ADDR_H;

/* Top-level Clocks, PLL1 (USB3 250MHz), USB PHY & SPI Pin Mux */
__xdata __at(0xF005) volatile uint8_t REG_CLK_USB0;
#define REG_PCLK_DIV            0xF006u  /* output pixel clock = 480 MHz / (this + 1) */
__xdata __at(0xF008) volatile uint8_t REG_CLK_SYS0;
__xdata __at(0xF00B) volatile uint8_t REG_CLK_USB1;
__xdata __at(0xF00E) volatile uint8_t REG_PLL_GATE;
__xdata __at(0xF01F) volatile uint8_t REG_SPI_MUX;
#define REG_CPU_CLK             0xFF13u  /* bit 0: 8051 clock, 0 = 24 MHz crystal, 1 = PLL0 (hangs if that doesn't run) */
#define REG_CPU_RESET           0xFFFFu  /* 1 = reset the 8051 */
__xdata __at(0xF026) volatile uint8_t REG_PLL_PWR0;
__xdata __at(0xF027) volatile uint8_t REG_PLL_PWR1;
__xdata __at(0xF028) volatile uint8_t REG_PLL_RST;
__xdata __at(0xF038) volatile uint8_t REG_VID_IN_FMT;  /* bit 1 = YCbCr input enable */
__xdata __at(0xF039) volatile uint8_t REG_VID_ROUTE9;  /* bits 3:0 = 0x04 | CSC mode */
__xdata __at(0xF082) volatile uint8_t REG_USB_MISC;

__xdata __at(0xF12A) volatile uint8_t REG_VPLL_2A;

__xdata __at(0xF209) volatile uint8_t REG_USBPHY_09;
__xdata __at(0xF215) volatile uint8_t REG_USBPHY_15;
__xdata __at(0xF221) volatile uint8_t REG_USBPHY_21;

/* SDRAM & FRC (0xF5xx) */
__xdata __at(0xF582) volatile uint8_t REG_FRC_MODE;
#define FRC_MODE_FREEZE         0x08u    /* keeps input frames out of the SDRAM buffer, from the next one on */
__xdata __at(0xF589) volatile uint8_t REG_SDRAM_BUF1_END_HI;
__xdata __at(0xF58E) volatile uint8_t REG_FRC_SYNC;
#define FRC_SYNC_DROP           0x02u    /* the FRC drops input frames (video_apply_frc_drop) */
__xdata __at(0xF596) volatile uint8_t REG_SDRAM_BUF1_START_HI;

/* Output Timing Generator & Video Processing (0xF6xx) */
__xdata __at(0xF6BE) volatile uint8_t REG_LUMA_PROC;
__xdata __at(0xF6BF) volatile uint8_t REG_CHROMA_PROC;

/* Synopsys DWC HDMI RX 32-bit LE Registers (0xE000..0xE808) */
#define HDMI_SETUP_CTRL         0xE000u  /* bit 0 = HPD, bits 27:24 = 5V detect */
#define HDMI_SYNC_CTRL          0xE080u
#define HDMI_VIDEO_CTRL         0xE090u  /* bits 29:28 = AVMUTE / live video enable */
#define HDMI_MODE_RECOVER       0xE094u
#define HDMI_CKM_EVLTM          0xE098u
#define HDMI_CKM_RESULT         0xE09Cu  /* bit 17 = stable, bits 15:0 = TMDS rate */
#define HDMI_CKM_F              0xE0A8u
#define HDMI_STS                0xE0BCu  /* bits 31:28 = deep-colour mode from the GCP (4 = 24, 5 = 30, 6 = 36, 7 = 48 bpp) */
#define HDMI_PDEC_CTRL          0xE144u
#define HDMI_MD_HTOT            0xE14Eu  /* Detected horizontal total (16-bit LE) */
#define HDMI_MD_HACT_PX         0xE150u  /* Detected active horizontal pixels (16-bit LE) */
#define HDMI_MD_FRAME_TICKS     0xE160u  /* Measured VSYNC-to-VSYNC period in 24 MHz ticks */
#define HDMI_MD_VAL             0xE168u  /* Detected active vertical lines (16-bit LE) */
#define HDMI_MD_VTL             0xE170u  /* Detected total vertical lines (16-bit LE) */
#define HDMI_PDEC_ASP_CTRL      0xE16Cu
#define HDMI_VM_CFG_CH2         0xE174u
#define HDMI_AUD_FIFO_CTRL      0xE240u  /* bit 0 = audio FIFO soft reset */
#define HDMI_AUD_SAO_CTRL       0xE258u
#define HDMI_AUD_FIFO_FILL      0xE25Cu  /* 16-bit fill level: ~0x100 while healthy, >= 0x1F0 = overflowed */
#define HDMI_AUD_MUTE_CTRL      0xE260u  /* bits 10:1 (0x07FE) "mute": does NOT silence the UAC path */
#define HDMI_AUD_FIFO_STS       0xE27Cu  /* 0x06 healthy, 0x00 no audio; bits 4:3 = under/overflow (0x1D wedged) */
#define HDMI_PHY_I2C_CTRL       0xE2C0u
#define HDMI_PHY_I2C_ADDR       0xE2C8u
#define HDMI_PHY_I2C_DATAI      0xE2CCu
#define HDMI_PHY_I2C_DATAO      0xE2D0u
#define HDMI_PHY_I2C_OP         0xE2D4u  /* 1 = WR_OPERATION, 2 = RD_OPERATION */
#define HDMI_PDEC_ISTS          0xEF80u  /* packet decoder interrupt status: bit 18 = AVI InfoFrame, bit 30 = DRM (HDR) InfoFrame */
#define HDMI_PDEC_ICLR          0xEF88u  /* write 1 to clear bits of HDMI_PDEC_ISTS */
#define HDMI_ISTS               0xEFE0u  /* interrupt status; byte 3 & HDMI_ISTS3_I2CMP: PHY I2C transfer over (1 = done), cleared through ICLR */
#define HDMI_ICLR               0xEFE8u  /* write 1 to clear bits of HDMI_ISTS */
#define HDMI_ISTS3_I2CMP        0x70u    /* bits 30:28 = arbitration lost, no ACK, done */
#define HDMI_MD_HCTRL1          0xE330u
#define HDMI_MD_VCTRL           0xE33Cu
#define HDMI_PDEC_STS           0xE360u /* bit 28: the link carries DVI, see hdmirx_link_stalled() */
#define HDMI_PDEC_GCP           0xE380u /* General Control Packet: bit 1 = muted (AVMUTE), bit 0 = not muted (0 = no packet yet) */
#define HDMI_PDEC_AUD_STS       0xE364u  /* bit 7 = audio sample packets arriving */
#define HDMI_PDEC_ACR_CTS       0xE390u  /* 20-bit ACR CTS */
#define HDMI_PDEC_ACR_N         0xE394u  /* 20-bit ACR N */
#define HDMI_PDEC_AVI_HB        0xE3A0u  /* AVI InfoFrame header (ver/len/csum) */
#define HDMI_PDEC_AVI_PB        0xE3A4u  /* AVI InfoFrame PB1..PB4 (Y/C/Q/VIC) */
#define HDMI_ERROR_PROTECT      0xE084u
#define HDMI_MD_STS             0xE180u  /* mode detector: ready when (value & 0x1107) == 0x1107 */
#define HDMI_MD_STS_ILACE       0x08u    /* interlaced: the sizes and the period are those of one field */
#define HDMI_MD_STS_READY       0x00001107uL  /* all set: the sizes and the period are measured */
#define HDMI_PHY_FS_HCNT        0xE2E4u
#define HDMI_CORE_SW_RST        0xEFF0u
#define HDMI_MISC_CTRL          0xE400u  /* bit 31 must remain 0 for live video */

/* CEA-861 AVI InfoFrame Y1:Y0 color spaces (bits 6:5 of PB1) */
#define HDMI_CS_RGB             0u
#define HDMI_CS_YCBCR422        1u
#define HDMI_CS_YCBCR444        2u
#define HDMI_CS_YCBCR420        3u
#define HDMI_DMI_DISABLE_IF     0xE800u  /* bits 0..4 = disable, bit 15 = DMI soft reset */
#define HDMI_DMI_SW_RST         0xE808u

#define HDMI_VIDEO_UNMUTE       0x10000000uL
#define HDMI_VIDEO_AVMUTE       0x20000000uL
#define HDMI_VIDEO_MUTE_MASK    0x30000000uL
#define HDMI_AUD_MUTE_MASK      0x000007FEuL
/* Bit 4 set and bit 12 clear, as the vendor firmware has them: that runs the error counters below */
#define HDMI_DMI_RUN            0x00004F10uL
#define HDMI_DMI_RESET          0x0000CF10uL
/* TMDS error counters: 16 bits per channel, bit 15 = valid, bits 14:0 = errors since the last DMI reset
 * pulse (they stop at 0x7FFF) */
#define HDMI_ERR_CH0            0xE824u  /* channel 0 in bits 31:16 */
#define HDMI_ERR_CH12           0xE828u  /* channel 1 in bits 15:0, channel 2 in bits 31:16 */

/* MS2130 Hardware Audio & Video Packetizers (0xF100..0xF12A) */
#ifdef BOARD_MS2130S
#define PKT_REG_BASE            0xF700u  /* same layout, moved */
#else
#define PKT_REG_BASE            0xF100u
#endif
#define REG_AUD_PKT_CTRL        (PKT_REG_BASE + 0x00u)  /* 0x00 = stop, 0x05 = run Isoch IN */
#define REG_AUD_PKT_BASE_L      (PKT_REG_BASE + 0x02u)
#define REG_AUD_PKT_SIZE_L      (PKT_REG_BASE + 0x04u)
#define REG_AUD_PKT_LEN_L       (PKT_REG_BASE + 0x06u)
#define REG_AUD_PKT_TRB_L       (PKT_REG_BASE + 0x08u)
#define REG_PKT_EVT_BASE_L      (PKT_REG_BASE + 0x0Cu)
#define REG_PKT_EVT_BASE_H      (PKT_REG_BASE + 0x0Du)

#define REG_VID_PKT_CTRL        (PKT_REG_BASE + 0x20u)  /* 0x80 = stop, 0x89 = run Bulk IN */
#define REG_VID_PKT_BASE_L      (PKT_REG_BASE + 0x22u)
#define REG_VID_PKT_TOTAL_L     (PKT_REG_BASE + 0x24u)
#define REG_VID_PKT_HALF_L      (PKT_REG_BASE + 0x26u)
#define REG_VID_PKT_TRB_L       (PKT_REG_BASE + 0x28u)
#define REG_VID_PKT_MODE        (PKT_REG_BASE + 0x2Au)
#define REG_VID_PKT_AGE        0xF138u /* time since the packetizer started on the half it fills, in clocks of half the USB bus clock */
#define REG_USB_FRAME           0xF1ACu  /* steps when a USB frame ends (MS2130, MS2131) */

#define AUD_PKT_STOP            0x00u
#define AUD_PKT_RUN             0x05u
#define VID_PKT_STOP            0x80u
#define VID_PKT_RUN             0x89u

/* MS2130 Video Scaler, Timing Generator & Pattern Addresses (0xF600..0xF6EA) */
#define REG_VID_LATCH           0xF600u
#define REG_PRESCALE_H_FILT     0xF601u
#define REG_PRESCALE_H_RATIO    0xF602u
#define REG_PRESCALE_IN_W       0xF604u
#define REG_PRESCALE_MEM_W      0xF606u
#define REG_PRESCALE_V_FILT     0xF609u
#define REG_PRESCALE_V_RATIO    0xF60Au
#define REG_PRESCALE_IN_H       0xF60Cu
#define REG_PRESCALE_MEM_H      0xF60Eu
#define REG_IN_ACTIVE_PX_H      0xF619u
#define REG_TG_LATCH_ADDR       0xF620u
#define REG_TG_HTOT             0xF622u
#define REG_TG_VTOT             0xF624u
#define REG_TG_HSYNC_W          0xF626u
#define REG_TG_VSYNC_W          0xF628u
#define REG_TG_WIN0             0xF62Eu
#define REG_POSTSCALE_H_RATIO   0xF65Bu
#define REG_POSTSCALE_V_RATIO   0xF65Du
#define REG_POSTSCALE_OUT_W     0xF660u
#define REG_POSTSCALE_OUT_H     0xF662u
#define REG_BCSH_BRIGHTNESS     0xF6C0u  /* Signed 8-bit (-128..127, neutral 0x00) */
#define REG_BCSH_CONTRAST       0xF6C1u  /* Unsigned 8-bit (0..255, neutral 0x80) */
#define REG_BCSH_SATURATION     0xF6C2u  /* Unsigned 8-bit (0..255, neutral 0x80) */
#define REG_BCSH_HUE            0xF6C3u  /* Signed 8-bit (-128..127, neutral 0x00) */
#define REG_PAT_EN              0xF6E9u
#define REG_PAT_SEL             0xF6EAu

/* MS2130 Hardware MJPEG Encoder (0xF800..0xF827) */
#define REG_JPEG_CTRL           0xF800u  /* 4-byte LE start/stop (0x00000001 = run) */
#define REG_JPEG_HEIGHT_BE      0xF804u  /* 16-bit BE frame height */
#define REG_JPEG_MCU_M1_BE      0xF80Au  /* 16-bit BE (w*h)/128 - 1 YUV422 MCU count */
#define REG_JPEG_WIDTH_BE       0xF80Cu  /* 16-bit BE frame width */
#define REG_JPEG_RST            0xF820u  /* 0x02 = reset, 0x01 = enable */
#define REG_JPEG_WIDTH_LE       0xF821u  /* 16-bit LE SOF0 width */
#define REG_JPEG_HEIGHT_LE      0xF823u  /* 16-bit LE SOF0 height */
#define REG_JPEG_QTAB_ADDR      0xF826u  /* Quantization table write index (auto-inc) */
#define REG_JPEG_QTAB_DATA      0xF827u  /* Quantization table data port (128 bytes) */
#define REG_JPEG_FRAME_SIZE     0xF829u  /* 24-bit LE byte size of the last encoded JPEG (read-only, = UVC bytesused) */

/* MS2130 Hardware Audio Resampler (ASRC) & DDC EDID RAM */
#define REG_AUD_GAIN            0xF0A3u  /* audio output gain: out = in * val / 256, 0xFF = unity, 0 = silent */
#define REG_ASRC_CTRL           0xF841u  /* bit 0 = enable, bit 3 = bypass */
#define REG_ASRC_IN_RATE        0xF842u  /* 24-bit LE input rate in Hz */
#define REG_ASRC_OUT_RATE       0xF845u  /* 24-bit LE output rate (192000 = 48 kHz * 4 B) */
#define REG_EDID_RAM_BASE       0xF900u  /* 256-byte DDC EDID RAM */
#define REG_EDID_RAM_CTRL       0xF062u
#define EDID_RAM_CPU            0x80u    /* 1 = the CPU has it, 0 = the DDC slave */

/*
 * Register access by address. Macros, not inline functions: SDCC emits an unused static inline
 * function in every module that includes it (56 B each time). The 16 and 32-bit ones are for
 * little-endian registers; SDCC reads and writes them from the low byte up.
 */
#ifndef XREG   /* the host tests bring their own */
#define XREG(addr)   (*(volatile __xdata uint8_t *)(addr))
#define XREG16(addr) (*(volatile __xdata uint16_t *)(addr))
#define XREG32(addr) (*(volatile __xdata uint32_t *)(addr))
#endif

/* Little-endian values in XDATA buffers (USB requests, descriptors, flash records). The mcs51 port
 * is little-endian and needs no alignment, so no byte-by-byte conversion is needed */
#define LE16(p) (*(__xdata uint16_t *)(p))
#define LE32(p) (*(__xdata uint32_t *)(p))

#endif /* MS2130_REGS_H */
