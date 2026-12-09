/* SPDX-License-Identifier: MIT */
#ifndef HDMIRX_H
#define HDMIRX_H

#include <stdint.h>

/*
 * Synopsys DWC HDMI RX (XDATA 0xE000..0xEFFF) + DDC/EDID RAM (0xF900..0xF9FF)
 * + TMDS PHY wrapper (0xFC00..0xFC3F) for open-ms2130.
 */

/* Load open-source EDID, initialize DWC HDMI RX controller, and assert HPD */
void hdmirx_init(void);

/* Non-blocking periodic poll: detect TMDS lock and switch live HDMI vs pattern */
void hdmirx_poll(void);

/* Returns 1 if HDMI TMDS clock is locked and active, 0 otherwise */
uint8_t hdmirx_is_locked(void);

/* Read detected HDMI active width/height from 0xE150/0xE168 (returns 1 if valid) */
uint8_t hdmirx_get_input_size(uint16_t *w, uint16_t *h);

/* Returns last detected CEA-861 AVI color space (HDMI_CS_RGB / YCBCR422 / YCBCR444 / YCBCR420) */
uint8_t hdmirx_get_colorspace(void);

/* Returns measured HDMI input frame period in 24 MHz ticks (0 if unavailable) */
uint32_t hdmirx_get_frame_ticks(void);

/* Telemetry (values from the last ~10 Hz poll): +5V present, CKM clock stable, and the
 * raw CKM TMDS rate count (TMDS clock kHz = raw * 375 / 64) */
uint8_t  hdmirx_has_5v(void);
uint8_t  hdmirx_clk_is_stable(void);
uint16_t hdmirx_get_clk_raw(void);

#endif /* HDMIRX_H */
