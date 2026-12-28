/* SPDX-License-Identifier: MIT */
#ifndef VIDEO_COMMON_H
#define VIDEO_COMMON_H

#include <stdint.h>

/* video_common.c, for the two video drivers (video.c and video_s.c) */
uint8_t video_pattern_code(void);       /* what to show instead of a locked input: 0 = nothing, else the generator's code + 1 */
uint8_t video_jpeg_quant(uint8_t i);    /* byte i (0..127) of the encoder's quantization tables */

#endif /* VIDEO_COMMON_H */
