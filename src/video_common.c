/* SPDX-License-Identifier: MIT */
/*
 * What the two video drivers share, video.c (MS2130, MS2131) and video_s.c (MS2130S): what the pattern generator shows
 * in place of the input, the MJPEG encoder's quantization table, and the choice of the SDRAM's read tap
 */
#include "video.h"
#include "video_common.h"

/* None of them is saved. A blank goes before a test pattern, and both before the black of video_blank() */
static __xdata uint8_t pattern;             /* 0 = off, else the generator's code + 1 */
static __xdata uint8_t blank_colour;        /* 0 = off, 1 black, 2 white, 3 red, 4 green, 5 blue */
static __xdata uint8_t pic_hidden;          /* video_blank() */

uint8_t video_pattern_code(void) {
    /* The generator has black, blue, green, red and white as codes 0 to 4 */
    static const __code uint8_t blank_code[5] = { 0u + 1u, 4u + 1u, 3u + 1u, 2u + 1u, 1u + 1u };
    if (blank_colour) return blank_code[blank_colour - 1u];
    if (!pattern && pic_hidden) return 0u + 1u;
    return pattern;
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

/* Black instead of the picture while the input changes (hdmirx_watch) */
void video_blank(uint8_t on) {
    pic_hidden = on;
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

/* The middle of the longest run of taps that passed. Tap 31 goes on at tap 0, so twice around */
void video_tap_choose(__xdata sdram_cal_t *cal) {
    uint8_t i, tap, start = 0u, len = 0u, best = 0u;

    cal->tap = 0xFFu;
    for (i = 0u; i < 64u; i++) {
        tap = i & 0x1Fu;
        if (!(cal->pass[tap >> 3] & (uint8_t)(1u << (tap & 7u)))) {
            start = tap + 1u;
            len = 0u;
        } else if (++len > best && len <= 32u) {
            best = len;
            cal->tap = (start + (best >> 1)) & 0x1Fu;
        }
    }
    cal->win = best;
}
