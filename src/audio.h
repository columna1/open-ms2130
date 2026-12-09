/* SPDX-License-Identifier: MIT */
#ifndef AUDIO_H
#define AUDIO_H

#include <stdint.h>

/*
 * MS2130 UAC 1.0 HDMI Audio Engine (48 kHz 16-bit Stereo LPCM):
 *   - Synopsys HDMI RX audio FIFO/ACR extraction (0xE240..0xE27C, 0xE390..0xE397)
 *   - MS2130 hardware ASRC (0xF841..0xF847, 1:1 bypass at 48 kHz)
 *   - Hardware Audio-to-DWC3 Isochronous IN packetizer (0xF100..0xF109, EP 0x82 / phys EP 5)
 */

void    audio_init(void);
void    audio_on_hdmi_lock(void);
void    audio_on_hdmi_unlock(void);
void    audio_poll_rate(void);
void    audio_watchdog_poll(void);
void    audio_stream_start(uint16_t cur_uframe);
void    audio_stream_stop(void);
void    audio_on_xfer_complete(void);
void    audio_on_xfer_not_ready(uint16_t cur_uframe);
void    audio_set_mute(uint8_t muted);
uint8_t audio_get_mute(void);
uint32_t audio_get_rate(void);     /* detected HDMI ACR sample rate (Hz) fed to the ASRC */
uint8_t audio_is_streaming(void);  /* 1 while the 0xF100 / EP 5 Isoch IN stream is armed */

#endif /* AUDIO_H */
