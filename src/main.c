/* SPDX-License-Identifier: MIT */
#include "ms2130_regs.h"
#include "spi_flash.h"
#include "usb_hid.h"
#include "video.h"
#include "audio.h"
#include "hdmirx.h"
#include "nosig.h"
#include "uvc.h"
#include "settings.h"
#include "edid.h"
#ifdef BOARD_MS2131
#include "hdmitx.h"
#include "codec.h"
#endif

/*
 * open-ms2130 open-source MS2130 USB 3.0 HDMI capture firmware.
 *
 * Safe-boot architecture:
 *   1. Initialize hardware SPI & Synopsys DWC3 USB HID flasher FIRST so
 *      USB flashing is available as early as possible. This still depends
 *      on an intact boot image, working SPI and USB initialization.
 *   2. Polls the DWC3 Event Buffer directly in the main loop (avoiding ISR
 *      reentrancy hazards on the 8051 SFR-to-AXI register bridges).
 */

/*
 * SDCC's stock crtxinit (__mcs51_genXINIT) copies initialized __xdata variables
 * with `movx @r0`, using P2 as the high address byte. The MS2130 8051 core does
 * NOT page `movx @Ri` through P2 (P2 is a real GPIO port here, P2.2 = SPI CS), so
 * the copy lands in XDATA page 0 (0x00xx) and every initialized __xdata variable
 * (XISEG, 0x1000+) starts out as power-on garbage. Redo the copy with 16-bit
 * `movx @dptr` before anything else runs. Verify with `ms2130_reg dump 140C 7C`
 * vs the XINIT bytes in the .ihx (see docs/DEVELOPMENT.md).
 */
#ifdef LUCC_NATIVE
void xinit_fixup(void);
#else
#ifndef LUCC_STARTUP
static
#endif
void xinit_fixup(void) __naked {
    __asm
        mov     r6,#<l_XINIT
        mov     r7,#>l_XINIT
        mov     a,r6
        orl     a,r7
        jz      00003$
        mov     r0,#<s_XINIT
        mov     r1,#>s_XINIT
        mov     r2,#<s_XISEG
        mov     r3,#>s_XISEG
00001$:
        mov     dpl,r0
        mov     dph,r1
        clr     a
        movc    a,@a+dptr
        inc     dptr
        mov     r0,dpl
        mov     r1,dph
        mov     dpl,r2
        mov     dph,r3
        movx    @dptr,a
        inc     dptr
        mov     r2,dpl
        mov     r3,dph
        mov     a,r6
        jnz     00002$
        dec     r7
00002$:
        dec     r6
        mov     a,r6
        orl     a,r7
        jnz     00001$
00003$:
        ret
    __endasm;
}

#endif

#ifdef LUCC_STARTUP
extern void firmware_main(void);
#endif
void main(void) {
#ifndef LUCC_NATIVE
    /* Keep interrupts masked; DWC3 events are polled cleanly in the main loop */
    IE = 0x00;

    /* Must run first: initialize XISEG (see xinit_fixup) */
    xinit_fixup();

    /* Early GPIO defaults */
    P2_0 = 1;
    P3_0 = 0;
    P3_DIR |= 0x02;

    /* 1. Bring up hardware SPI & USB DWC3 / HID flasher interface FIRST */
    spi_flash_init();
    /* Read the USB speed policy before starting the controller. */
#ifdef LUCC_STARTUP
    rescue_settings_init();
#else
    settings_init();
#endif
    usb_hid_init();

#endif
#ifdef LUCC_STARTUP
    /* No timeout or saved bypass. A cold boot always waits in SDCC code. */
    usb_hid_wait_for_trial();
    firmware_main();
#else
#ifdef LUCC_NATIVE
    spi_flash_init();
    settings_init();
    nosig_init(); /* skipped by uvc_init() in recovery */
#endif
    /* 2. Bring up hardware video PLLs, SDRAM FRC, clock routing, timing generator & audio ASRC */
    video_init();
    audio_init();

    /* Saved defaults from SPI flash (FRC latency mode, pillarbox) override the built-in ones */
    settings_apply();

    /* 3. Load the EDID (saved custom one from SPI flash, else built-in), initialize
     *    Synopsys DWC HDMI RX & assert HPD */
    hdmirx_init(edid_init());
#ifdef BOARD_MS2131
    hdmitx_init();
    codec_init();
#endif

    /* 4. Main loop: continuously service USB DWC3, HID flasher & HDMI RX */
    for (;;) {
        usb_hid_poll();
        hdmirx_poll();
#ifdef BOARD_MS2131
        hdmitx_poll();
#endif
        uvc_poll();
        nosig_poll();
        video_genlock_poll();
    }
#endif
}
