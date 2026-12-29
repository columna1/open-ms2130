/* SPDX-License-Identifier: MIT */
#ifndef AUDIO_H
#define AUDIO_H

#include <stdint.h>

/*
 * MS2130 UAC 1.0 HDMI Audio Engine (48 kHz 16-bit Stereo LPCM; 32..96 kHz in):
 *   - Synopsys HDMI RX audio FIFO/ACR extraction (0xE240..0xE27C, 0xE390..0xE397)
 *   - MS2130 hardware ASRC (0xF841..0xF847, bypassed at 48 kHz once the clock follows the source)
 *   - Hardware Audio-to-DWC3 Isochronous IN packetizer (0xF100..0xF109, EP 0x82 / phys EP 5)
 */

void    audio_init(void);
void    audio_on_hdmi_lock(void);
void    audio_on_hdmi_unlock(void);
/* Lock the receiver's PLL (0xFC00..0xFC10) for this TMDS band (0 < 50 MHz, 1 < 100 MHz, 2 above)
 * and audio up to 48 kHz. Leaves the audio FIFO in reset: audio_on_hdmi_lock() has to follow */
void    audio_rx_pll_lock(uint8_t band);
/* ~10 Hz while locked. Returns 1 when the HDMI RX audio FIFO is wedged and the caller
 * should re-run the RX PHY CDR init followed by audio_on_hdmi_lock(). */
uint8_t audio_poll_rate(void);
void    audio_watchdog_poll(void);
void    audio_poll(void);                /* every main loop pass */
void    audio_stream_start(uint16_t cur_uframe);
void    audio_stream_stop(void);
void    audio_on_xfer_complete(void);
void    audio_on_xfer_not_ready(uint16_t cur_uframe);
#ifdef BOARD_MS2130S
void    audio_stall_poll(void);            /* every 20 ms: restart a stream that stands still */
void    audio_clock_poll(uint8_t part);   /* parts 0..3 of the clock servo, in turn, ~10 Hz */
#endif
void    audio_set_mute(uint8_t muted);
uint8_t audio_get_mute(void);
void    audio_set_blank_mute(uint8_t mode);  /* blank with --mute: 0 off, 1 the USB capture, 2 the analogue output too */
#ifdef BOARD_MS2131
uint8_t audio_is_silent(void);               /* the analogue output is to be silent: the host's mute or a blank of both sides */
#endif
/* A USB packet: 1 ms at 48 kHz, 16-bit stereo */
#define AUDIO_SAMPLE_LEN 4u
#define AUDIO_PKT_LEN    192u
/* UAC Feature Unit volume in 1/256 dB (UAC 1.0 format), AUDIO_VOL_MIN..0, 1 dB steps */
#define AUDIO_VOL_MIN   (-40 * 256)
#define AUDIO_VOL_RES   256
void    audio_set_volume(int16_t vol);
int16_t audio_get_volume(void);
uint8_t audio_get_gain(void);      /* live 0xF0A3 hardware gain */
uint8_t audio_get_health(void);    /* b0 RX FIFO wedged, b1 HDMI rate unsupported: > 96 kHz, on the MS2130S > 48 */
uint8_t audio_get_fifo_sts(void);  /* raw 0xE27C */
extern __xdata uint8_t aud_dbg_recovers;

/* Timer0 overflow ISR (crystal time base for the audio clock servo); must be visible in main.c */
void aclk_t0_isr(void) __interrupt(1) __naked;
void audio_cpu_clock_changed(void);  /* after cpu_clock_fast(), MS2130 only */
uint32_t audio_get_rate(void);     /* detected HDMI ACR sample rate (Hz) fed to the ASRC */
uint8_t audio_is_streaming(void);  /* 1 while the 0xF100 / EP 5 Isoch IN stream is armed */

#endif /* AUDIO_H */
