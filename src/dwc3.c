/* SPDX-License-Identifier: MIT */
#include "dwc3.h"
#include "hw.h"
#include "uvc.h"
#include "audio.h"
#include "ms2130_regs.h"
#include "settings.h"
#include "handover.h"
#include "video.h"
#ifdef BOARD_MS2130S
#include "restart.h"
#endif

/* 1 = this boot connected High-Speed only (saved SETTING_FORCE_USB2), for USB 2.0 testing */
__xdata uint8_t dwc3_forced_hs;

/*
 * Synopsys DWC3 USB 3.0 / 2.0 device controller driver for MS2130.
 */

/*
 * 32-bit access to the core's registers and to its SRAM, each through an address and a data port of
 * SFRs. Interrupts are off in between. In assembly because these run several times in every main loop
 * pass: SDCC needs ~100 instructions to put the four bytes of a read together.
 * SDCC's calling convention: addr in DPTR, val in XDATA (PARM_2), a uint32_t is returned in A:B:DPH:DPL.
 */
#ifndef DWC3_TEST /* tests/dwc3_test.c simulates the core */
uint32_t dwc3_reg_read(uint16_t addr) __naked {
    (void)addr;
    __asm
        mov     c,_EA
        clr     _EA
        mov     _DWC3_REG_ADDR_L,dpl
        mov     _DWC3_REG_ADDR_H,dph
        mov     dpl,_DWC3_REG_D0
        mov     dph,_DWC3_REG_D1
        mov     b,_DWC3_REG_D2
        mov     a,_DWC3_REG_D3
        mov     _EA,c
        ret
    __endasm;
}

uint32_t dwc3_mem_read32(uint16_t addr) __naked {
    (void)addr;
    __asm
        mov     c,_EA
        clr     _EA
        mov     _DWC3_MEM_ADDR_L,dpl
        mov     _DWC3_MEM_ADDR_H,dph
        mov     dpl,_DWC3_MEM_D0
        mov     dph,_DWC3_MEM_D1
        mov     b,_DWC3_MEM_D2
        mov     a,_DWC3_MEM_D3
        mov     _EA,c
        ret
    __endasm;
}

void dwc3_reg_write(uint16_t addr, uint32_t val) __naked {
    (void)addr; (void)val;
    __asm
        mov     c,_EA
        clr     _EA
        mov     _DWC3_REG_ADDR_L,dpl
        mov     _DWC3_REG_ADDR_H,dph
        mov     dptr,#_dwc3_reg_write_PARM_2
        movx    a,@dptr
        mov     _DWC3_REG_D0,a
        inc     dptr
        movx    a,@dptr
        mov     _DWC3_REG_D1,a
        inc     dptr
        movx    a,@dptr
        mov     _DWC3_REG_D2,a
        inc     dptr
        movx    a,@dptr
        mov     _DWC3_REG_D3,a
        mov     _EA,c
        ret
    __endasm;
}

void dwc3_mem_write32(uint16_t addr, uint32_t val) __naked {
    (void)addr; (void)val;
    __asm
        mov     c,_EA
        clr     _EA
        mov     _DWC3_MEM_ADDR_L,dpl
        mov     _DWC3_MEM_ADDR_H,dph
        mov     dptr,#_dwc3_mem_write32_PARM_2
        movx    a,@dptr
        mov     _DWC3_MEM_D0,a
        inc     dptr
        movx    a,@dptr
        mov     _DWC3_MEM_D1,a
        inc     dptr
        movx    a,@dptr
        mov     _DWC3_MEM_D2,a
        inc     dptr
        movx    a,@dptr
        mov     _DWC3_MEM_D3,a
        mov     _EA,c
        ret
    __endasm;
}
#endif

/* DSTS.SOFFN: the USB time in 125 us microframes, 14 bits */
uint16_t dwc3_uframe(void) {
    return (uint16_t)(dwc3_reg_read(DWC3_DSTS) >> 3) & 0x3FFFu;
}

void dwc3_mem_read_bytes(uint16_t addr, __xdata uint8_t *dst, uint8_t len) {
    static __xdata uint8_t word[4];
    uint8_t i;
    for (i = 0u; i < len; i++) {
        if ((i & 3u) == 0u) {
            LE32(word) = dwc3_mem_read32(addr);
            addr += 4u;
        }
        *dst++ = word[i & 3u];
    }
}

#ifdef BOARD_MS2130S
void dwc3_mem_read_page(uint16_t addr, __xdata uint8_t *dst) {
    uint8_t ea_save = EA;
    uint8_t hi = (uint8_t)(addr >> 8);
    uint8_t lo = 0u;
    EA = 0;
    do {
        DWC3_MEM_ADDR_L = lo;
        DWC3_MEM_ADDR_H = hi;
        *dst++ = DWC3_MEM_D0;
        *dst++ = DWC3_MEM_D1;
        *dst++ = DWC3_MEM_D2;
        *dst++ = DWC3_MEM_D3;
        lo += 4u;
    } while (lo != 0u);
    EA = ea_save;
}

void dwc3_mem_write_page(uint16_t addr, const __xdata uint8_t *src) {
    uint8_t ea_save = EA;
    uint8_t hi = (uint8_t)(addr >> 8);
    uint8_t lo = 0u;
    EA = 0;
    do {
        DWC3_MEM_ADDR_L = lo;
        DWC3_MEM_ADDR_H = hi;
        DWC3_MEM_D0 = *src++;
        DWC3_MEM_D1 = *src++;
        DWC3_MEM_D2 = *src++;
        DWC3_MEM_D3 = *src++;
        lo += 4u;
    } while (lo != 0u);
    EA = ea_save;
}
#endif

/* Debug: DEPCMD completion instrumentation (read over HID, see docs/DEVELOPMENT.md).
 * A command that never clears CmdAct blocks the whole main loop for ~1 s. */
__xdata uint8_t  dwc3_dbg_cmd_timeouts;   /* wrap-around count of 50000-poll timeouts */
__xdata uint8_t  dwc3_dbg_to_ep;          /* physical EP of the last timeout */
__xdata uint8_t  dwc3_dbg_to_cmd;         /* DEPCMD bits 7:0 of the last timeout */
__xdata uint8_t  dwc3_dbg_max_ep;         /* physical EP of the slowest completed cmd */
__xdata uint8_t  dwc3_dbg_max_cmd;        /* DEPCMD bits 7:0 of the slowest completed cmd */
__xdata uint16_t dwc3_dbg_max_polls;      /* polls needed by the slowest completed cmd */
static __xdata uint16_t cmd_polls;

/* Send a command to an endpoint. No command here uses its parameter 2 */
void dwc3_ep_cmd(uint8_t ep, uint32_t cmd, uint32_t p0, uint32_t p1) {
#ifndef BOARD_MS2130S
    /* One at a time: handover_isr() sends some too */
    static __bit handover;
    handover = ET1;
    ET1 = 0;
    if (handover) {
        for (cmd_polls = 100u; cmd_polls; cmd_polls--)
            if ((dwc3_reg_read(DWC3_DEPCMD(DWC3_EP_BULK_IN_PHYS)) & DWC3_DEPCMD_CMDACT) == 0uL) break;
    }
#endif
    dwc3_reg_write(DWC3_DEPCMDPAR2(ep), 0uL);
    dwc3_reg_write(DWC3_DEPCMDPAR1(ep), p1);
    dwc3_reg_write(DWC3_DEPCMDPAR0(ep), p0);
    dwc3_reg_write(DWC3_DEPCMD(ep), cmd | DWC3_DEPCMD_CMDACT);
    if ((cmd & 0x0FuL) == DWC3_DEPCMD_ENDTRANSFER && (cmd & DWC3_DEPCMD_CMDIOC)) {
        /* Async End Transfer: completion is reported by EPCMDCMPLT and tracked via
         * the *_ep_ending flags. Busy-waiting here is harmful: on Isoch EP 5 CmdAct
         * was observed never to clear, blocking the main loop (USB/EP0/HID) for
         * ~1 s per stop. Callers must not issue another command to this EP until
         * EPCMDCMPLT (or the audio watchdog's ending timeout). */
#ifndef BOARD_MS2130S
        ET1 = handover;
#endif
        return;
    }
#ifdef BOARD_MS2130S
/* Only bounds how long a stuck audio endpoint can hold up everything else (~40 ms) */
#define CMD_POLLS ((ep == DWC3_EP_ISOCH_IN_PHYS) ? 2000u : 50000u)
#else
#define CMD_POLLS 50000u
#endif
    for (cmd_polls = 0u; cmd_polls < CMD_POLLS; cmd_polls++) {
        if ((dwc3_reg_read(DWC3_DEPCMD(ep)) & DWC3_DEPCMD_CMDACT) == 0uL) {
            break;
        }
    }
    if (cmd_polls >= CMD_POLLS) {
        dwc3_dbg_cmd_timeouts++;
        dwc3_dbg_to_ep = ep;
        dwc3_dbg_to_cmd = (uint8_t)(cmd & 0xFFu);
    } else if (cmd_polls > dwc3_dbg_max_polls) {
        dwc3_dbg_max_polls = cmd_polls;
        dwc3_dbg_max_ep = ep;
        dwc3_dbg_max_cmd = (uint8_t)(cmd & 0xFFu);
    }
#ifndef BOARD_MS2130S
    /* After a slow command handover_isr() can't know any more where the frame is: off until the next stream start or
     * output timing */
    ET1 = (cmd_polls > 255u) ? 0 : handover;
#endif
}

static __xdata uint32_t cfg_p0;
static __xdata uint32_t cfg_p1;

/* DEPCMD with all parameters 0 (stall, clear stall, start config) */
void dwc3_ep_cmd0(uint8_t ep, uint8_t cmd) {
    dwc3_ep_cmd(ep, (uint32_t)cmd, 0uL, 0uL);
}

/* DEPSTARTXFER: bits 31:16 of the command (isoch start microframe), TRB address in par1 */
static void ep_start_xfer(uint8_t ep, uint16_t cmd_hi, uint16_t trb) {
    dwc3_ep_cmd(ep, DWC3_DEPCMD_STARTTRANSFER | ((uint32_t)cmd_hi << 16), 0uL, (uint32_t)trb);
}

static __xdata uint16_t trb_at;

static void trb_word(uint32_t v) {
    dwc3_mem_write32(trb_at, v);
    trb_at += 4u;
}

/* Write a 16-byte TRB at trb_at, which then points to the next one: buffer pointer (low), 0 (high),
 * size, control */
static void trb_write(uint16_t buf, uint16_t len, uint32_t ctrl) {
    trb_word(buf);
    trb_word(0uL);
    trb_word(len);
    trb_word(ctrl);
}

/* A circular ring at trb_at: two TRBs with a buffer of len bytes each, then a link back to the first */
static __xdata uint32_t ring_ctrl;
static void trb_ring(uint16_t buf0, uint16_t buf1, uint16_t len) {
    trb_write(buf0, len, ring_ctrl);
    trb_write(buf1, len, ring_ctrl);
    trb_write(trb_at - 32u, 0u, DWC3_TRBCTL_LINK | DWC3_TRB_CTRL_HWO);
}

/* Parameter 1 of DEPCFG, bits 15:0: XferComplete (8), XferNotReady (10), EPCmdCmplt (13) */
#define EP_EV_ALL     0x2500u
#define EP_EV_NO_WAIT 0x2100u     /* without XferNotReady */
/* ... and bits 23:16: bInterval - 1 */
#define EP_INTERVAL(n) ((uint32_t)((n) - 1u) << 16)

/* DEPCFG + DEPXFERCFG (1 resource) for an IN endpoint, then enable it in DALEPENA */
static void ep_in_cfg(uint8_t phys_ep, uint16_t mps, uint32_t p0_bits, uint32_t p1_bits) {
    cfg_p0 = p0_bits | (uint16_t)(mps << 3);
    cfg_p1 = p1_bits | ((uint32_t)phys_ep << 25);
    dwc3_ep_cmd(phys_ep, DWC3_DEPCMD_DEPCFG, cfg_p0, cfg_p1);
    dwc3_ep_cmd(phys_ep, DWC3_DEPCMD_DEPXFERCFG, 1uL, 0uL);
    cfg_p0 = dwc3_reg_read(DWC3_DALEPENA);
    dwc3_reg_write(DWC3_DALEPENA, cfg_p0 | (uint16_t)(1u << phys_ep));
}

void dwc3_ep0_cfg(uint8_t ep, uint16_t mps, uint8_t modify) {
    /*
     * DEPCFG for Control EP0:
     *   p0: EPType=0 (Control), MPS in [13:3], Action=[31:30] (0=init, 2=modify)
     *   p1: XferCompleteEn (bit 8) | XferNotReadyEn (bit 10) | USB EP num (ep in [29:25])
     */
    cfg_p0 = (uint16_t)(mps << 3);
    if (modify) cfg_p0 |= (2uL << 30);
    cfg_p1 = (uint32_t)ep << 25;
    cfg_p1 |= (1uL << 8) | (1uL << 10);
    dwc3_ep_cmd(ep, DWC3_DEPCMD_DEPCFG, cfg_p0, cfg_p1);
    if (!modify) {
        dwc3_ep_cmd(ep, DWC3_DEPCMD_DEPXFERCFG, 1uL, 0uL);
    }
}

/* The transfer of a streaming endpoint. Its functions are the ep_*() ones below; the public
 * dwc3_ep_bulk_in_*() and dwc3_ep_isoch_in_*() are thin wrappers for the two endpoints. */
typedef struct {
    uint8_t active;   /* a transfer runs */
    uint8_t rsc;      /* its resource index, needed to end it */
    uint8_t ending;   /* End Transfer issued, its EPCMDCMPLT hasn't come yet */
} ep_xfer_t;

static __xdata ep_xfer_t bulk;
static __xdata ep_xfer_t isoch;
static __xdata uint8_t bulk_clearstall_pending;
static __xdata uint32_t bulk_p0;         /* DEPCFG parameter 0 of the bulk endpoint */

static void ep_reset(__xdata ep_xfer_t *x) {
    x->active = 0u;
    x->rsc = 0u;
    x->ending = 0u;
}

#define CMDSTS_STUCK 0xFFu   /* MS2130S: the command is still running after CMD_POLLS */

/* Start at a TRB and note the resource index. Returns CMDSTS (0 = started) */
static uint8_t ep_start(__xdata ep_xfer_t *x, uint8_t ep, uint16_t cmd_hi, uint16_t trb) {
    uint32_t res;
    ep_start_xfer(ep, cmd_hi, trb);
    res = dwc3_reg_read(DWC3_DEPCMD(ep));
#ifdef BOARD_MS2130S
    if (res & DWC3_DEPCMD_CMDACT) return CMDSTS_STUCK;
#endif
    x->rsc = (uint8_t)(res >> 16) & 0x7Fu;
    return (uint8_t)((uint16_t)res >> 8) >> 4;
}

/* DEPENDXFER with CmdIOC (bit 8), ForceRM (bit 11) and the saved resource index (bits 22:16).
 * The core signals completion asynchronously via EPCMDCMPLT (ev_type = 7). */
static void ep_stop(__xdata ep_xfer_t *x, uint8_t ep) {
    if (!x->active || x->ending) return;
    x->ending = 1u;
    x->active = 0u;
    dwc3_ep_cmd(ep, DWC3_DEPCMD_ENDTRANSFER | DWC3_DEPCMD_CMDIOC | DWC3_DEPCMD_FORCERM
                    | ((uint32_t)x->rsc << 16), 0uL, 0uL);
}

void dwc3_ep_bulk_in_reset_state(void) {
    ep_reset(&bulk);
    bulk_clearstall_pending = 0u;
}

void dwc3_ep_isoch_in_reset_state(void) {
    ep_reset(&isoch);
}

uint8_t dwc3_ep_bulk_in_is_ending(void) {
    return bulk.ending;
}

uint8_t dwc3_ep_isoch_in_is_ending(void) {
    return isoch.ending;
}

uint8_t dwc3_ep_isoch_in_is_active(void) {
    return isoch.active;
}

void dwc3_ep_start_cfg(void) {
    /* Reset resource allocation for all non-EP0 endpoints ONCE in SET_CONFIGURATION (XferRscIdx = 2) */
    dwc3_ep_cmd(0, DWC3_DEPCMD_DEPSTARTCFG | (2uL << 16), 0uL, 0uL);
}

void dwc3_ep_bulk_in_cfg(uint16_t mps, uint8_t max_burst) {
    /*
     * Bulk IN EP 0x83 -> phys EP 7 (IN endpoint n is physical 2n + 1).
     * DEPCFG: EPType=2 (Bulk, bits 2:1), MPS=[13:3], FIFONum=1 ([21:17]), BrstSiz=[25:22]
     */
    bulk_p0 = (2uL << 1) | (1uL << 17) | ((uint32_t)(max_burst & 0x0Fu) << 22);
    ep_in_cfg(DWC3_EP_BULK_IN_PHYS, mps, bulk_p0, EP_EV_ALL);
    bulk_p0 |= (2uL << 30) | (uint16_t)(mps << 3);   /* Modify, for bulk_events() */
    dwc3_ep_bulk_in_reset_state();
}

/*
 * XferNotReadyEn (bit 10) of the idle bulk endpoint, everything else unchanged. The event says that the host
 * waits for data: it starts a stream. While the packetizer feeds the endpoint it came for nearly every payload
 * and meant nothing: ~6000 per second at 2560x1440. A main loop busy for some ms then found the 64-entry event
 * buffer full, and with EP 0 events lost USB can be dead until a replug. Only while no transfer runs: changed
 * during one, no more data came.
 */
static void bulk_events(uint16_t ev) {
    cfg_p1 = ((uint32_t)DWC3_EP_BULK_IN_PHYS << 25) | ev;
    dwc3_ep_cmd(DWC3_EP_BULK_IN_PHYS, DWC3_DEPCMD_DEPCFG, bulk_p0, cfg_p1);
}

void dwc3_ep_isoch_in_cfg(void) {
    /*
     * Physical EP for Isoch IN EP 0x82 -> phys EP 5.
     * DEPCFG: EPType=1 (Isoch, bits 2:1), MPS=[13:3], FIFONum=2 ([21:17]), BrstSiz=0
     * Note: XferInProgressEn (bit 9) is intentionally NOT enabled because the
     * hardware audio packetizer manages the circular TRB ring autonomously;
     * enabling bit 9 generates 1000 events/sec and risks overflowing the 64-entry
     * DWC3 Event Buffer during HDMI hot-plug PHY lock delays.
     */
    ep_in_cfg(DWC3_EP_ISOCH_IN_PHYS, UAC_EP_LEN, (1uL << 1) | (2uL << 17), EP_INTERVAL(4u) | EP_EV_ALL);
    dwc3_ep_isoch_in_reset_state();
}

void dwc3_ep_intr_in_cfg(void) {
    /*
     * HID Interrupt IN EP 0x84 -> phys EP 9. It exists only so the HID interface
     * descriptor is valid for Linux usbhid; no transfer is ever started, so the
     * core answers every host poll with NAK / NRDY.
     * DEPCFG: EPType=3 (Interrupt, bits 2:1), MPS=[13:3], FIFONum=3 ([21:17]; TX FIFO 3
     * is sized by the boot ROM, GTXFIFOSIZ3 = 0x02C90184).
     * No event enables (no XferNotReady per poll).
     */
    ep_in_cfg(DWC3_EP_HID_IN_PHYS, 64u, (3uL << 1) | (3uL << 17), EP_INTERVAL(16u));
}

void dwc3_ep_bulk_in_start(uint16_t buf_addr, uint16_t len) {
    if (bulk.ending || bulk.active) return;

    trb_at = DWC3_DMA_BULK_TRB;
    trb_write(buf_addr, len,
              DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC);
    ep_start(&bulk, DWC3_EP_BULK_IN_PHYS, 0u, DWC3_DMA_BULK_TRB);
    bulk.active = 1u;
}

void dwc3_ep_bulk_in_on_xfer_complete(void) {
    bulk.active = 0u;
}

void dwc3_ep_bulk_in_stop(void) {
    handover_stop();
    ep_stop(&bulk, DWC3_EP_BULK_IN_PHYS);
}

void dwc3_ep_bulk_in_clear_halt(void) {
    if (bulk.ending) {
        /* Defer CLEARSTALL until DEPENDXFER's EPCMDCMPLT arrives */
        bulk_clearstall_pending = 1u;
    } else {
        dwc3_ep_cmd0(DWC3_EP_BULK_IN_PHYS, DWC3_DEPCMD_CLEARSTALL);
    }
}

void dwc3_ep_bulk_in_on_cmd_complete(void) {
    if (!bulk.ending) return;
    bulk.ending = 0u;
    /* Before CLEARSTALL, which makes the core report again that the host waits: that starts the next stream */
    bulk_events(EP_EV_ALL);
    if (bulk_clearstall_pending) {
        bulk_clearstall_pending = 0u;
        dwc3_ep_cmd0(DWC3_EP_BULK_IN_PHYS, DWC3_DEPCMD_CLEARSTALL);
    }
}

void dwc3_ep_bulk_in_prepare_hw_ring(void) {
    /* Must be called while hardware video packetizer is stopped (0xF120 = 0x80)
     * so 8051 TRB writes never race with 0xF12x hardware TRB length updates. */
#ifdef BOARD_MS2130S
#define RING_LEN 12u    /* start with two header-only payloads, like stock */
#else
#define RING_LEN 0u
#endif
    trb_at = DWC3_DMA_BULK_TRB;
    ring_ctrl = DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_CSP | DWC3_TRB_CTRL_HWO;
    trb_ring(DWC3_DMA_VID_BUF0, DWC3_DMA_VID_BUF1, RING_LEN);
}

void dwc3_ep_bulk_in_kick_hw_ring(void) {
    if (bulk.ending || bulk.active) return;

    bulk_events(EP_EV_NO_WAIT);
    /* At BUF0, which the packetizer fills first too */
    ep_start(&bulk, DWC3_EP_BULK_IN_PHYS, 0u, DWC3_DMA_BULK_TRB);
    bulk.active = 1u;
#ifndef BOARD_MS2130S
    handover_start(bulk.rsc, video_is_fast_fill());
#endif
}

void dwc3_ep_isoch_in_prepare_hw_ring(void) {
    /* Populate circular 3-TRB Isoch IN ring while 0xF100 = 0x00:
     * a packet per TRB */
    trb_at = DWC3_DMA_AUDIO_TRB;
    ring_ctrl = DWC3_TRBCTL_ISOCHRONOUS_FIRST | DWC3_TRB_CTRL_CSP | DWC3_TRB_CTRL_HWO;
    trb_ring(DWC3_DMA_AUDIO_BUF, DWC3_DMA_AUDIO_BUF1, AUDIO_PKT_LEN);
}

static __xdata uint16_t isoch_first;     /* microframe the running transfer starts at */

/* 1 = microframe uf is shortly before the running transfer's first one. The start is 16 microframes after the
 * event, plus 8 for each of up to 64 tries; further back it is a later one, with the 16 bits wrapped */
uint8_t dwc3_ep_isoch_in_before_start(uint16_t uf) {
    return (isoch.active && (uint16_t)(isoch_first - 1u - uf) < 16u + 64u * 8u) ? 1u : 0u;
}

void dwc3_ep_isoch_in_kick_hw_ring(uint16_t cur_uframe) {
    uint16_t target_uf = (uint16_t)((cur_uframe + 16u) & 0xFFF8u);
    uint8_t sts, tries = 64u;

    if (isoch.ending || isoch.active) return;

    /* An event that waited in the queue names a microframe that is over by now: try the ones after it */
    do {
        sts = ep_start(&isoch, DWC3_EP_ISOCH_IN_PHYS, target_uf, DWC3_DMA_AUDIO_TRB);
#ifdef BOARD_MS2130S
        if (sts == CMDSTS_STUCK) return;        /* the watchdog poll tries again */
#endif
        isoch_first = target_uf;
        target_uf += 8u;
    } while (sts == DWC3_CMDSTS_BUS_EXPIRY && --tries);

    if (sts == 0u) isoch.active = 1u;
}

void dwc3_ep_isoch_in_stop(void) {
    ep_stop(&isoch, DWC3_EP_ISOCH_IN_PHYS);
}

void dwc3_ep_isoch_in_on_cmd_complete(void) {
    isoch.ending = 0u;
}

void dwc3_ep_isoch_in_force_end_done(void) {
    /* EPCMDCMPLT for End Transfer never arrived: drop the pending state so the
     * audio path can re-arm (see audio_watchdog_poll). */
    isoch.ending = 0u;
    isoch.active = 0u;
}

void dwc3_ep_isoch_in_on_xfer_complete(void) {
    isoch.active = 0u;
}

static __xdata ep_xfer_t ep0;
static __xdata uint8_t ep0_last;                 /* the endpoint that the last transfer was started on */

static void ep0_start(uint8_t ep, uint16_t trb) {
    ep0_last = ep;
    ep_start(&ep0, ep, 0u, trb);
}

/* Ends that transfer, for a bus reset that came while it ran. The wait is the one that Linux has after this command on
 * older versions of the core; not tried without */
void dwc3_ep0_stop(void) {
    dwc3_ep_cmd(ep0_last, DWC3_DEPCMD_ENDTRANSFER | DWC3_DEPCMD_FORCERM | ((uint32_t)ep0.rsc << 16), 0uL, 0uL);
    delay_10us(10u);
}

void dwc3_ep0_start_trb(uint8_t ep, uint16_t buf_addr, uint16_t len, uint32_t trb_type) {
#ifdef BOARD_MS2130S
    uint16_t trb = ep ? DWC3_DMA_EP0_IN_TRB
                 : (trb_type == DWC3_TRBCTL_CONTROL_SETUP) ? DWC3_DMA_EP0_TRB : DWC3_DMA_EP0_OUT_TRB;
#else
#define trb DWC3_DMA_EP0_TRB
#endif
    trb_at = trb;
    trb_write(buf_addr, len, trb_type | DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_LST
                             | DWC3_TRB_CTRL_ISP_IMI | DWC3_TRB_CTRL_IOC);

    ep0_start(ep, trb);
}
#ifndef BOARD_MS2130S
#undef trb
#endif

/*
 * Control IN data stage over 1 KB (the UVC configuration descriptors): two chained TRBs,
 * as Linux dwc3 does for ep0 (first CHN, last LST | IOC, both CONTROL_DATA): 1 KB from
 * DWC3_DMA_EP0_DATA, then the rest from DWC3_DMA_EP0_DATA2. One XferComplete at the end.
 */
void dwc3_ep0_start_data_in_chained(uint16_t len1) {
    trb_at = DWC3_DMA_EP0_CHAIN_TRB;
    trb_write(DWC3_DMA_EP0_DATA, DWC3_DMA_EP0_MAXLEN,
              DWC3_TRBCTL_CONTROL_DATA | DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_CHN | DWC3_TRB_CTRL_ISP_IMI);
    trb_write(DWC3_DMA_EP0_DATA2, len1,
              DWC3_TRBCTL_CONTROL_DATA | DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_ISP_IMI
              | DWC3_TRB_CTRL_IOC);

    ep0_start(1u, DWC3_DMA_EP0_CHAIN_TRB);
}

void dwc3_ep0_stall(void) {
    dwc3_ep_cmd0(0, DWC3_DEPCMD_SETSTALL);
}

void dwc3_set_address(uint8_t addr) {
    uint32_t dcfg = dwc3_reg_read(DWC3_DCFG);
    dcfg &= ~(0x7FuL << 3);
    dcfg |= (uint16_t)(addr & 0x7Fu) << 3;
    dwc3_reg_write(DWC3_DCFG, dcfg);
}

#ifdef BOARD_MS2130S
/* The S clock generator has a 0x40-byte stride. See docs/MS2130S.md
 * for the stock channel 1 trace and the assumed 24 MHz reference. */
const __code regop_t clocks_on_table[] = {
    REG_SET(0xF003, 0xFC),
    REG_SET(0xF004, 0x6F),
    REG_SET(0xF00B, 0xFC),
    REG_SET(0xF00C, 0x7B),
    REG_CLR(0xF050, 0x01),
    REG_END
};
static const __code regop_t usb_clock_stop_table[] = {
    REG_CLR(0xD141, 0x40),
    REG_SET(0xD140, 0x07),
    REG_CLR(0xF00E, 0x02),
    REG_CLR(0xD141, 0x02),

    REG_WR (0xD148, 100),
    REG_WR (0xD149, 0x00),
    REG_WR (0xD14A, 0x00),
    REG_WR (0xD14B, 0x00),
    REG_CLR(0xD147, 0x01),
    REG_MOD(0xD140, 0xF0, 0x20),
    REG_WR (0xD143, 0x20),
    REG_WR (0xD145, 0x03),
    REG_CLR(0xD147, 0x20),
    REG_WR (0xD14F, 0x00),

    REG_CLR(0xD140, 0x07),
    REG_END
};

static void ms2130s_usb_clock_init(void) {
    run_table(clocks_on_table);
    run_table(usb_clock_stop_table);
    delay_10us(50u);
    REG_PLL_GATE |= 2u;
    XREG(0xD141) |= 2u;
    XREG(0xD150) = 1u;
    /* The stock loop is bounded. On a live link we also saw 2 and 3. */
    for (uint8_t n = 0; n < 100u; n++) {
        if ((XREG(0xD156) & 7u) == 7u) break;
        delay_10us(50u);
    }
    REG_CLK_USB0 &= 0xBFu;
    REG_CLK_USB1 |= 3u;
}
#else
/*
 * PLL1: the clock of the USB core's bus and SRAM and of the 0xF120 packetizer (not of the USB link: that has
 * its own). Fout = 24 MHz / 3 x N / 3 with N - 1 = 0xD113 << 1 | 0xD112: stock N = 94 = 250.7 MHz.
 * The packetizer moves 1.527 B per clock, so this is what limits a video stream: 383 MB/s at 250.7 MHz, 429 at
 * 283, 452 at 309, and from 320 MHz on the 458 MB/s that the USB link takes.
 */
#define PLL1_N_LOW   0x01u               /* 0xD112 */
#define PLL1_N_250   0x2Eu               /* 0xD113 */
static const __code uint8_t pll1_cfg[8] = { 0x02, PLL1_N_LOW, PLL1_N_250, 0xF2, 0x02, 0x00, 0x10, 0x04 };
/* 0xD113 of the clocks (usb_level): MHz = 16 x (n + 1) / 3. 309 MHz: 2560x1440 at 60 fps (video_is_60) */
__xdata uint8_t usb_dbg_pll1_n[3] = { PLL1_N_250, 0x3Bu, 0x39u };

/* The bus clock. Works with USB up and transfers running: the PLL stays locked
 * and is moved in steps of 5.3 MHz, so it doesn't overshoot */
void dwc3_bus_clock(uint8_t level) {
    uint8_t to = usb_dbg_pll1_n[level];
    uint8_t n = XREG(0xD113);
    while (n != to) {
        if (n < to) n++; else n--;
        XREG(0xD113) = n;
        delay_10us(5u);
    }
}

#endif

#ifdef BOARD_MS2130S
__xdata uint32_t usb_dbg_pipectl;   /* GUSB3PIPECTL after the core reset, before our change */
#endif
__xdata uint8_t usb_dbg_halted;  /* after a restart: 1 = the controller stopped by itself, 0 = reset */

void dwc3_stop(void) {
    dwc3_reg_write(DWC3_DCTL, dwc3_reg_read(DWC3_DCTL) & ~DWC3_DCTL_RUN_STOP);
}

/* What stock does at 0x3240 to connect anew: stop the controller, wait, set it up. It reports the
 * halt only once its events are taken; the core reset is for the case that it never does. Over USB 3.0
 * a host with a control transfer in progress still notices only after 5 s (docs/MS2130S.md). */
void dwc3_disconnect(void) {
    dwc3_stop();
    usb_dbg_halted = 0u;
    for (uint8_t n = 200u; n && !usb_dbg_halted; n--) {
        dwc3_reg_write(DWC3_GEVNTCOUNT0, dwc3_reg_read(DWC3_GEVNTCOUNT0));
        if (dwc3_reg_read(DWC3_DSTS) & DWC3_DSTS_DEVCTRLHLT) usb_dbg_halted = 1u;
    }
    dwc3_reg_write(DWC3_DCTL, (dwc3_reg_read(DWC3_DCTL) & ~DWC3_DCTL_RUN_STOP) | DWC3_DCTL_CSFTRST);
    delay_ms(200u);
}

void dwc3_leave(void) {
    dwc3_disconnect();
    for (uint8_t n = 5u; n; n--) delay_ms(200u);
}

void dwc3_core_init(void) {
    uint32_t r;

#ifdef BOARD_MS2130S
    /* The clock runs on through a requested restart, as in stock's reconnect. After a hang it is
     * suspect too */
    if (restart_dbg_why == RESTART_REQUEST) goto clock_runs;
retry_reset:
    ms2130s_usb_clock_init();
clock_runs:
    XREG(0xF73D) |= 3u; /* stock 0x5BDA, before the PHY writes */
#else
retry_reset:
    /* 1. Power up & lock PLL1 (250 MHz), enable USB3 clocks & PHY wrappers */
    pll_start(0xD110u, 0x01u, 0x04u, pll1_cfg);
    REG_CLK_SYS0 &= (uint8_t)~0x04;
    REG_CLK_USB0 |= 0x40;
    REG_CLK_USB1 |= 0x03;
#endif

    REG_USBPHY_09 = 0x02;
    REG_USBPHY_21 = 0x03;

    /* 2. Device Core Soft Reset (DCTL.CSFTRST) */
    r = dwc3_reg_read(DWC3_DCTL);
    dwc3_reg_write(DWC3_DCTL, r | DWC3_DCTL_CSFTRST);
    /* Retry clock and core setup if reset never completes: without the core there is no USB, so there is
       nothing else to go on with. Never configure endpoints while CSFTRST is asserted. */
    for (uint16_t n = 50000u; dwc3_reg_read(DWC3_DCTL) & DWC3_DCTL_CSFTRST; ) {
        if (--n == 0u) goto retry_reset;
    }

    /* 3. Configure Event Buffer 0 at DMA RAM 0xFA00 (256 bytes) */
    dwc3_reg_write(DWC3_GEVNTADRLO0, (uint32_t)DWC3_DMA_EVT_BUF);
    dwc3_reg_write(DWC3_GEVNTADRHI0, 0uL);
    dwc3_reg_write(DWC3_GEVNTSIZ0, (uint32_t)DWC3_DMA_EVT_SIZE);
    dwc3_reg_write(DWC3_GEVNTCOUNT0, 0uL);

    /* 4. Global & USB 2.0 PHY configuration */
    r = dwc3_reg_read(DWC3_GFLADJ);
    dwc3_reg_write(DWC3_GFLADJ, r | (1uL << 14));

    dwc3_reg_write(DWC3_GUSB2PHYCFG0, 0x0000140FuL);

    r = dwc3_reg_read(DWC3_GPMSTS);
    dwc3_reg_write(DWC3_GPMSTS, r & ~0x00000002uL);

    /* GCTL: PRTCAPDIR = 2 (Device mode) */
    r = dwc3_reg_read(DWC3_GCTL);
    r = (r & ~(3uL << 12)) | (2uL << 12);
    dwc3_reg_write(DWC3_GCTL, r);

    /* 5. DCFG: SuperSpeed capable (DEVSPD = 4), or High-Speed only (DEVSPD = 0) when the
     *    saved force-USB 2.0 setting is on (settings_init() has run by now) */
    dwc3_forced_hs = (settings_get(SETTING_FORCE_USB2) == 1u) ? 1u : 0u;
    r = dwc3_reg_read(DWC3_DCFG);
    r = (r & ~0x07uL) | (dwc3_forced_hs ? 0x00uL : 0x04uL);
    dwc3_reg_write(DWC3_DCFG, r);

    /* 6. Initialize EP0-OUT (0) & EP0-IN (1) with 512B initial MPS */
    dwc3_ep_cmd0(0, DWC3_DEPCMD_DEPSTARTCFG);
    dwc3_ep0_cfg(0, 512u, 0);
    dwc3_ep0_cfg(1, 512u, 0);
    dwc3_reg_write(DWC3_DALEPENA, 0x00000003uL);

    /* 7. Enable Device Events (USBRST, CONNECTDONE, ULSTCHNG, etc.) */
    dwc3_reg_write(DWC3_DEVTEN, 0x00000C56uL);

    /* 8. Arm initial EP0 SETUP TRB */
    dwc3_ep0_start_trb(0, DWC3_DMA_EP0_SETUP, 8u, DWC3_TRBCTL_CONTROL_SETUP);

    /* 9. GUSB3PIPECTL + final MS2130 USB3 PHY wrapper configuration */
    r = dwc3_reg_read(DWC3_GUSB3PIPECTL0);
#ifdef BOARD_MS2130S
    /* Stock sets only bit 24 here. Bit 17 lets the core suspend the USB 3 PHY; the MS2130
     * needs it. Clearing it did not stop the stalls that uvc_stall_poll() handles. */
    usb_dbg_pipectl = r;
    dwc3_reg_write(DWC3_GUSB3PIPECTL0, (r | 0x01000000uL) & ~0x00020000uL);
#else
    dwc3_reg_write(DWC3_GUSB3PIPECTL0, r | 0x01020000uL);
#endif

    REG_USB_MISC  = 0x00;
    REG_USBPHY_15 = 0x01;
#ifdef BOARD_MS2130S
    XREG(0xF72A) = 0u;
    XREG(0xF73C) |= 2u;
#else
    REG_VPLL_2A   = 0x00;
#endif

    /* 10. Connect to host (DCTL.RUN_STOP) */
    r = dwc3_reg_read(DWC3_DCTL);
    dwc3_reg_write(DWC3_DCTL, r | DWC3_DCTL_RUN_STOP);
}
