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
/* fmt: VID_FMT_* (video.h) */
void    nosig_stream_start(uint16_t width, uint16_t height, uint8_t fmt, uint32_t frame_interval_100ns);
void    nosig_poll(void);
void    nosig_stream_stop(void);
/* End the CPU-drawn stream at the next frame boundary: nosig_on_xfer_complete() then returns 1
 * and the caller starts live video, or restarts the screen (e.g. with a new message). In MJPEG
 * one plain reset frame (DRI 0, see nosig.c) goes out first, so that is a frame later. */
void    nosig_request_hdmi_handover(void);

/* Screen text, applied at the next nosig_stream_start() (re-renders DWC3 SRAM if changed) */
#define NOSIG_MSG_NO_SIGNAL     0u
#define NOSIG_MSG_OUT_OF_RANGE  1u   /* HDMI locked, but the input can't be shown (amber indicator) */
void    nosig_set_message(uint8_t msg);
uint8_t nosig_get_message(void);
uint8_t nosig_shown_message(void);   /* message currently in SRAM (valid while active) */
uint8_t nosig_is_active(void);

/* Called from DWC3 EP 7 XFERCOMPLETE; returns 1 if handover to live HDMI is ready now */
uint8_t nosig_on_xfer_complete(void);

#endif /* NOSIG_H */
