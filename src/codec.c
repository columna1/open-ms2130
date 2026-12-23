/* SPDX-License-Identifier: MIT */
#include "codec.h"
#include "audio.h"
#include "hdmitx.h"
#include "spi_flash.h"
#include "ms2130_regs.h"

#ifndef XREG
#define XREG(addr) (*((volatile __xdata uint8_t *)(addr)))

/* Open-drain I2C: P3.x = 1 releases the line, P3.x = 0 drives the P2.x latch, which stays 0 */
__sbit __at(0xA1) MIC_JACK; /* P2.1 */
__sbit __at(0xA3) SDA_IN;   /* P2.3 */
__sbit __at(0xB3) SDA;      /* P3.3 */
__sbit __at(0xB4) SCL;      /* P3.4 */
#define BUS_TAKE()  do { REG_SPI_MUX = 0x00; P3 |= 0x1A; P2 &= (uint8_t)~0x18; } while (0)
#define BUS_GIVE()  spi_flash_init()
#endif

#define CODEC_ADDR      0x34u   /* 8-bit write address */
#define MIC_0DB         0xC3u   /* ADC volume: 0.5 dB steps, 0 = mute */
/* Output volume bit 7: apply a change at a zero crossing of the sound, so it doesn't click.
   R23 bit 0 (timeout) applies it anyway when no crossing comes, as in silence. */
#define OUT_ZERO_CROSS  0x80u

/* Registers are 9 bits wide; bit 8 goes into the first byte, next to the register number */
#define CODEC_REG(r, v) (uint8_t)(((r) << 1) | ((v) >> 8)), (uint8_t)(v)

static const __code uint8_t codec_table[] = {
    CODEC_REG(7,  0x00A),   /* I2S slave, 24-bit */
    CODEC_REG(21, 0x100),   /* mic muted until codec_tick() wants it */
    CODEC_REG(22, 0x100),
    CODEC_REG(23, 0x001),   /* bias for a low analog supply, zero-cross timeout */
    CODEC_REG(25, 0x17C),   /* power: reference, inputs, ADCs */
    CODEC_REG(26, 0x1F8),   /* power: DACs, outputs 1 and 2 */
    CODEC_REG(34, 0x152),   /* left DAC to the left output */
    CODEC_REG(37, 0x150),   /* right DAC to the right output */
    CODEC_REG(0,  0x12A),   /* input gain */
    CODEC_REG(1,  0x12A),
    CODEC_REG(32, 0x050),   /* input 2, first boost step */
    CODEC_REG(33, 0x050),
    CODEC_REG(2,  0x17F),   /* output 1 +6 dB, output 2 stays at 0 dB */
    CODEC_REG(3,  0x17F),
    CODEC_REG(10, 0x1E8),   /* DACs -11.5 dB */
    CODEC_REG(11, 0x1E8),
    CODEC_REG(5,  0x000),   /* DACs unmuted */
};

/* Audio clock for 48 kHz, and the route HDMI RX -> I2S. Same values as the stock firmware. */
static const __code regop_t audio_table[] = {
    { 0xD0AB, 0xFF, 0x03 },
    { 0xD0AC, 0xFF, 0x00 },
    { 0xD0AA, 0xFF, 0x01 },
    { 0xD09B, 0xFF, 0xFF },
    { 0xD0A8, 0xFF, 0x30 },
    { 0xD0A9, 0xFF, 0x20 },
    { 0xD0A7, 0xF0, 0xB0 },
    { 0xF00C, 0x20, 0x00 },
    { 0xF004, 0x00, 0x20 },
    { 0xD090, 0x00, 0x02 },
    { 0xD090, 0x01, 0x00 },
    { 0xD093, 0x73, 0x20 },
    { 0xD091, 0xFF, 0x00 },
    { 0xD092, 0xFF, 0x3C },
    { 0xD096, 0x77, 0x11 },
    { 0xD097, 0xFF, 0x10 },
    { 0xD098, 0xFF, 0x50 },
    { 0xD099, 0xFF, 0x10 },
    { 0xD09A, 0xFF, 0x50 },
    { 0xF00C, 0x00, 0x20 },
    { 0xD09C, 0x00, 0x08 },
    { 0xF005, 0x00, 0x18 },
    { 0xF00D, 0x00, 0x08 },
    { 0xF015, 0x10, 0x00 },
    { 0xF0A6, 0x01, 0x00 },
    { 0xF0A4, 0xFF, 0x00 },
    { 0, 0, 0 }
};

__xdata uint8_t codec_dbg_present;
static __xdata uint8_t mic_level;
static __xdata uint8_t out_level = CODEC_OUT_MAX;
static __xdata uint8_t out_written;     /* as the codec has it */

#ifndef CODEC_TEST
static void half_bit(void) {
    uint8_t n = 100u; /* a few us */
    do { __asm__("nop"); } while (--n);
}
#define SCL_LOW()   SCL = 0
#endif

/* Write one register. Returns 0 when nothing answers. */
static uint8_t codec_write(uint8_t reg, uint8_t val) {
    uint8_t byte, bit, out = CODEC_ADDR, ack = 1u;

    SDA = 0; /* start */
    half_bit();
    SCL_LOW();
    for (byte = 0u; byte < 3u; byte++) {
        for (bit = 0u; bit < 9u; bit++) {
            SDA = (out & 0x80) ? 1 : 0;
            out = (uint8_t)((out << 1) | 1u); /* ones follow: releases SDA for the 9th bit */
            half_bit();
            SCL = 1;
            half_bit();
            if (bit == 8u && SDA_IN) ack = 0u;
            SCL_LOW();
        }
        out = (byte == 0u) ? reg : val;
    }
    SDA = 0; /* stop */
    half_bit();
    SCL = 1;
    half_bit();
    SDA = 1;
    half_bit();
    return ack;
}

/* Output 1 volume. The table sets the registers' update bits, so the right one applies both. */
static void out_update(void) {
    uint8_t level = out_level, ok;

    if (!codec_dbg_present || level == out_written) return;
    BUS_TAKE();
    half_bit();
    ok = codec_write((2u << 1) | 1u, (uint8_t)(level | OUT_ZERO_CROSS));
    ok &= codec_write((3u << 1) | 1u, (uint8_t)(level | OUT_ZERO_CROSS));
    BUS_GIVE();
    out_written = ok ? level : 0xFFu; /* force retry after a partial write */
}

void codec_set_out_level(uint8_t level) {
    out_level = (level > CODEC_OUT_MAX) ? CODEC_OUT_MAX : level;
}

uint8_t codec_get_out_level(void) {
    return out_level;
}

void codec_init(void) {
    uint8_t i;

    mic_level = 0u;
    out_written = CODEC_OUT_MAX;        /* from the table */
    codec_dbg_present = 1u;
    run_table(audio_table);
    BUS_TAKE();
    half_bit();
    for (i = 0u; i < sizeof(codec_table) && codec_dbg_present; i += 2u) {
        codec_dbg_present = codec_write(codec_table[i], codec_table[i + 1u]);
    }
    BUS_GIVE();
    out_update();
}

/*
 * The USB audio is HDMI * gain + mic * (1 - gain), gain being the UAC volume in 0xF0A3: the mic
 * has to be silent in the codec while it isn't wanted, or a UAC mute would switch over to it.
 * 0xF0A2 bit 0 = 1 sends the mic, whatever the gain is, so volume and mute are done in the codec.
 */
void codec_tick(void) {
    uint8_t level = 0u;

    if (!codec_dbg_present) return;
    out_update();
    if (MIC_JACK) {
        XREG(0xF0A2) = 0x09;
        if (!audio_get_mute()) level = (uint8_t)(MIC_0DB + 2 * (int8_t)(audio_get_volume() >> 8));
    } else {
        XREG(0xF0A2) = 0x08;
    }
    if (level == mic_level) return;
    mic_level = level;
    BUS_TAKE();
    half_bit();
    codec_write((21u << 1) | 1u, level);
    codec_write((22u << 1) | 1u, level);
    BUS_GIVE();
}
