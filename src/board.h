/* SPDX-License-Identifier: MIT */
#ifndef BOARD_H
#define BOARD_H

/* What the boards have. BOARD_MS2131S comes with BOARD_MS2130S: the same firmware plus the outputs */
#if defined(BOARD_MS2131) || defined(BOARD_MS2131S)
#define HAS_HDMI_OUT            /* hdmitx.c */
#define HAS_CODEC               /* codec.c: 3.5 mm jacks, if the card has them */
#endif

/* flash_update.c: a new image that never gets USB working is not started again. The S boards always have it. An MS2130 or
 * MS2131 release (make release) doesn't: its images have run on cards before */
#if defined(BOARD_MS2130S) || !defined(RELEASE)
#define HAS_TRIAL_BOOT
#endif

/*
 * The 8051's fastest clock in units of the 24 MHz crystal. An MS2130 runs from PLL0 from the first video stream on
 * (cpu_clock_fast()): a status read at 24 MHz keeps the main loop from the genlock for so long that frames come late.
 * One card also ran at 24 to 240 MHz, and stopped at 264. Not tried on an MS2131.
 * Limits and the audio clock are made for this clock, waits follow the one that runs (cpu_x).
 */
#if defined(BOARD_MS2131) || defined(BOARD_MS2130S)
#define CPU_X 1u
#else
#define CPU_X 2u
#endif

#endif /* BOARD_H */
