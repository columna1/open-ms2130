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
 *      ms213x_flash can always recover/update over USB without falling back
 *      to an external SPI programmer.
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
static void xinit_fixup(void) __naked {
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

#ifdef BOARD_MS2131
/* The three LEDs, as the stock firmware drives them: a pin low lights its LED. The two by the HDMI
 * ports show a locked HDMI input and a monitor on HDMI OUT, the one by the USB port an open video
 * stream. Colours differ by board, and on U166-C-V1_2 the USB one is always on. P3.x = 0 makes the
 * P2 pin an output. */
__sbit __at(0xA6) LED_OUT;   /* P2.6 */
__sbit __at(0xA7) LED_IN;    /* P2.7 */
__sbit __at(0xB6) LED_OUT_D; /* P3.6 */
__sbit __at(0xB7) LED_IN_D;  /* P3.7 */
#define LED_CAPTURE P2_0

static void led_poll(void) {
    LED_IN = !hdmirx_is_locked();
    LED_OUT = !hdmitx_has_monitor();
    LED_CAPTURE = !uvc_is_streaming();
}
#endif

#ifdef BOARD_MS2130S
/* 1 = this boot cleared the flash header, so the next power-up should enter the mask ROM loader */
__xdata uint8_t trial_dbg_cleared = 0u;
static __xdata uint8_t trial_buf[SPI_UID_LEN];

/*
 * One-shot boot: the image runs from RAM, so clear its own header magic in flash before touching
 * USB. If USB never comes up, a replug finds no valid image and the ROM's USB loader (345f:0001)
 * takes over, without opening the case. Only write after reading the magic: that proves the SPI
 * path works, and spi_wait_busy() would hang on a dead one.
 */
static void trial_clear_header(void) {
    uint8_t seen = 0u;
    for (uint8_t n = 0; n < 8u; n++) {
        spi_flash_read(0uL, trial_buf, 2u);
        if (trial_buf[0] == 0x3Cu && trial_buf[1] == 0xC3u) {
            seen = 1u;
            trial_buf[0] = 0u;
            trial_buf[1] = 0u;
            spi_flash_write_page(0uL, trial_buf, 2u);
        } else if (seen && trial_buf[0] == 0u && trial_buf[1] == 0u) {
            trial_dbg_cleared = 1u;
            return;
        } else {
            spi_flash_read_uid(trial_buf); /* also takes the flash out of continuous-read mode */
        }
    }
}
#endif

void main(void) {
    /* Keep interrupts masked; DWC3 events are polled cleanly in the main loop */
    IE = 0x00;

    /* Must run first: initialize XISEG (see xinit_fixup) */
    xinit_fixup();

#ifdef BOARD_MS2130S
    /* USB recovery only. Leave the capture pipeline and HDMI pins alone
       until their clock and packetizer maps have been ported. */
    spi_flash_init();
    trial_clear_header();
    settings_init();
    usb_hid_init();
    for (;;) usb_hid_poll();
#else
    /* Early GPIO defaults */
    P2_0 = 1;
    P3_0 = 0;
    P3_DIR |= 0x02;
#ifdef BOARD_MS2131
    LED_IN = 1;      /* LEDs off until led_poll() */
    LED_OUT = 1;
    LED_IN_D = 0;
    LED_OUT_D = 0;
#endif

    /* 1. Bring up hardware SPI & USB DWC3 / HID flasher interface FIRST */
    spi_flash_init();
    settings_init(); /* loads only: usb_hid_init() needs the force-USB 2.0 setting */
    usb_hid_init();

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
        led_poll();
#endif
        uvc_poll();
        nosig_poll();
        video_genlock_poll();
    }
#endif
}
