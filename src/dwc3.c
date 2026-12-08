#include "dwc3.h"
#include "ms2130_regs.h"

/*
 * Synopsys DWC3 low-level driver for MS2130.
 * All SFR bridges, DMA RAM addresses, and PHY/clock sequences verified
 * against MS2130_undated_backup_25ce_b559.bin.
 */

uint32_t dwc3_reg_read(uint16_t addr) {
    uint8_t ea_save = EA;
    uint8_t b0, b1, b2, b3;
    EA = 0;
    DWC3_REG_ADDR_L = (uint8_t)(addr & 0xFFu);
    DWC3_REG_ADDR_H = (uint8_t)(addr >> 8);
    b0 = DWC3_REG_D0;
    b1 = DWC3_REG_D1;
    b2 = DWC3_REG_D2;
    b3 = DWC3_REG_D3;
    EA = ea_save;
    return ((uint32_t)b0) | ((uint32_t)b1 << 8) | ((uint32_t)b2 << 16) | ((uint32_t)b3 << 24);
}

void dwc3_reg_write(uint16_t addr, uint32_t val) {
    uint8_t ea_save = EA;
    EA = 0;
    DWC3_REG_ADDR_L = (uint8_t)(addr & 0xFFu);
    DWC3_REG_ADDR_H = (uint8_t)(addr >> 8);
    DWC3_REG_D0 = (uint8_t)(val & 0xFFu);
    DWC3_REG_D1 = (uint8_t)((val >> 8) & 0xFFu);
    DWC3_REG_D2 = (uint8_t)((val >> 16) & 0xFFu);
    DWC3_REG_D3 = (uint8_t)((val >> 24) & 0xFFu);
    EA = ea_save;
}

uint32_t dwc3_mem_read32(uint16_t addr) {
    uint8_t ea_save = EA;
    uint8_t b0, b1, b2, b3;
    EA = 0;
    DWC3_MEM_ADDR_L = (uint8_t)(addr & 0xFFu);
    DWC3_MEM_ADDR_H = (uint8_t)(addr >> 8);
    b0 = DWC3_MEM_D0;
    b1 = DWC3_MEM_D1;
    b2 = DWC3_MEM_D2;
    b3 = DWC3_MEM_D3;
    EA = ea_save;
    return ((uint32_t)b0) | ((uint32_t)b1 << 8) | ((uint32_t)b2 << 16) | ((uint32_t)b3 << 24);
}

void dwc3_mem_write32(uint16_t addr, uint32_t val) {
    uint8_t ea_save = EA;
    EA = 0;
    DWC3_MEM_ADDR_L = (uint8_t)(addr & 0xFFu);
    DWC3_MEM_ADDR_H = (uint8_t)(addr >> 8);
    DWC3_MEM_D0 = (uint8_t)(val & 0xFFu);
    DWC3_MEM_D1 = (uint8_t)((val >> 8) & 0xFFu);
    DWC3_MEM_D2 = (uint8_t)((val >> 16) & 0xFFu);
    DWC3_MEM_D3 = (uint8_t)((val >> 24) & 0xFFu);
    EA = ea_save;
}

void dwc3_mem_read_bytes(uint16_t addr, __xdata uint8_t *dst, uint16_t len) {
    uint16_t i = 0;
    while (i < len) {
        uint32_t w = dwc3_mem_read32((uint16_t)(addr + i));
        for (uint8_t b = 0; b < 4 && i < len; b++, i++) {
            dst[i] = (uint8_t)(w & 0xFFu);
            w >>= 8;
        }
    }
}

void dwc3_mem_write_bytes(uint16_t addr, const uint8_t *src, uint16_t len) {
    uint16_t i = 0;
    while (i < len) {
        uint32_t w = 0;
        for (uint8_t b = 0; b < 4; b++) {
            uint8_t v = (i + b < len) ? src[i + b] : 0u;
            w |= ((uint32_t)v << (b * 8u));
        }
        dwc3_mem_write32((uint16_t)(addr + i), w);
        i += 4;
    }
}

void dwc3_ep_cmd(uint8_t ep, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2) {
    dwc3_reg_write(DWC3_DEPCMDPAR2(ep), p2);
    dwc3_reg_write(DWC3_DEPCMDPAR1(ep), p1);
    dwc3_reg_write(DWC3_DEPCMDPAR0(ep), p0);
    dwc3_reg_write(DWC3_DEPCMD(ep), cmd | DWC3_DEPCMD_CMDACT);
    for (uint16_t t = 0; t < 50000u; t++) {
        if ((dwc3_reg_read(DWC3_DEPCMD(ep)) & DWC3_DEPCMD_CMDACT) == 0uL) {
            break;
        }
    }
}

void dwc3_ep0_cfg(uint8_t ep, uint16_t mps, uint8_t modify) {
    /*
     * DEPCFG for Control EP0:
     *   p0: EPType=0 (Control), MPS in [13:3], Action=[31:30] (0=init, 2=modify)
     *   p1: XferCompleteEn (bit 8) | XferNotReadyEn (bit 10) | USB EP num (ep in [29:25])
     */
    uint32_t p0 = ((uint32_t)mps << 3) | (modify ? (2uL << 30) : 0uL);
    uint32_t p1 = (1uL << 8) | (1uL << 10) | ((uint32_t)ep << 25);
    dwc3_ep_cmd(ep, DWC3_DEPCMD_DEPCFG, p0, p1, 0uL);
    if (!modify) {
        dwc3_ep_cmd(ep, DWC3_DEPCMD_DEPXFERCFG, 1uL, 0uL, 0uL);
    }
}

static __xdata uint8_t bulk_xfer_active = 0;
static __xdata uint8_t bulk_xfer_rsc = 0;
static __xdata uint8_t bulk_ep_ending = 0;
static __xdata uint8_t bulk_clearstall_pending = 0;

static __xdata uint8_t isoch_xfer_active = 0;
static __xdata uint8_t isoch_xfer_rsc = 0;
static __xdata uint8_t isoch_ep_ending = 0;

void dwc3_ep_bulk_in_reset_state(void) {
    bulk_xfer_active = 0u;
    bulk_xfer_rsc = 0u;
    bulk_ep_ending = 0u;
    bulk_clearstall_pending = 0u;
}

void dwc3_ep_isoch_in_reset_state(void) {
    isoch_xfer_active = 0u;
    isoch_xfer_rsc = 0u;
    isoch_ep_ending = 0u;
}

uint8_t dwc3_ep_bulk_in_is_ending(void) {
    return bulk_ep_ending;
}

uint8_t dwc3_ep_isoch_in_is_ending(void) {
    return isoch_ep_ending;
}

void dwc3_ep_start_cfg(void) {
    /* Reset resource allocation for all non-EP0 endpoints ONCE in SET_CONFIGURATION (XferRscIdx = 2) */
    dwc3_ep_cmd(0, DWC3_DEPCMD_DEPSTARTCFG | (2uL << 16), 0uL, 0uL, 0uL);
}

void dwc3_ep_bulk_in_cfg(uint8_t usb_ep_num, uint16_t mps, uint8_t max_burst) {
    /*
     * Physical EP for Bulk IN = (usb_ep_num << 1) | 1 (e.g. EP 0x83 -> phys EP 7).
     * DEPCFG: EPType=2 (Bulk, bits 2:1), MPS=[13:3], FIFONum=1 ([21:17]), BrstSiz=[25:22]
     * p1: XferCompleteEn (bit 8) | XferNotReadyEn (bit 10) | EPCmdCmpltEn (bit 13) | USB EP num
     */
    uint8_t phys_ep = (uint8_t)((usb_ep_num << 1) | 1u);
    uint32_t p0 = (2uL << 1)
                | ((uint32_t)mps << 3)
                | (1uL << 17)
                | ((uint32_t)(max_burst & 0x0Fu) << 22);
    uint32_t p1 = (1uL << 8) | (1uL << 10) | (1uL << 13) | ((uint32_t)phys_ep << 25);
    uint32_t dalepena;

    dwc3_ep_cmd(phys_ep, DWC3_DEPCMD_DEPCFG, p0, p1, 0uL);
    dwc3_ep_cmd(phys_ep, DWC3_DEPCMD_DEPXFERCFG, 1uL, 0uL, 0uL);

    dalepena = dwc3_reg_read(DWC3_DALEPENA);
    dwc3_reg_write(DWC3_DALEPENA, dalepena | (1uL << phys_ep));
    dwc3_ep_bulk_in_reset_state();
}

void dwc3_ep_isoch_in_cfg(uint8_t usb_ep_num, uint16_t mps, uint8_t binterval) {
    /*
     * Physical EP for Isoch IN EP 0x82 -> phys EP 5.
     * DEPCFG: EPType=1 (Isoch, bits 2:1), MPS=[13:3], FIFONum=2 ([21:17]), BrstSiz=0
     * p1: XferCompleteEn (8) | XferNotReadyEn (10) | EPCmdCmpltEn (13)
     *   | bInterval_m1 ([23:16]) | USB EP num ([29:25])
     * Note: XferInProgressEn (bit 9) is intentionally NOT enabled because the
     * hardware audio packetizer manages the circular TRB ring autonomously;
     * enabling bit 9 generates 1000 events/sec and risks overflowing the 64-entry
     * DWC3 Event Buffer during HDMI hot-plug PHY lock delays.
     */
    uint8_t phys_ep = (uint8_t)((usb_ep_num << 1) | 1u);
    uint8_t binterval_m1 = (binterval > 0u) ? (uint8_t)(binterval - 1u) : 0u;
    uint32_t p0 = (1uL << 1)
                | ((uint32_t)mps << 3)
                | (2uL << 17);
    uint32_t p1 = (1uL << 8) | (1uL << 10) | (1uL << 13)
                | ((uint32_t)binterval_m1 << 16)
                | ((uint32_t)phys_ep << 25);
    uint32_t dalepena;

    dwc3_ep_cmd(phys_ep, DWC3_DEPCMD_DEPCFG, p0, p1, 0uL);
    dwc3_ep_cmd(phys_ep, DWC3_DEPCMD_DEPXFERCFG, 1uL, 0uL, 0uL);

    dalepena = dwc3_reg_read(DWC3_DALEPENA);
    dwc3_reg_write(DWC3_DALEPENA, dalepena | (1uL << phys_ep));
    dwc3_ep_isoch_in_reset_state();
}

void dwc3_ep_bulk_in_start(uint8_t usb_ep_num, uint16_t buf_addr, uint16_t len) {
    uint8_t phys_ep = (uint8_t)((usb_ep_num << 1) | 1u);
    uint32_t ctrl = DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC;
    uint32_t res;

    if (bulk_ep_ending || bulk_xfer_active) return;

    dwc3_mem_write32(DWC3_DMA_BULK_TRB + 0u, (uint32_t)buf_addr);
    dwc3_mem_write32(DWC3_DMA_BULK_TRB + 4u, 0uL);
    dwc3_mem_write32(DWC3_DMA_BULK_TRB + 8u, (uint32_t)len);
    dwc3_mem_write32(DWC3_DMA_BULK_TRB + 12u, ctrl);

    dwc3_ep_cmd(phys_ep, DWC3_DEPCMD_STARTTRANSFER, 0uL, (uint32_t)DWC3_DMA_BULK_TRB, 0uL);
    res = dwc3_reg_read(DWC3_DEPCMD(phys_ep));
    bulk_xfer_rsc = (uint8_t)((res >> 16) & 0x7Fu);
    bulk_xfer_active = 1u;
}

void dwc3_ep_bulk_in_on_xfer_complete(void) {
    bulk_xfer_active = 0u;
}

void dwc3_ep_bulk_in_stop(uint8_t usb_ep_num) {
    uint8_t phys_ep = (uint8_t)((usb_ep_num << 1) | 1u);
    if (!bulk_xfer_active || bulk_ep_ending) return;
    /* DEPENDXFER with CmdIOC (bit 8), ForceRM (bit 11) and saved XferRscIdx (bits 22:16).
     * DWC3 signals completion asynchronously via EPCMDCMPLT (ev_type = 7). */
    bulk_ep_ending = 1u;
    bulk_xfer_active = 0u;
    dwc3_ep_cmd(phys_ep,
                DWC3_DEPCMD_ENDTRANSFER | (1uL << 8) | (1uL << 11) | ((uint32_t)bulk_xfer_rsc << 16),
                0uL, 0uL, 0uL);
}

void dwc3_ep_bulk_in_clear_halt(uint8_t usb_ep_num) {
    uint8_t phys_ep = (uint8_t)((usb_ep_num << 1) | 1u);
    if (bulk_ep_ending) {
        /* Defer CLEARSTALL until DEPENDXFER's EPCMDCMPLT arrives */
        bulk_clearstall_pending = 1u;
    } else {
        dwc3_ep_cmd(phys_ep, DWC3_DEPCMD_CLEARSTALL, 0uL, 0uL, 0uL);
    }
}

void dwc3_ep_bulk_in_on_cmd_complete(uint8_t usb_ep_num) {
    uint8_t phys_ep = (uint8_t)((usb_ep_num << 1) | 1u);
    if (bulk_ep_ending) {
        bulk_ep_ending = 0u;
        if (bulk_clearstall_pending) {
            bulk_clearstall_pending = 0u;
            dwc3_ep_cmd(phys_ep, DWC3_DEPCMD_CLEARSTALL, 0uL, 0uL, 0uL);
        }
    }
}

void dwc3_ep_bulk_in_prepare_hw_ring(void) {
    uint16_t t0 = DWC3_DMA_BULK_TRB;
    uint16_t t1 = DWC3_DMA_BULK_TRB + 16u;
    uint16_t t2 = DWC3_DMA_BULK_TRB + 32u;

    /* Must be called while hardware video packetizer is stopped (0xF120 = 0x80)
     * so 8051 TRB writes never race with 0xF12x hardware TRB length updates. */
    dwc3_mem_write32(t0 + 0u,  0x0000uL);
    dwc3_mem_write32(t0 + 4u,  0uL);
    dwc3_mem_write32(t0 + 8u,  0uL);
    dwc3_mem_write32(t0 + 12u, DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_CSP | DWC3_TRB_CTRL_HWO);

    dwc3_mem_write32(t1 + 0u,  0x7800uL);
    dwc3_mem_write32(t1 + 4u,  0uL);
    dwc3_mem_write32(t1 + 8u,  0uL);
    dwc3_mem_write32(t1 + 12u, DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_CSP | DWC3_TRB_CTRL_HWO);

    dwc3_mem_write32(t2 + 0u,  (uint32_t)t0);
    dwc3_mem_write32(t2 + 4u,  0uL);
    dwc3_mem_write32(t2 + 8u,  0uL);
    dwc3_mem_write32(t2 + 12u, DWC3_TRBCTL_LINK | DWC3_TRB_CTRL_HWO);
}

void dwc3_ep_bulk_in_kick_hw_ring(uint8_t usb_ep_num) {
    uint8_t phys_ep = (uint8_t)((usb_ep_num << 1) | 1u);
    uint32_t res;

    if (bulk_ep_ending || bulk_xfer_active) return;

    dwc3_ep_cmd(phys_ep, DWC3_DEPCMD_STARTTRANSFER, 0uL, (uint32_t)DWC3_DMA_BULK_TRB, 0uL);
    res = dwc3_reg_read(DWC3_DEPCMD(phys_ep));
    bulk_xfer_rsc = (uint8_t)((res >> 16) & 0x7Fu);
    bulk_xfer_active = 1u;
}

void dwc3_ep_isoch_in_prepare_hw_ring(void) {
    uint16_t t0 = DWC3_DMA_AUDIO_TRB;
    uint16_t t1 = DWC3_DMA_AUDIO_TRB + 16u;
    uint16_t t2 = DWC3_DMA_AUDIO_TRB + 32u;

    /* Populate circular 3-TRB Isoch IN ring while 0xF100 = 0x00 (stock 0x3206..0x3225) */
    dwc3_mem_write32(t0 + 0u,  0xF000uL);
    dwc3_mem_write32(t0 + 4u,  0uL);
    dwc3_mem_write32(t0 + 8u,  0x00C0uL); /* 192 bytes (1 ms @ 48 kHz 16b 2ch) */
    dwc3_mem_write32(t0 + 12u, DWC3_TRBCTL_ISOCHRONOUS_FIRST | DWC3_TRB_CTRL_CSP | DWC3_TRB_CTRL_HWO);

    dwc3_mem_write32(t1 + 0u,  0xF200uL);
    dwc3_mem_write32(t1 + 4u,  0uL);
    dwc3_mem_write32(t1 + 8u,  0x00C0uL);
    dwc3_mem_write32(t1 + 12u, DWC3_TRBCTL_ISOCHRONOUS_FIRST | DWC3_TRB_CTRL_CSP | DWC3_TRB_CTRL_HWO);

    dwc3_mem_write32(t2 + 0u,  (uint32_t)t0);
    dwc3_mem_write32(t2 + 4u,  0uL);
    dwc3_mem_write32(t2 + 8u,  0uL);
    dwc3_mem_write32(t2 + 12u, DWC3_TRBCTL_LINK | DWC3_TRB_CTRL_HWO);
}

void dwc3_ep_isoch_in_kick_hw_ring(uint8_t usb_ep_num, uint16_t cur_uframe) {
    uint8_t phys_ep = (uint8_t)((usb_ep_num << 1) | 1u);
    uint16_t target_uf = (uint16_t)((cur_uframe + 16u) & 0xFFF8u);
    uint32_t res = 0uL;

    if (isoch_ep_ending || isoch_xfer_active) return;

    /* Retry on CMDSTS == 3 (Bus Expiry), matching stock 0x32B0..0x3307 */
    for (uint8_t tries = 0; tries < 20u; tries++) {
        dwc3_ep_cmd(phys_ep,
                    DWC3_DEPCMD_STARTTRANSFER | ((uint32_t)target_uf << 16),
                    0uL, (uint32_t)DWC3_DMA_AUDIO_TRB, 0uL);
        res = dwc3_reg_read(DWC3_DEPCMD(phys_ep));
        if (((res >> 12) & 0x0FuL) != 3uL) {
            break;
        }
        target_uf = (uint16_t)((target_uf + 8u) & 0xFFF8u);
    }

    if (((res >> 12) & 0x0FuL) == 0uL) {
        isoch_xfer_rsc = (uint8_t)((res >> 16) & 0x7Fu);
        isoch_xfer_active = 1u;
    }
}

void dwc3_ep_isoch_in_stop(uint8_t usb_ep_num) {
    uint8_t phys_ep = (uint8_t)((usb_ep_num << 1) | 1u);
    if (!isoch_xfer_active || isoch_ep_ending) return;
    isoch_ep_ending = 1u;
    isoch_xfer_active = 0u;
    dwc3_ep_cmd(phys_ep,
                DWC3_DEPCMD_ENDTRANSFER | (1uL << 8) | (1uL << 11) | ((uint32_t)isoch_xfer_rsc << 16),
                0uL, 0uL, 0uL);
}

void dwc3_ep_isoch_in_on_cmd_complete(void) {
    isoch_ep_ending = 0u;
}

void dwc3_ep0_start_trb(uint8_t ep, uint16_t buf_addr, uint16_t len, uint32_t trb_type) {
    /* Write 16-byte TRB at DWC3_DMA_EP0_TRB (0xF800) */
    uint32_t ctrl = trb_type | DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_LST
                  | DWC3_TRB_CTRL_ISP_IMI | DWC3_TRB_CTRL_IOC;
    dwc3_mem_write32(DWC3_DMA_EP0_TRB + 0u, (uint32_t)buf_addr);
    dwc3_mem_write32(DWC3_DMA_EP0_TRB + 4u, 0uL);
    dwc3_mem_write32(DWC3_DMA_EP0_TRB + 8u, (uint32_t)len);
    dwc3_mem_write32(DWC3_DMA_EP0_TRB + 12u, ctrl);

    dwc3_ep_cmd(ep, DWC3_DEPCMD_STARTTRANSFER, 0uL, (uint32_t)DWC3_DMA_EP0_TRB, 0uL);
}

void dwc3_ep0_stall(void) {
    dwc3_ep_cmd(0, DWC3_DEPCMD_SETSTALL, 0uL, 0uL, 0uL);
}

void dwc3_set_address(uint8_t addr) {
    uint32_t dcfg = dwc3_reg_read(DWC3_DCFG);
    dcfg &= ~(0x7FuL << 3);
    dcfg |= ((uint32_t)(addr & 0x7Fu) << 3);
    dwc3_reg_write(DWC3_DCFG, dcfg);
}

static void delay_short(uint16_t loops) {
    while (loops--) {
        __asm nop __endasm;
    }
}

static void ms2130_usb_pll1_init(void) {
    /*
     * Bring up PLL #1 (250 MHz USB3 clock, base 0xD110).
     * Exact register sequence & live-verified 250 MHz constants from
     * stock 0x7CD6(1) / 0x3E80(1, 25000) / 0xABB4(1) and live D110 dump:
     *   D110..D11B = 11 02 01 2e f2 02 00 2c 90 10 04 03
     */
    REG_PLL_RST  |= 0x01;
    delay_short(2000);
    REG_PLL_PWR0 |= 0x01;
    delay_short(2000);
    REG_PLL_PWR1 |= 0x01;
    REG_PLL_RST  &= (uint8_t)~0x01;

    REG_PLL1_CTRL |= 0x10;
    REG_PLL1_CFG7  = 0x2C;
    REG_PLL1_CFG8  = 0x90;

    /* Gate output while updating dividers */
    REG_PLL1_CTRL &= (uint8_t)~0x01;
    REG_PLL_GATE  &= (uint8_t)~0x04;

    REG_PLL1_CFG1  = 0x02;
    REG_PLL1_CFG2  = 0x01;
    REG_PLL1_CFG3  = 0x2E;
    REG_PLL1_CFG4  = 0xF2;
    REG_PLL1_CFG5  = 0x02;
    REG_PLL1_CFG6  = 0x00;
    REG_PLL1_CFG9  = 0x10;
    REG_PLL1_CFGA  = 0x04;

    /* Enable PLL1 output & wait for lock (D11B bit 0) */
    REG_PLL1_CTRL |= 0x01;
    delay_short(2000);
    REG_PLL_GATE  |= 0x04;

    for (uint16_t t = 0; t < 50000u; t++) {
        if (REG_PLL1_STAT & 0x01) break;
    }
}

static void ms2130_dwc3_sram_init(void) {
    /* Replicates stock 0xB036..0xB05F DWC3 SRAM init */
    dwc3_mem_write32(0x0000u, 0x00008C0CuL);
    dwc3_mem_write32(0x7800u, 0x00008C0CuL);
    for (uint8_t i = 0; i < 0x30u; i++) {
        dwc3_mem_write32((uint16_t)(0xF000u + ((uint16_t)i << 2)), 0uL);
        dwc3_mem_write32((uint16_t)(0xF200u + ((uint16_t)i << 2)), 0uL);
    }
}

void dwc3_core_init(void) {
    uint32_t r;

    /* 1. Power up & lock USB3 250 MHz PLL1, enable USB3 clocks & PHY wrappers */
    ms2130_usb_pll1_init();
    REG_CLK_SYS0 &= (uint8_t)~0x04;
    REG_CLK_USB0 |= 0x40;
    REG_CLK_USB1 |= 0x03;

    ms2130_dwc3_sram_init();

    REG_USBPHY_09 = 0x02;
    REG_USBPHY_21 = 0x03;

    /* 2. Device Core Soft Reset (DCTL bit 30 = CSFTRST), matching stock 0x7E6D */
    r = dwc3_reg_read(DWC3_DCTL);
    dwc3_reg_write(DWC3_DCTL, r | (1uL << 30));
    while (dwc3_reg_read(DWC3_DCTL) & (1uL << 30)) {
    }

    /* 3. Configure Event Buffer 0 at DMA RAM 0xFA00 (256 bytes) */
    dwc3_reg_write(DWC3_GEVNTADRLO0, (uint32_t)DWC3_DMA_EVT_BUF);
    dwc3_reg_write(DWC3_GEVNTADRHI0, 0uL);
    dwc3_reg_write(DWC3_GEVNTSIZ0, (uint32_t)DWC3_DMA_EVT_SIZE);
    dwc3_reg_write(DWC3_GEVNTCOUNT0, 0uL);

    /* 4. Global & PHY config (verified verbatim from 0x7E9D..0x7EE1, 0xAF35) */
    r = dwc3_reg_read(DWC3_GFLADJ);
    dwc3_reg_write(DWC3_GFLADJ, r | (1uL << 14));

    dwc3_reg_write(DWC3_GUSB2PHYCFG0, 0x0000140FuL);

    r = dwc3_reg_read(DWC3_GPMSTS);
    dwc3_reg_write(DWC3_GPMSTS, r & ~0x00000002uL);

    /* GCTL: PRTCAPDIR = 2 (Device mode) */
    r = dwc3_reg_read(DWC3_GCTL);
    r = (r & ~(3uL << 12)) | (2uL << 12);
    dwc3_reg_write(DWC3_GCTL, r);

    /* 5. DCFG: SuperSpeed capable (DEVSPD = 4) */
    r = dwc3_reg_read(DWC3_DCFG);
    r = (r & ~0x07uL) | 0x04uL;
    dwc3_reg_write(DWC3_DCFG, r);

    /* 6. Initialize EP0-OUT (0) & EP0-IN (1) with 512B initial MPS */
    dwc3_ep_cmd(0, DWC3_DEPCMD_DEPSTARTCFG, 0uL, 0uL, 0uL);
    dwc3_ep0_cfg(0, 512u, 0);
    dwc3_ep0_cfg(1, 512u, 0);
    dwc3_reg_write(DWC3_DALEPENA, 0x00000003uL);

    /* 7. Enable Device Events (verified from 0xB90E: 0x00000C56) */
    dwc3_reg_write(DWC3_DEVTEN, 0x00000C56uL);

    /* 8. Arm initial EP0 SETUP TRB */
    dwc3_ep0_start_trb(0, DWC3_DMA_EP0_SETUP, 8u, DWC3_TRBCTL_CONTROL_SETUP);

    /* 9. GUSB3PIPECTL + final MS2130 PHY wrapper writes (0xB254, 0xB069..0xB088) */
    r = dwc3_reg_read(DWC3_GUSB3PIPECTL0);
    dwc3_reg_write(DWC3_GUSB3PIPECTL0, r | 0x01020000uL);

    REG_USB_MISC  = 0x00;
    REG_USBPHY_15 = 0x01;
    REG_VPLL_2A   = 0x00;

    /* 10. Connect to host (DCTL.RUN_STOP = bit 31) */
    r = dwc3_reg_read(DWC3_DCTL);
    dwc3_reg_write(DWC3_DCTL, r | (1uL << 31));
}
