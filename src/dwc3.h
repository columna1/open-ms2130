/* SPDX-License-Identifier: MIT */
#ifndef DWC3_H
#define DWC3_H

#include <stdint.h>

/* Synopsys DWC3 Register Offsets (accessed via SFR 0xD1..0xD6 bridge) */
#define DWC3_GCTL           0xC110u
#define DWC3_GPMSTS         0xC11Cu
#define DWC3_GFLADJ         0xC19Cu
#define DWC3_GUSB2PHYCFG0   0xC200u
#define DWC3_GUSB3PIPECTL0  0xC2C0u

#define DWC3_GEVNTADRLO0    0xC400u
#define DWC3_GEVNTADRHI0    0xC404u
#define DWC3_GEVNTSIZ0      0xC408u
#define DWC3_GEVNTCOUNT0    0xC40Cu

#define DWC3_DCFG           0xC700u
#define DWC3_DCTL           0xC704u
#define DWC3_DEVTEN         0xC708u
#define DWC3_DSTS           0xC70Cu
#define DWC3_DALEPENA       0xC720u

#define DWC3_DEPCMDPAR2(n)  (0xC800u + ((uint16_t)(n) << 4))
#define DWC3_DEPCMDPAR1(n)  (0xC804u + ((uint16_t)(n) << 4))
#define DWC3_DEPCMDPAR0(n)  (0xC808u + ((uint16_t)(n) << 4))
#define DWC3_DEPCMD(n)      (0xC80Cu + ((uint16_t)(n) << 4))

/* DWC3 DEPCMD opcodes & flags */
#define DWC3_DEPCMD_DEPCFG          0x01uL
#define DWC3_DEPCMD_DEPXFERCFG      0x02uL
#define DWC3_DEPCMD_SETSTALL        0x04uL
#define DWC3_DEPCMD_CLEARSTALL      0x05uL
#define DWC3_DEPCMD_STARTTRANSFER   0x06uL
#define DWC3_DEPCMD_UPDATETRANSFER  0x07u
#define DWC3_DEPCMD_ENDTRANSFER     0x08uL
#define DWC3_DEPCMD_DEPSTARTCFG     0x09uL
#define DWC3_DEPCMD_CMDIOC          (1uL << 8)
#define DWC3_DEPCMD_CMDACT          (1uL << 10)
#define DWC3_DEPCMD_FORCERM         (1uL << 11)
#define DWC3_CMDSTS_BUS_EXPIRY      2u     /* start frame already over (1 = no transfer resource) */

/* DWC3 DCTL / DSTS / Event Buffer constants */
#define DWC3_DCTL_CSFTRST           (1uL << 30)
#define DWC3_DCTL_RUN_STOP          (1uL << 31)
#define DWC3_DSTS_DEVCTRLHLT        (1uL << 22)
#define DWC3_DSTS_SUPERSPEED        4u

#define DWC3_DEVT_USBRST            1u
#define DWC3_DEVT_CONNECTDONE       2u

#define DWC3_DEPEVT_XFERCOMPLETE    1u
#define DWC3_DEPEVT_XFERNOTREADY    3u
#define DWC3_DEPEVT_EPCMDCMPLT      7u
#define DWC3_DEPEVT_STATUS_CTRL_STS 2u

/* USB / Physical endpoint mapping */
#define DWC3_EP_ISOCH_IN_PHYS       5u   /* USB EP 0x82 */
#define DWC3_EP_BULK_IN_PHYS        7u   /* USB EP 0x83 */
#define DWC3_EP_HID_IN_PHYS         9u   /* USB EP 0x84 (idle HID interrupt IN) */

/* DWC3 TRB control bits */
#define DWC3_TRB_CTRL_HWO           (1uL << 0)
#define DWC3_TRB_CTRL_LST           (1uL << 1)
#define DWC3_TRB_CTRL_CHN           (1uL << 2)
#define DWC3_TRB_CTRL_CSP           (1uL << 3)
#define DWC3_TRB_CTRL_ISP_IMI       (1uL << 10)
#define DWC3_TRB_CTRL_IOC           (1uL << 11)
#define DWC3_TRBCTL_NORMAL          (1uL << 4)
#define DWC3_TRBCTL_CONTROL_SETUP   (2uL << 4)
#define DWC3_TRBCTL_CONTROL_STATUS2 (3uL << 4)
#define DWC3_TRBCTL_CONTROL_STATUS3 (4uL << 4)
#define DWC3_TRBCTL_CONTROL_DATA    (5uL << 4)
#define DWC3_TRBCTL_ISOCHRONOUS_FIRST (6uL << 4)
#define DWC3_TRBCTL_LINK            (8uL << 4)

/* MS2130 DWC3 DMA SRAM map (64 KB) */
#define DWC3_DMA_VID_BUF0   0x0000u  /* 30 KB Video Bulk IN ping-pong buffer 0 */
#ifdef BOARD_MS2130S
#define DWC3_DMA_VID_BUF1   0x7400u  /* 29 KB halves, up to 0xE7FF (as stock) */
#else
#define DWC3_DMA_VID_BUF1   0x7800u  /* 30 KB Video Bulk IN ping-pong buffer 1 */
#endif
#ifdef BOARD_MS2130S
#define DWC3_DMA_AUDIO_BUF  0xE800u  /* 2 KB, after the video halves (as stock) */
#define DWC3_DMA_AUDIO_BUF1 0xEC00u
#define DWC3_DMA_AUDIO_SIZE 0x0800u
#else
#define DWC3_DMA_AUDIO_BUF  0xF000u  /* 1 KB Audio Isoch IN ping-pong buffer (0xF000 & 0xF200) */
#define DWC3_DMA_AUDIO_BUF1 0xF200u  /* Second 512 B Audio Isoch IN half */
#define DWC3_DMA_AUDIO_SIZE 0x0400u
#endif
/* EP0 IN overflow, up to 0xF7FF: chained 2nd data TRB */
#ifdef BOARD_MS2130S
#define DWC3_DMA_EP0_DATA2  0xF000u  /* 2 KB: four formats take 2855 B in all */
#else
#define DWC3_DMA_EP0_DATA2  0xF400u  /* 1 KB */
#endif
#define DWC3_DMA_EP0_LEN2   (0xF800u - DWC3_DMA_EP0_DATA2)
#define DWC3_DMA_EP0_TRB    0xF800u  /* EP0 TRB (+ 0xF810 for a chained second data TRB) */
#ifdef BOARD_MS2130S
/* The S core can write a completed SETUP TRB back late, over a status TRB already prepared at the
   same address. SETUP, IN and OUT therefore never share one (docs/MS2130S.md). */
#define DWC3_DMA_EP0_IN_TRB    0xF810u
#define DWC3_DMA_EP0_OUT_TRB   0xF820u
#define DWC3_DMA_EP0_CHAIN_TRB 0xF890u  /* two TRBs, after the audio ring */
#else
#define DWC3_DMA_EP0_CHAIN_TRB DWC3_DMA_EP0_TRB
#endif
#define DWC3_DMA_BULK_TRB   0xF830u  /* 48-byte Bulk IN EP 0x83 circular 3-TRB ring */
#define DWC3_DMA_AUDIO_TRB  0xF860u  /* 48-byte Isoch IN EP 0x82 circular 3-TRB ring */
#define DWC3_DMA_EVT_BUF    0xFA00u  /* 256-byte Event Buffer 0 (64 x 4B) */
#define DWC3_DMA_EVT_SIZE   0x0100u
#define DWC3_DMA_EP0_SETUP  0xFB00u  /* 8-byte SETUP packet buffer */
#define DWC3_DMA_EP0_DATA   0xFC00u  /* 1024-byte EP0 IN/OUT data buffer (0xFC00..0xFFFF) */
#define DWC3_DMA_EP0_MAXLEN 1024u

/* Low-level DWC3 register & DMA RAM access */
uint32_t dwc3_reg_read(uint16_t addr);
void     dwc3_reg_write(uint16_t addr, uint32_t val);

uint32_t dwc3_mem_read32(uint16_t addr);
void     dwc3_mem_write32(uint16_t addr, uint32_t val);
void     dwc3_mem_read_bytes(uint16_t addr, __xdata uint8_t *dst, uint8_t len);

uint16_t dwc3_uframe(void);          /* USB time, 125 us units, wraps at 0x4000 */

/* High-level DWC3 device helpers */
void     dwc3_ep_cmd(uint8_t ep, uint32_t cmd, uint32_t p0, uint32_t p1);
void     dwc3_ep_cmd0(uint8_t ep, uint8_t cmd);   /* parameters all 0 */
void     dwc3_ep0_cfg(uint8_t ep, uint16_t mps, uint8_t modify);
void     dwc3_ep_start_cfg(void);
void     dwc3_ep_bulk_in_cfg(uint16_t mps, uint8_t max_burst);
void     dwc3_ep_bulk_in_start(uint16_t buf_addr, uint16_t len);
void     dwc3_ep_bulk_in_prepare_hw_ring(void);
void     dwc3_bus_clock(uint8_t level);  /* USB core bus: 0 = 250 MHz, 1 = 320, 2 = 309 */
void     dwc3_ep_bulk_in_kick_hw_ring(void);
void     dwc3_ep_bulk_in_stop(void);
void     dwc3_ep_bulk_in_clear_halt(void);
uint8_t  dwc3_ep_bulk_in_is_ending(void);
void     dwc3_ep_bulk_in_on_cmd_complete(void);
void     dwc3_ep_bulk_in_on_xfer_complete(void);
void     dwc3_ep_bulk_in_reset_state(void);

/* Isochronous IN (UAC Audio EP 0x82 / phys EP 5) */
void     dwc3_ep_isoch_in_cfg(void);
void     dwc3_ep_intr_in_cfg(void);
void     dwc3_ep_isoch_in_prepare_hw_ring(void);
void     dwc3_ep_isoch_in_force_end_done(void);
void     dwc3_ep_isoch_in_kick_hw_ring(uint16_t cur_uframe);
void     dwc3_ep_isoch_in_stop(void);
uint8_t  dwc3_ep_isoch_in_is_ending(void);
uint8_t  dwc3_ep_isoch_in_is_active(void);
uint8_t  dwc3_ep_isoch_in_before_start(uint16_t uf);
void     dwc3_ep_isoch_in_on_cmd_complete(void);
void     dwc3_ep_isoch_in_on_xfer_complete(void);
void     dwc3_ep_isoch_in_reset_state(void);
void     dwc3_ep0_start_trb(uint8_t ep, uint16_t buf_addr, uint16_t len, uint32_t trb_type);
/* EP0 IN data stage longer than one buffer: TRB0 = 1 KB at DWC3_DMA_EP0_DATA (CHN), TRB1 = len1 at DWC3_DMA_EP0_DATA2 */
void dwc3_ep0_start_data_in_chained(uint16_t len1);
void     dwc3_ep0_stall(void);
void     dwc3_ep0_stop(void);            /* for a bus reset in the middle of a control transfer */
#ifdef BOARD_MS2130S
/* One 256-byte page between XDATA and DWC3 SRAM, without the 32-bit shifting */
void     dwc3_mem_read_page(uint16_t addr, __xdata uint8_t *dst);
void     dwc3_mem_write_page(uint16_t addr, const __xdata uint8_t *src);
#endif
void     dwc3_set_address(uint8_t addr);
void     dwc3_core_init(void);
void     dwc3_stop(void);
void     dwc3_disconnect(void); /* leave the bus before a new start; takes 200 ms */
void     dwc3_leave(void);      /* the same, long enough for every host to notice; takes 1.2 s */

extern __xdata uint8_t dwc3_forced_hs; /* High-Speed forced at boot */
#ifdef BOARD_MS2130S
extern const __code uint8_t clocks_on_table[];  /* a regop_t table: all clocks of USB and video on, nothing in reset */
#endif

#endif /* DWC3_H */
