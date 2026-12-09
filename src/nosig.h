/* SPDX-License-Identifier: MIT */
#ifndef NOSIG_H
#define NOSIG_H

#include <stdint.h>

/*
 * Pre-rendered DWC3 SRAM "NO SIGNAL" screen with subtle animated live indicator.
 *
 * Pre-populates DWC3 SRAM (0x0000..0xEFFF) once (~25 ms) with:
 *   - Deep slate background chunk (4 rows, reused via TRBs)
 *   - 7 unique bitmap-font rows for centered "NO SIGNAL"
 *   - 4 animated indicator bar phases (traveling cyan pill on muted slate)
 *
 * Streams at high FPS via DWC3 Bulk IN EP 0x83 with zero per-frame pixel drawing
 * and switches seamlessly to/from the 0xF120 hardware live-HDMI DMA engine.
 */

void    nosig_init(void);
void    nosig_invalidate_sram(void);
void    nosig_stream_start(uint16_t width, uint16_t height, uint8_t is_mjpeg, uint32_t frame_interval_100ns);
void    nosig_poll(void);
void    nosig_stream_stop(void);
void    nosig_request_hdmi_handover(void);
uint8_t nosig_is_active(void);

/* Called from DWC3 EP 7 XFERCOMPLETE; returns 1 if handover to live HDMI is ready now */
uint8_t nosig_on_xfer_complete(void);

#endif /* NOSIG_H */
