/* SPDX-License-Identifier: MIT */
#ifndef VIDEO_H
#define VIDEO_H

#include <stdint.h>

/*
 * MS2130 Hardware Video Pipeline (PLL2, VPLL/PLL3, Output Timing Gen 0xF6xx,
 * and Hardware Video-to-DWC3 Packetizer 0xF120..0xF12F).
 */

/* Initialize PLL2, video clocks/routing, and default 0xF6xx timing/pattern */
void video_init(void);

/* Configure output timing + VPLL (and optional MJPEG encoder) and start DMA streaming on EP 0x83 */
void video_stream_start(uint16_t width, uint16_t height, uint32_t frame_interval_100ns, uint8_t is_mjpeg);

/* Stop hardware video packetizer */
void video_stream_stop(void);

/* Recompute pre/post scaler ratios when HDMI input resolution changes */
void video_update_scaler(void);

/* Recompute output htot/vtot/divider to match live HDMI input frame period */
void video_update_framerate(void);

/* Apply hardware BCSH (Brightness, Contrast, Saturation, Hue) registers */
void video_set_bcsh(int8_t brightness, uint8_t contrast, uint8_t saturation, int8_t hue);

/* Toggle aspect-ratio-preserving pillarbox/letterbox (1) vs stretch-to-fill (0) */
void video_set_pillarbox(uint8_t enabled);

/* Configure MS2130 input color-space converter (HDMI_CS_RGB / YCBCR422 / YCBCR444 / YCBCR420) */
void video_set_input_colorspace(uint8_t cs);

/* Periodic watchdog: recover video-to-USB bridge if 0xF620 timing latch stalls */
void video_watchdog_poll(void);

#endif /* VIDEO_H */
