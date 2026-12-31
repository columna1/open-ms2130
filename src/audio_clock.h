/* SPDX-License-Identifier: MIT */
#ifndef AUDIO_CLOCK_H
#define AUDIO_CLOCK_H

#include <stdint.h>
#include "board.h"

/* audio_clock.c: keeps the device's audio clock in step with the source or the USB host */

/* Timer0 overflow ISR (crystal time base for the audio clock servo); must be visible in main.c */
void aclk_t0_isr(void) __interrupt(1) __naked;
#ifdef BOARD_MS2130S
void audio_clock_poll(uint8_t part);    /* parts 0..3 of the clock servo, in turn, ~10 Hz */
#else
void audio_poll(void);                  /* every main loop pass */
void audio_cpu_clock_changed(void);     /* after cpu_clock_fast(), MS2130 only */
#endif

/* --- For audio.c --- */
void aclk_timer(void);                  /* start the timer tick */
void aclk_restart(void);                /* a USB stream starts */
#ifndef BOARD_MS2130S
void aclk_poll(void);                   /* ~10 Hz: the servo */
void src_reset(void);                   /* the source is gone: measure its clock anew */
void src_measure(uint32_t rate);        /* ~10 Hz, after the rate was read */

/* What it takes from there */
extern __xdata uint32_t acr_cts, acr_n; /* the ACR values as last read, acr_cts = 0: none */
extern __xdata uint32_t acr_khz;        /* TMDS clock */
void audio_asrc_bypass(uint8_t on);
#endif
extern __bit audio_streaming;

#endif /* AUDIO_CLOCK_H */
