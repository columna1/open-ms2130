/* SPDX-License-Identifier: MIT */
#ifndef VIDEO_COMMON_H
#define VIDEO_COMMON_H

#include <stdint.h>

/* video_common.c, for the two video drivers (video.c and video_s.c) */
uint8_t video_pattern_code(void);       /* what to show instead of a locked input: 0 = nothing, else the generator's code + 1 */
uint8_t video_jpeg_quant(uint8_t i);    /* byte i (0..127) of the encoder's quantization tables */

/* Result of a sweep over the SDRAM's 32 read taps at one clock */
typedef struct {
    uint8_t tap;                        /* chosen tap; 0xFF = not tested, or none is good enough */
    uint8_t win;                        /* length of the passing run it was centred in; 0xFF = not tested */
    uint8_t pass[4];                    /* tap n passed = bit (n & 7) of [n >> 3] */
} sdram_cal_t;
void    video_tap_choose(__xdata sdram_cal_t *cal);     /* pass[] -> tap and win */

#endif /* VIDEO_COMMON_H */
