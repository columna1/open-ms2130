/* SPDX-License-Identifier: MIT */
#include "ms2130_regs.h"
#include "board.h"
#include "restart.h"
#include "flash_update.h"
#include "trial_boot.h"
#include "uvc.h"
#include "audio.h"

#ifndef restart_note
#define restart_note ((volatile __xdata uint8_t *)RESTART_NOTE)
#endif

__xdata uint8_t restart_dbg_why;
#ifdef BOARD_MS2130S
__xdata uint8_t restart_due;
static __xdata uint8_t restart_load;    /* restart through the ROM */
static __xdata uint8_t restart_ticks;   /* 10 Hz polls until the restart, 0 = none asked for */
#endif

uint8_t restart_init(void) {
    restart_dbg_why = RESTART_COLD;
    if (restart_note[0] == 0x52u && restart_note[1] == 0x53u && restart_note[2] == 0x54u)
        restart_dbg_why = restart_note[3];
    restart_note[0] = 0u;
#ifdef BOARD_MS2130S
    if (restart_dbg_why == RESTART_COLD) restart_note[4] = 0u;
    else if (restart_dbg_why == RESTART_WATCHDOG && restart_note[4] != 1u) restart_dbg_why = RESTART_HUNG;
#endif
    return restart_dbg_why;
}

#if defined(BOARD_MS2130S) || defined(HAS_TRIAL_BOOT)
#define USB_WORKS_TICKS  30u     /* ~3 s */
void restart_usb_tick(uint8_t configured) {
    static __xdata uint8_t ticks;
    if (ticks >= USB_WORKS_TICKS) return;
    if (!configured) ticks = 0u;
    else if (++ticks >= USB_WORKS_TICKS) {
        restart_usb_works();
        flash_trial_usb_works();
    }
}
#endif

#ifdef BOARD_MS2130S
void restart_usb_works(void) {
    restart_note[4] = 1u;
}

void restart_request(uint8_t val) {
    /* The old firmware is still the one in RAM, but a half-written image needs it to go on */
    if (!(val & 1u) || flash_update_state == FLASH_UPDATE_ACTIVE) return;
    restart_note[3] = RESTART_REQUEST;
    restart_load = 0u;
    restart_ticks = 2u;
}

void restart_reload(void) {
    if (flash_update_state == FLASH_UPDATE_ACTIVE) return;
    restart_load = 1u;
    restart_ticks = 2u;
}

/* 100..200 ms after the request, so that the host has had its answer. The streams end one poll earlier. */
void restart_tick(void) {
    /* While the image's first 4 KB are being written again, the header is only in RAM until that is done */
    if (!restart_ticks || flash_trial_writing()) return;
    if (flash_update_state == FLASH_UPDATE_ACTIVE) {
        restart_ticks = 0u;
        return;
    }
    if (--restart_ticks) {
        audio_stream_stop();
        uvc_stream_stop();
        return;
    }
    restart_due = restart_load ? RESTART_DUE_ROM : RESTART_DUE_RAM;
}

#else
void restart_request(uint8_t val) {
    /* While the image's first 4 KB are being written again, the header is only in RAM */
    if (!(val & 1u) || flash_trial_writing()) return;
    restart_note[3] = RESTART_REQUEST;
    restart_go();
}
#endif

/* Leave the note. Then the MS2130S goes on like its watchdog: no interrupts, bank 0, a fresh stack, and "return" to
 * address 0. The others reset the 8051, an MS2130 from the crystal: reset while it ran from PLL0, it hung until a replug */
void restart_go(void) __naked {
#ifdef __SDCC
    __asm
        clr     ea
        mov     psw,#0
        mov     dptr,#0x1FE4
        mov     a,#0x52
        movx    @dptr,a
        inc     dptr
        inc     a
        movx    @dptr,a
        inc     dptr
        inc     a
        movx    @dptr,a
#ifdef BOARD_MS2130S
        mov     sp,#7
        clr     a
        push    acc
        push    acc
        reti
#else
#if CPU_X > 1u
        mov     dptr,#0xFF13        ; REG_CPU_CLK
        clr     a
        movx    @dptr,a
#endif
        mov     dptr,#0xFFFF        ; REG_CPU_RESET
        mov     a,#1
        movx    @dptr,a
00001$:
        sjmp    00001$
#endif
    __endasm;
#endif
}
