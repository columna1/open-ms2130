/* SPDX-License-Identifier: MIT */
/* Host test for src/codec.c: a simulated I2C codec decodes the pin changes bit by bit */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { printf("FAILED %s:%d: %s\n", __func__, __LINE__, #c); exit(1); } } while (0)
#define MS2130_REGS_H /* SFR declarations only SDCC understands */

static uint8_t regs[0x10000];
#define XREG(addr) (regs[(addr)])

/* --- the simulated bus and codec --- */
static uint8_t SDA = 1, SCL = 1, slave_low, taken, MIC_JACK, fitted = 1;
static uint8_t sda_old = 1, scl_old = 1;
static int bits = -1, writes, errors, deaf;   /* deaf: writes the codec still misses (no ack) */
static uint8_t shift, got[3];
static uint16_t codec[128];

static uint8_t line(void) { return SDA && !slave_low; }
static void half_bit_sim(void) { /* runs at every wait: at most one line may have changed */
    uint8_t sda = line();
    CHECK(taken);
    if (scl_old && SCL && sda != sda_old) {
        if (!sda) { bits = 0; memset(got, 0, 3); }                       /* start */
        else if (deaf) { deaf--; bits = -1; }
        else { if (bits == 27 && got[0] == 0x34 && fitted) { codec[got[1] >> 1] = (uint16_t)((got[1] & 1) << 8 | got[2]); writes++; } else if (fitted) errors++; bits = -1; } /* stop */
    } else if (!scl_old && SCL && bits >= 0 && bits < 27) {              /* rising clock: sample */
        if (bits % 9 < 8) { shift = (uint8_t)(shift << 1 | sda); if (bits % 9 == 7) got[bits / 9] = shift; }
        else if (sda && fitted && !deaf) errors++;                       /* our ack must be visible */
        bits++;
    }
    scl_old = SCL; sda_old = sda;
}
/* The codec pulls SDA low after the 8th falling edge and lets go after the 9th */
static void scl_fell(void) { half_bit_sim(); slave_low = fitted && !deaf && bits > 0 && bits % 9 == 8 && got[0] == 0x34; scl_old = 0; sda_old = line(); }
static uint8_t sda_in(void) { half_bit_sim(); return line(); }
#define SDA_IN sda_in()
#define BUS_TAKE() do { CHECK(!taken); taken = 1; } while (0)
#define BUS_GIVE() do { CHECK(taken && SDA && SCL); taken = 0; } while (0)
#define __asm__(x) ((void)0)

/* --- stand-ins for audio.c --- */
static uint8_t muted; static int16_t volume;
uint8_t audio_get_mute(void) { return muted; }
uint8_t audio_is_silent(void) { return muted; }
int16_t audio_get_volume(void) { return volume; }

#define half_bit half_bit_sim
#define SCL_LOW() do { SCL = 0; scl_fell(); } while (0)
#define CODEC_TEST
/* hw.c's PLL registers (pll_start() isn't tested here) */
#define REG_PLL_GATE XREG(0xF00E)
#define REG_PLL_PWR0 XREG(0xF026)
#define REG_PLL_PWR1 XREG(0xF027)
#define REG_PLL_RST  XREG(0xF028)
#include "../src/hw.c"
#include "../src/codec.c"

int main(void) {
    static const struct { uint8_t r; uint16_t v; } want[] = { {0,0x12A},{1,0x12A},{2,0x17F},{3,0x17F},{5,0},{7,0x00A},{10,0x1E8},{11,0x1E8},{21,0x100},{22,0x100},{23,0x001},{25,0x17C},{26,0x1F8},{32,0x050},{33,0x050},{34,0x152},{37,0x150} };
    /* Read from an MS2131 with stock firmware */
    static const uint8_t d090[] = { 0x02,0x00,0x3C,0x20 }, d096[] = { 0x11,0x10,0x50,0x10,0x50,0xFF,0x08 };
    int n;
    memset(codec, 0xFF, sizeof codec); regs[0xD090] = 1; regs[0xF015] = 0x17; regs[0xF0A6] = 1; regs[0xF0A4] = 8; regs[0xD0A7] = 0x42;
    codec_init();
    CHECK(codec_dbg_present && errors == 0 && writes == (int)(sizeof want / sizeof *want));
    for (unsigned i = 0; i < sizeof want / sizeof *want; i++) if (codec[want[i].r] != want[i].v) { printf("R%d = %03x\n", want[i].r, codec[want[i].r]); CHECK(0); }
    CHECK(!memcmp(&regs[0xD090], d090, 4) && !memcmp(&regs[0xD096], d096, 7) && regs[0xD0A7] == 0xB2);
    CHECK((regs[0xF00C] & 0x20) && (regs[0xF004] & 0x20) && (regs[0xF005] & 0x18) == 0x18 && regs[0xF015] == 0x07 && regs[0xF0A4] == 0 && regs[0xF0A6] == 0);

    n = writes; muted = 1; codec_tick(); muted = 0; codec_tick();              /* HDMI: the mic stays silent */
    CHECK(writes == n && regs[0xF0A2] == 8);
    MIC_JACK = 1; codec_tick(); codec_tick();
    CHECK(writes == n + 2 && regs[0xF0A2] == 9 && codec[21] == 0x1C3 && codec[22] == 0x1C3);
    for (int db = 0; db <= 40; db++) { volume = (int16_t)(-db * 256); codec_tick(); CHECK(codec[21] == 0x1C3 - 2 * db && codec[22] == codec[21]); }
    muted = 1; codec_tick(); CHECK(codec[21] == 0x100 && codec[22] == 0x100 && regs[0xF0A2] == 9);
    muted = 0; volume = 0; codec_tick(); CHECK(codec[21] == 0x1C3);
    MIC_JACK = 0; codec_tick(); CHECK(codec[21] == 0x100 && regs[0xF0A2] == 8 && errors == 0);

    n = writes; codec_tick(); CHECK(writes == n && codec_get_out_level() == CODEC_OUT_MAX);          /* output jack level */
    for (int l = 0; l <= CODEC_OUT_MAX; l++) { codec_set_out_level((uint8_t)l); codec_tick(); CHECK(codec[2] == (0x180 | l) && codec[3] == codec[2]); }
    codec_set_out_level(0xFF); n = writes; codec_tick(); CHECK(writes == n && codec_get_out_level() == CODEC_OUT_MAX && codec[2] == 0x1FF);
    CHECK(codec[21] == 0x100 && codec[10] == 0x1E8 && regs[0xF0A2] == 8 && errors == 0);
    codec_set_out_level(0x60); memset(codec, 0xFF, sizeof codec); codec_init(); CHECK(codec[2] == 0x1E0 && codec[3] == 0x1E0);  /* saved level: set before init */
    n = writes; codec_tick(); CHECK(writes == n);
    codec_set_out_level(CODEC_OUT_MAX); codec_tick(); CHECK(codec[2] == 0x1FF && errors == 0);
    for (int miss = 1; miss <= 2; miss++) {                                                           /* a write the codec misses is sent again */
        deaf = miss; codec_set_out_level((uint8_t)(0x40 + miss)); codec_tick(); CHECK(codec[2] != (0x1C0 | miss) || codec[3] != codec[2]);
        codec_tick(); CHECK(!deaf && codec[2] == (0x1C0 | miss) && codec[3] == codec[2] && errors == 0);
        n = writes; codec_tick(); CHECK(writes == n);
    }
    codec_set_out_level(CODEC_OUT_MAX); codec_tick(); CHECK(codec[2] == 0x1FF && errors == 0);

    fitted = 0; regs[0xF0A2] = 8; codec_init(); n = writes; MIC_JACK = 1; codec_tick(); /* board without a codec */
    CHECK(!codec_dbg_present && writes == n && regs[0xF0A2] == 8);
    codec_set_out_level(0x50); codec_init(); codec_tick(); CHECK(writes == n && out_written == CODEC_OUT_MAX);
    puts("codec: all tests passed"); return 0;
}
