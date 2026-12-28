/* SPDX-License-Identifier: MIT */
#include "codec.h"
#include "audio.h"
#include "hw.h"
#include "spi_flash.h"
#include "ms2130_regs.h"

#ifndef CODEC_TEST /* tests/codec_test.c simulates the pins */
/* Open-drain I2C: P3.x = 1 releases the line, P3.x = 0 drives the P2.x latch, which stays 0 */
#ifdef BOARD_MS2131S
__sbit __at(0x86) MIC_OPEN; /* P0.6: 0 = something is in the mic jack */
#else
__sbit __at(0xA1) MIC_JACK; /* P2.1 */
#endif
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
/* The first byte for a volume register: bit 8 = apply it now */
#define CODEC_UPDATE(r) (((r) << 1) | 1u)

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

#ifdef BOARD_MS2131S
/* The audio pins, the 48 kHz clock and the route HDMI RX -> I2S, as the stock firmware sets them.
 * 0xD28E bits 0 and 1 choose what goes to USB: audio.c does that. */
static const __code regop_t audio_table[] = {
    REG_CLR(0xF018, 0xF0),          /* pins */
    REG_CLR(0xF01A, 0x0F),
    REG_CLR(0xF015, 0x10),
    REG_SET(0xF005, 0x18),
    REG_SET(0xF00A, 0x08),
    REG_SET(0xF00D, 0x08),
    REG_SET(0xD280, 0x01),
    REG_SET(0xD281, 0x01),
    REG_SET(0xD282, 0x01),
    REG_WR (0xD292, 0xFF),
    REG_CLR(0xD095, 0x20),          /* clock */
    REG_WR (0xD0AB, 0x03),
    REG_WR (0xD0AC, 0x00),
    REG_WR (0xD0AA, 0x01),
    REG_WR (0xD09B, 0xFF),
    REG_WR (0xD0A8, 0x30),
    REG_WR (0xD0A9, 0x20),
    REG_MOD(0xD0A7, 0xF0, 0xB0),
    REG_CLR(0xF00C, 0x20),
    REG_SET(0xF004, 0x20),
    REG_SET(0xD090, 0x02),
    REG_CLR(0xD090, 0x01),
    REG_MOD(0xD093, 0x73, 0x10),
    REG_WR (0xD091, 0x00),
    REG_WR (0xD092, 0x3C),
    REG_MOD(0xD096, 0x77, 0x21),
    REG_MOD(0xD28D, 0x18, 0x08),    /* route */
    REG_WR (0xD284, 0x08),
    REG_WR (0xD285, 0x00),
    REG_WR (0xD286, 0x09),
    REG_MOD(0xD28E, 0x3C, 0x20),
    REG_SET(0xF065, 0x08),
    REG_SET(0xF00D, 0x20),
    REG_SET(0xF015, 0x04),
    REG_END
};
#else
/* Audio clock for 48 kHz, and the route HDMI RX -> I2S. Same values as the stock firmware. */
static const __code regop_t audio_table[] = {
    REG_WR (0xD0AB, 0x03),
    REG_WR (0xD0AC, 0x00),
    REG_WR (0xD0AA, 0x01),
    REG_WR (0xD09B, 0xFF),
    REG_WR (0xD0A8, 0x30),
    REG_WR (0xD0A9, 0x20),
    REG_MOD(0xD0A7, 0xF0, 0xB0),
    REG_CLR(0xF00C, 0x20),
    REG_SET(0xF004, 0x20),
    REG_SET(0xD090, 0x02),
    REG_CLR(0xD090, 0x01),
    REG_MOD(0xD093, 0x73, 0x20),
    REG_WR (0xD091, 0x00),
    REG_WR (0xD092, 0x3C),
    REG_MOD(0xD096, 0x77, 0x11),
    REG_WR (0xD097, 0x10),
    REG_WR (0xD098, 0x50),
    REG_WR (0xD099, 0x10),
    REG_WR (0xD09A, 0x50),
    REG_SET(0xF00C, 0x20),
    REG_SET(0xD09C, 0x08),
    REG_SET(0xF005, 0x18),
    REG_SET(0xF00D, 0x08),
    REG_CLR(0xF015, 0x10),
    REG_CLR(0xF0A6, 0x01),
    REG_WR (0xF0A4, 0x00),
    REG_END
};
#endif

__xdata uint8_t codec_dbg_present;
#ifdef BOARD_MS2131S
#define IN_LINE     0x01u
#define IN_MIC      0x02u
#define MIC_TICKS   5u                  /* the plug is in for 0.5 s before the mic is mixed in */
__xdata uint8_t codec_dbg_inputs;       /* mixed into the USB audio now: IN_* */
static __xdata uint8_t line_in;
static __xdata uint8_t mic_wait;
#endif
#define LEVEL_UNKNOWN 0xFFu             /* a write was missed, maybe on one side only: send both again */
static __xdata uint8_t mic_level;       /* as the codec has it */
static __xdata uint8_t out_level = CODEC_OUT_MAX;
static __xdata uint8_t out_written;     /* as the codec has it */

#ifndef CODEC_TEST
#define half_bit()  delay_10us(2u)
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

/* Write the left (reg) and right register of a pair. Returns 0 if the codec missed one. */
static uint8_t codec_write_pair(uint8_t reg, uint8_t val) {
    uint8_t ok;

    BUS_TAKE();
    half_bit();
    ok = codec_write(reg, val);
    ok &= codec_write((uint8_t)(reg + 2u), val);
    BUS_GIVE();
    return ok;
}

/* Output 1 volume. The table sets the registers' update bits, so the right one applies both. */
static void out_update(void) {
    if (!codec_dbg_present || out_level == out_written) return;
    out_written = codec_write_pair(CODEC_UPDATE(2u), out_level | OUT_ZERO_CROSS) ? out_level : LEVEL_UNKNOWN;
}

/* Mic volume, 0 = mute. Returns 0 if the codec missed it: then again at the next tick */
static uint8_t mic_update(uint8_t level) {
    if (level != mic_level) mic_level = codec_write_pair(CODEC_UPDATE(21u), level) ? level : LEVEL_UNKNOWN;
    return mic_level == level;
}

void codec_set_out_level(uint8_t level) {
    out_level = (level > CODEC_OUT_MAX) ? CODEC_OUT_MAX : level;
}

uint8_t codec_get_out_level(void) {
    return out_level;
}

void codec_init(void) {
    uint8_t i;

#ifdef BOARD_MS2131S
    codec_dbg_inputs = 0u;
    mic_wait = MIC_TICKS;
#endif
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

#ifdef BOARD_MS2131S
void codec_set_line_in(uint8_t on) {
    line_in = on ? 1u : 0u;
}

uint8_t codec_get_line_in(void) {
    return line_in;
}

/*
 * Two mixers in a row: line-in * (1 - a) + codec * a, then that * (1 - b) + HDMI * b. 0xD284 / 0xD286
 * bit 0 set = both sides in full instead, whatever the gain (a = 0xD285, b = 0xD287) is. The host's
 * mute silences the mix (audio.c), but its volume is only that of the HDMI audio: the mic gets the
 * same in the codec, the line-in has no level of its own next to a mic and stays at full.
 * 0xD28D bits 4:3: 01 = line-in into the first mixer, 10 = not. The mic has no such switch, it is
 * muted in the codec. 0xD28E bits 1:0: 01 = USB gets the mix, 10 = the HDMI audio itself.
 */
void codec_tick(void) {
    uint8_t in, level = 0u;

    if (!codec_dbg_present) return;
    out_update();
    if (MIC_OPEN) mic_wait = MIC_TICKS;
    else if (mic_wait) mic_wait--;
    in = line_in ? IN_LINE : 0u;
    if (!mic_wait) {
        in |= IN_MIC;
        level = (uint8_t)(MIC_0DB + 2 * (int8_t)(audio_get_volume() >> 8));
    }
    if (!mic_update(level) || in == codec_dbg_inputs) return;
    XREG(0xD284) = 0x09u;
    XREG(0xD286) = 0x09u;
    XREG(0xD28D) = (XREG(0xD28D) & (uint8_t)~0x18u) | ((in & IN_LINE) ? 0x08u : 0x10u);
    XREG(0xD28E) = (XREG(0xD28E) & (uint8_t)~0x03u) | (in ? 0x01u : 0x02u);
    codec_dbg_inputs = in;
}
#else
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
        if (!audio_is_silent()) level = (uint8_t)(MIC_0DB + 2 * (int8_t)(audio_get_volume() >> 8));
    } else {
        XREG(0xF0A2) = 0x08;
    }
    mic_update(level);
}
#endif
