/* SPDX-License-Identifier: MIT */
/*
 * What the two video drivers share, video.c (MS2130, MS2131) and video_s.c (MS2130S): what the pattern generator shows
 * in place of the input, and the MJPEG encoder's quantization table
 */
#include "video.h"
#include "video_common.h"

/* Neither is saved. A blank goes before a test pattern */
static __xdata uint8_t pattern;             /* 0 = off, else the generator's code + 1 */
static __xdata uint8_t blank_colour;        /* 0 = off, 1 black, 2 white, 3 red, 4 green, 5 blue */

uint8_t video_pattern_code(void) {
    /* The generator has black, blue, green, red and white as codes 0 to 4 */
    static const __code uint8_t blank_code[5] = { 0u + 1u, 4u + 1u, 3u + 1u, 2u + 1u, 1u + 1u };
    return blank_colour ? blank_code[blank_colour - 1u] : pattern;
}

void video_set_pattern(uint8_t v) {
    pattern = (v > VIDEO_PATTERNS) ? 0u : v;
    video_pattern_update();
}

uint8_t video_get_pattern(void) {
    return pattern;
}

void video_set_blank(uint8_t colour) {
    blank_colour = (colour > 5u) ? 1u : colour;
    video_pattern_update();
}

/*
 * ITU-T T.81 Annex K.1/K.2 zig-zag quantization tables scaled to IJG Quality 75
 * (64 B luma + 64 B chroma)
 */
static const __code uint8_t jpeg_q75[64 + 14] = {
    /* Luma (K.1 * 0.50, zig-zag order) */
    0x08, 0x06, 0x06, 0x07, 0x06, 0x05, 0x08, 0x07, 0x07, 0x07, 0x09, 0x09, 0x08, 0x0A, 0x0C, 0x14,
    0x0D, 0x0C, 0x0B, 0x0B, 0x0C, 0x19, 0x12, 0x13, 0x0F, 0x14, 0x1D, 0x1A, 0x1F, 0x1E, 0x1D, 0x1A,
    0x1C, 0x1C, 0x20, 0x24, 0x2E, 0x27, 0x20, 0x22, 0x2C, 0x23, 0x1C, 0x1C, 0x28, 0x37, 0x29, 0x2C,
    0x30, 0x31, 0x34, 0x34, 0x34, 0x1F, 0x27, 0x39, 0x3D, 0x38, 0x32, 0x3C, 0x2E, 0x33, 0x34, 0x32,
    /* Chroma (K.2 * 0.50, zig-zag order; hardware inserts DQT table ID 0x01 automatically) */
    0x09, 0x09, 0x09, 0x0C, 0x0B, 0x0C, 0x18, 0x0D, 0x0D, 0x18, 0x32, 0x21, 0x1C, 0x21      /* the rest is 0x32 */
};

uint8_t video_jpeg_quant(uint8_t i) {
    return (i < sizeof(jpeg_q75)) ? jpeg_q75[i] : 0x32u;
}
