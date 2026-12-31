/* SPDX-License-Identifier: MIT */
/*
 * Early handover of the video halves, for 2560x1440 at 60 fps.
 *
 * The packetizer (0xF120) fills two halves of 30 KB in turn and hands each to the USB core when it is full: it writes the
 * TRB and rings the bell (Update Transfer). The core needs ~5.5 us from there to the first packet. Filling takes 65 us at
 * 309 MHz, sending the other half 67, so about every second half came too late, and that cost ~2.5 us more. Without USB
 * audio there is time enough for that. With it an AMD B550 host left none, and one frame in ~30 was lost.
 *
 * The packetizer fills faster than USB sends, so a half can be handed over while it is still being filled. This does that
 * from the timer 1 interrupt, once per half, HO_MIN to HO_MAX after the packetizer has started on it: 0xF138 counts from
 * there. A half that is missed is handed over by the hardware as always, so nothing depends on the interrupt being in time.
 * Two things show that it has started: a new time stamp in the half's UVC header (SCR), and that 0xF138 has begun again
 * since the last look. The stamp alone is not enough: it is also new as soon as USB gives the half back, while the
 * other one is still being filled. Handed over then, USB overtook the packetizer and sent the old contents.
 * What must not happen is a handover of a half that will not be filled: the core would send the old contents, and the two
 * would be out of step. So not the first payload of a frame, which waits for the end of the blanking, not the short
 * ones at its end, nothing while the output runs at a lower rate, and nothing at all after a watchdog action or the switch
 * to 30 fps, until the next stream start.
 * After an interrupt that came so late that the place in the frame is not certain, it waits for the next frame.
 */
#include "handover.h"
#include "dwc3.h"
#include "hw.h"
#include "ms2130_regs.h"

__xdata uint8_t  ho_dbg_on = 1u;     /* 0 = off, from the next stream start */
__xdata uint16_t ho_dbg_early;       /* halves handed over early */
__xdata uint8_t  ho_dbg_sync;        /* frames started */
__xdata uint8_t  ho_dbg_late;        /* halves that the hardware handed over first */
__xdata uint8_t  ho_dbg_same;        /* stamps that were new before the packetizer started */
__xdata uint8_t  ho_dbg_slip;        /* interrupts that came a whole half late */

/* Ages are in units of 256 clocks of 0xF138 (bus clock / 2): 1.65 us at 309 MHz */
/* The two TRBs: control word (HWO is its bit 0), and the length 4 bytes before it */
#define TRB_HI    ((uint8_t)(DWC3_DMA_BULK_TRB >> 8))
#define TRB0_CTRL ((uint8_t)(DWC3_DMA_BULK_TRB + 12u))
#define TRB1_CTRL ((uint8_t)(DWC3_DMA_BULK_TRB + 28u))
#define BUF0_HI   ((uint8_t)(DWC3_DMA_VID_BUF0 >> 8))
#define BUF1_HI   ((uint8_t)(DWC3_DMA_VID_BUF1 >> 8))
#define HALF_HI   ((uint8_t)((DWC3_DMA_VID_BUF1 - DWC3_DMA_VID_BUF0) >> 8))   /* a full half, 30 KB */

#define HO_MIN    10u                /* the core takes the first 3 packets at once: 7 us of filling */
#define HO_MAX    32u                /* at 55 us it still helps, at 60 it doesn't */
#define HO_FULL   232u               /* of the 240 full payloads of a frame, after the first */
#define HO_NEXT   58u                /* 67 us, a half, and 28 more */
#define HO_UNIT   (39u * CPU_X)      /* CPU clocks per unit */

static __data uint8_t ho_left;       /* payloads of this frame that may still be handed over early, 0 = wait for a frame */
static __data uint8_t ho_seen0, ho_seen1;   /* byte 7 of each half's header (SCR bits 15:8) when it was last looked at */
static __data uint8_t ho_wait;       /* times in a row that the packetizer hadn't started */
static __data uint8_t ho_same;       /* 0xF138 now, if it has not begun again since the last look */
static __bit ho_half;                /* the half that is filled next */
static __bit ho_new;                 /* half 0 has the first payload of a new frame */
static __data uint8_t ho_uframe;     /* USB time of the last interrupt, 125 us */
static __xdata uint8_t ho_fid, ho_rsc;
static __xdata uint8_t ho_skip;      /* frames to leave out */
static __bit ho_ready;               /* a transfer runs, and nothing has stopped the handover since its start */

#define MEM_AT(lo, hi) do { DWC3_MEM_ADDR_L = (lo); DWC3_MEM_ADDR_H = (hi); } while (0)

/* The timer interrupts when it reaches 2^32. It has to stand still for this: a value written while it runs only counts
 * from the next overflow on */
#define TIMER_LOAD(clocks) do { \
        T1_CNT0 = (uint8_t)(0u - (clocks)); \
        T1_CNT1 = (uint8_t)((uint16_t)(0u - (clocks)) >> 8); } while (0)
#define US(us)    ((uint16_t)((us) * 24u * CPU_X))
/* Look again in so many units */
#define AGAIN_IN(units) do { \
        TIMER_LOAD((uint16_t)((units) * HO_UNIT)); \
        ho_same = (age < (uint8_t)(255u - (units))) ? (uint8_t)(age + (units)) : 255u; } while (0)

void handover_isr(void) __interrupt(3) {
    uint8_t s0, s1, age, trb;

    TR1 = 0;
    MEM_AT(4u, BUF0_HI);
    s0 = DWC3_MEM_D3;
    MEM_AT(4u, BUF1_HI);
    s1 = DWC3_MEM_D3;
    age = XREG(REG_VID_PKT_AGE);             /* the low byte first, in case it latches the others */
    age = XREG(REG_VID_PKT_AGE + 1u);
    if (XREG(REG_VID_PKT_AGE + 2u)) age = 255u;

    /* The interrupts are 100 us apart at most. After more than 250 the count in ho_left can be wrong by more than the
     * payloads that HO_FULL leaves out: start again, at a change of the frame ID that is really the start of a frame */
    DWC3_REG_ADDR_L = (uint8_t)DWC3_DSTS;
    DWC3_REG_ADDR_H = (uint8_t)(DWC3_DSTS >> 8);
    trb = (uint8_t)(DWC3_REG_D0 >> 3) | (uint8_t)(DWC3_REG_D1 << 5);         /* SOFFN, bits 7:0 */
    if ((uint8_t)(trb - ho_uframe) > 2u) {
        ho_left = 0u;
        ho_new = 0;
        ho_fid = 0x80u;
    }
    ho_uframe = trb;

    if (!ho_left) {                          /* wait for a frame: its first payload is always in half 0, and is left out */
        ho_seen0 = s0;
        ho_seen1 = s1;
        if (ho_new) {                        /* by now 0xF138 counts for that payload */
            ho_new = 0;
            ho_left = HO_FULL;
            ho_half = 1;
            ho_dbg_sync++;
        } else {
            MEM_AT(0u, BUF0_HI);
            s0 = DWC3_MEM_D1 & 1u;
            if (s0 != ho_fid) {
                if (ho_skip) ho_skip--;
                else if (ho_fid <= 1u) ho_new = 1;
                ho_fid = s0;
            }
        }
        AGAIN_IN(20u);                       /* 33 us */
        goto out;
    }

    s0 ^= ho_seen0;                          /* now: not 0 = a new stamp */
    s1 ^= ho_seen1;
    if (s0 && s1) {                          /* late, by a whole half or more: leave out what may have been missed */
        ho_dbg_slip++;
        ho_seen0 ^= s0;
        ho_seen1 ^= s1;
        ho_left = (ho_left > 4u) ? ho_left - 4u : 0u;
        MEM_AT(TRB0_CTRL, TRB_HI);               /* the half that isn't the core's is being filled, the other one is next */
        ho_half = (DWC3_MEM_D0 & 1u) ? 0 : 1;
        goto wait;
    }
    if (ho_half ? !s1 : !s0) goto wait;
    if (age >= (uint8_t)(ho_same - 3u)) {    /* the counter is still that of the other half */
        ho_dbg_same++;
        goto wait;
    }
    if (age < HO_MIN) {                      /* 12 us later */
        TIMER_LOAD((uint16_t)(7u * HO_UNIT));
        ho_same = age + 7u;
        goto out;
    }
    ho_seen0 ^= s0;
    ho_seen1 ^= s1;
    ho_wait = 0u;
    trb = ho_half ? TRB1_CTRL : TRB0_CTRL;
    MEM_AT(trb, TRB_HI);
    if (age >= HO_MAX || (DWC3_MEM_D0 & 1u)) {
        ho_dbg_late++;
    } else {
        MEM_AT(trb - 4u, TRB_HI);
        DWC3_MEM_D0 = 0x00u;
        DWC3_MEM_D1 = HALF_HI;
        DWC3_MEM_D2 = 0x00u;
        DWC3_MEM_D3 = 0x00u;
        MEM_AT(trb, TRB_HI);
        DWC3_MEM_D0 = (uint8_t)(DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_CSP | DWC3_TRB_CTRL_HWO);
        DWC3_MEM_D1 = 0x00u;
        DWC3_MEM_D2 = 0x00u;
        DWC3_MEM_D3 = 0x00u;
        DWC3_REG_ADDR_L = (uint8_t)DWC3_DEPCMD(DWC3_EP_BULK_IN_PHYS);
        DWC3_REG_ADDR_H = (uint8_t)(DWC3_DEPCMD(DWC3_EP_BULK_IN_PHYS) >> 8);
        DWC3_REG_D0 = DWC3_DEPCMD_UPDATETRANSFER;
        DWC3_REG_D1 = (uint8_t)(DWC3_DEPCMD_CMDACT >> 8);
        DWC3_REG_D2 = ho_rsc;
        DWC3_REG_D3 = 0x00u;
        ho_dbg_early++;
    }
    ho_half = !ho_half;
    ho_left--;
    if (age > 40u) age = 40u;
    /* The next one starts 67 us (41 units) after this one: be there 28 us later */
    ho_same = HO_NEXT;
    TIMER_LOAD((uint16_t)((uint8_t)(HO_NEXT - age) * (uint8_t)HO_UNIT));
    goto out;

wait:                                        /* twice soon, then seldom: while USB stands still for a control request, the main */
    if (ho_wait < 3u) {                      /* loop has to answer that */
        ho_wait++;
        AGAIN_IN(11u);
    } else {
        AGAIN_IN(60u);
    }
out:
    T1_CNT2 = 0xFFu;
    T1_CNT3 = 0xFFu;
    TF1 = 0;
    TR1 = 1;
}

/* Anew, from the start of a frame. The first ones are left out: a new timing only counts from an output VSYNC on */
static void handover_begin(void) {
    ho_left = 0u;
    ho_new = 0;
    ho_fid = 0x80u;                          /* not known yet */
    ho_skip = 4u;
    TR1 = 0;
    TIMER_LOAD(US(40u));
    T1_CNT2 = 0xFFu;
    T1_CNT3 = 0xFFu;
    TF1 = 0;
    TR1 = 1;
    ET1 = 1;
}

static void handover_off(void) {
    ET1 = 0;
    TR1 = 0;
}

void handover_stop(void) {
    ho_ready = 0;
    handover_off();
}

void handover_rate(uint8_t fast) {
    if (!fast) handover_off();
    else if (ho_ready && !ET1) handover_begin();
}

/* Also with a slow output: a stream can start while the input still changes to 60 Hz */
void handover_start(uint8_t rsc, uint8_t fast) {
    if (!ho_dbg_on) return;
    ho_rsc = rsc;
    ho_ready = 1;
    handover_rate(fast);
}
