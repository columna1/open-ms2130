/* SPDX-License-Identifier: MIT */
#include "ms2130_regs.h"
#include "restart.h"
#include "flash_update.h"
#include "uvc.h"
#include "audio.h"

#ifndef restart_note
#define restart_note ((volatile __xdata uint8_t *)RESTART_NOTE)
#endif

__xdata uint8_t restart_dbg_why;
__xdata uint8_t restart_due = 0u;
static __xdata uint8_t restart_load = 0u;    /* restart through the ROM */
static __xdata uint8_t restart_ticks = 0u;   /* 10 Hz polls until the restart, 0 = none asked for */

uint8_t restart_init(void) {
    restart_dbg_why = RESTART_COLD;
    if (restart_note[0] == 0x52u && restart_note[1] == 0x53u && restart_note[2] == 0x54u)
        restart_dbg_why = restart_note[3];
    restart_note[0] = 0u;
    return restart_dbg_why;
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
    if (!restart_ticks) return;
    if (flash_update_state == FLASH_UPDATE_ACTIVE) {
        restart_ticks = 0u;
        return;
    }
    /* The image's first 4 KB are being written again; the header is only in RAM until that is done */
    if (trial_dbg_state >= TRIAL_CHECK && trial_dbg_state <= TRIAL_WRITE) return;
    if (--restart_ticks) {
        audio_stream_stop();
        uvc_stream_stop();
        return;
    }
    restart_due = restart_load ? RESTART_DUE_ROM : RESTART_DUE_RAM;
}

/* The reset takes effect at once. The loop only runs if there was none: the watchdog then starts the
 * old firmware again, and the host sees that the card has not changed. */
void restart_go_rom(void) __naked {
#ifdef __SDCC
    __asm
        mov     _BOOT_FROM_RAM,#0
        mov     _CPU_RESET,#1
00001$:
        sjmp    00001$
    __endasm;
#endif
}

/* Like the watchdog: no interrupts, bank 0, a fresh stack, and "return" to address 0 */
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
        mov     sp,#7
        clr     a
        push    acc
        push    acc
        reti
    __endasm;
#endif
}
