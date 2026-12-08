/* SPDX-License-Identifier: MIT */
#include "ms2130_regs.h"
#include "spi_flash.h"
#include "usb_hid.h"
#include "video.h"
#include "audio.h"
#include "hdmirx.h"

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

void main(void) {
    /* Keep interrupts masked; DWC3 events are polled cleanly in the main loop */
    IE = 0x00;

    /* Early GPIO defaults */
    P2_0 = 1;
    P3_0 = 0;
    P3_DIR |= 0x02;

    /* 1. Bring up hardware SPI & USB DWC3 / HID flasher interface FIRST */
    spi_flash_init();
    usb_hid_init();

    /* 2. Bring up hardware video PLLs, SDRAM FRC, clock routing, timing generator & audio ASRC */
    video_init();
    audio_init();

    /* 3. Load open-source EDID, initialize Synopsys DWC HDMI RX & assert HPD */
    hdmirx_init();

    /* 4. Main loop: continuously service USB DWC3, HID flasher & HDMI RX */
    for (;;) {
        usb_hid_poll();
        hdmirx_poll();
    }
}
