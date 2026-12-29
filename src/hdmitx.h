/* SPDX-License-Identifier: MIT */
#ifndef HDMITX_H
#define HDMITX_H

#include <stdint.h>

/*
 * MS2131 and MS2131S HDMI OUT (loop-through transmitter), built only for these (HAS_HDMI_OUT).
 *
 * Monitor hot-plug, an EDID for the source made from the monitor's, and the transmitter, which
 * sends on what the HDMI receiver gets. It works without USB and without an open stream.
 * The source's DRM (HDR) InfoFrame goes out too, and with HDR on the monitor's 10-bit deep colour
 * reaches the source. YCbCr and 12-bit sources are untested on the output.
 */

/* Enable hot-plug sensing and the DDC master. Never waits for anything. */
void hdmitx_init(void);

/* Call from the main loop: moves an EDID read along by at most one 8-byte burst */
void hdmitx_poll(void);

/* Call at ~10 Hz: hot-plug debounce, EDID read retries, transmitter on / off */
void hdmitx_tick(void);

/* 1 = monitor connected to HDMI OUT (debounced) */
uint8_t hdmitx_has_monitor(void);
void hdmitx_led_poll(void);     /* MS2131, every main loop pass: the LED for it */

/* 1 = keep the monitor's HDR static metadata block and 10-bit deep colour in the EDID for the
 * source (default 0, as stock: the capture can't show HDR). On re-reads the monitor's EDID and
 * passes it on, and waits for a monitor if there is none; off takes them out of the EDID the
 * source has, at once and without the monitor. */
void    hdmitx_set_hdr(uint8_t on);
uint8_t hdmitx_get_hdr(void);

/* Blank HDMI OUT: colour 0 = off, 1 black, 2 white, 3 red, 4 green, 5 blue; mute = no audio on it
 * either (not checked on hardware). Not saved. The USB capture is video_set_blank(). */
void    hdmitx_set_blank(uint8_t colour, uint8_t mute);

/*
 * Turn a monitor's EDID (256 bytes, changed in place) into one for the source: only modes and
 * features that both the loop-through (300 MHz TMDS) and the capture side can take. Block
 * checksums are left to hdmirx_set_edid(). Returns 0 if it isn't a usable EDID.
 */
uint8_t hdmitx_limit_edid(void);

extern __xdata uint8_t hdmitx_edid[256];
extern __xdata uint8_t hdmitx_dbg_reads;  /* monitor EDIDs read and passed on since boot */
extern __xdata uint8_t hdmitx_dbg_led_low; /* MS2131: 250 = P2.6 is not the LED but reads low by itself */
extern __xdata uint8_t hdmitx_dbg_errors; /* failed attempts (NACK, timeout, bad checksum) */

extern __xdata uint8_t hdmitx_dbg_out;    /* 0 = off, 1 = powering up, 2 = on */
extern __xdata uint8_t hdmitx_dbg_starts; /* transmitter starts since boot */
extern __xdata uint8_t hdmitx_dbg_resyncs; /* of those, restarts after the source's clock changed */

#endif /* HDMITX_H */
