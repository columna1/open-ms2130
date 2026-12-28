/* SPDX-License-Identifier: MIT */
/* Host test for src/codec.c: a simulated I2C codec decodes the pin changes bit by bit */
#define TEST_REG_ARRAY
#include "test_common.h"


#include "../src/ms2130_regs.h"

/* --- the simulated bus and codec --- */
static uint8_t SDA = 1, SCL = 1, slave_low, taken, fitted = 1;
#ifdef BOARD_MS2131S
static uint8_t MIC_OPEN = 1;
#else
static uint8_t MIC_JACK;
#endif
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

#ifdef BOARD_MS2131S
/* The same codec with the MS2131S's audio routing: mic and line-in are mixed into the USB audio */
int main(void) {
    int n;
    memset(codec, 0xFF, sizeof codec);
    xreg[0xF018] = 0xF3; xreg[0xF01A] = 0x0F; xreg[0xF015] = 0x15; xreg[0xD28E] = 0x02; xreg[0xD090] = 0x01; xreg[0xD096] = 0xD2;
    codec_init();
    CHECK(codec_dbg_present && errors == 0 && codec[2] == 0x17F && codec[21] == 0x100 && codec[26] == 0x1F8);
    CHECK(xreg[0xF018] == 0x03 && xreg[0xF01A] == 0x00 && xreg[0xF015] == 0x05 && xreg[0xD090] == 0x02);
    CHECK((xreg[0xD28E] & 3) == 2);                                 /* the USB audio's source stays */
#define ROUTE(line, usb) (xreg[0xD284] == 0x09 && xreg[0xD286] == 0x09 && (xreg[0xD28D] & 0x18) == (line) && (xreg[0xD28E] & 3) == (usb))
    n = writes; for (int i = 0; i < 20; i++) codec_tick();
    CHECK(writes == n && !codec_dbg_inputs && !codec_get_line_in() && (xreg[0xD28E] & 3) == 2);
    xreg[0xD28D] |= 0x46;                                           /* other bits of the register stay */
    codec_set_line_in(1); codec_tick(); CHECK(ROUTE(0x08, 1) && writes == n && codec_get_line_in() && codec_dbg_inputs == 1);
    MIC_OPEN = 0; for (int i = 0; i < 4; i++) codec_tick();         /* a contact that bounces isn't a plug */
    MIC_OPEN = 1; codec_tick(); MIC_OPEN = 0; for (int i = 0; i < 4; i++) codec_tick();
    CHECK(writes == n && codec_dbg_inputs == 1);
    codec_tick(); CHECK(ROUTE(0x08, 1) && codec[21] == 0x1C3 && codec[22] == 0x1C3 && codec_dbg_inputs == 3);
    n = writes; muted = 1; codec_tick(); muted = 0; codec_tick(); CHECK(writes == n);       /* audio.c mutes the mix */
    for (int db = 40; db >= 0; db--) { volume = (int16_t)(-db * 256); codec_tick(); CHECK(codec[21] == 0x1C3 - 2 * db && codec[22] == codec[21]); }
    n = writes; codec_tick(); CHECK(writes == n);
    codec_set_line_in(0); codec_tick(); CHECK(ROUTE(0x10, 1) && codec[21] == 0x1C3 && writes == n);
    deaf = 1; MIC_OPEN = 1; codec_tick(); CHECK(codec_dbg_inputs == 2 && ROUTE(0x10, 1));   /* a missed write is sent again */
    codec_tick(); CHECK(!deaf && codec[21] == 0x100 && codec[22] == 0x100 && ROUTE(0x10, 2) && !codec_dbg_inputs);
    MIC_OPEN = 0; for (int i = 0; i < 4; i++) codec_tick(); deaf = 1; codec_tick(); CHECK(codec[21] == 0x100 && codec[22] == 0x1C3);
    MIC_OPEN = 1; codec_tick(); CHECK(!deaf && codec[22] == 0x100 && !codec_dbg_inputs);                /* unplugged after half a write */
    CHECK((xreg[0xD28D] & 0x46) == 0x46 && (xreg[0xD28E] & 0x3C) == 0x20 && errors == 0);
    MIC_OPEN = 0; for (int i = 0; i < 5; i++) codec_tick(); CHECK(codec_dbg_inputs == 2);
    codec_set_line_in(1); codec_init(); CHECK(codec[21] == 0x100 && !codec_dbg_inputs);     /* started with both there */
    codec_tick(); CHECK(codec_dbg_inputs == 1); for (int i = 0; i < 4; i++) codec_tick(); CHECK(codec_dbg_inputs == 3 && codec[21] == 0x1C3);
    codec_set_line_in(0); MIC_OPEN = 1; codec_tick();
    codec_set_out_level(0x50); codec_tick(); CHECK(codec[2] == 0x1D0 && codec[3] == 0x1D0 && errors == 0);
    fitted = 0; n = writes; codec_init(); codec_set_out_level(0x40); codec_set_line_in(1); MIC_OPEN = 0; for (int i = 0; i < 9; i++) codec_tick();
    CHECK(!codec_dbg_inputs && (xreg[0xD28E] & 3) == 2);
    CHECK(!codec_dbg_present && writes == n);
    puts("codec, MS2131S: all tests passed"); return 0;
}
#else
int main(void) {
    static const struct { uint8_t r; uint16_t v; } want[] = { {0,0x12A},{1,0x12A},{2,0x17F},{3,0x17F},{5,0},{7,0x00A},{10,0x1E8},{11,0x1E8},{21,0x100},{22,0x100},{23,0x001},{25,0x17C},{26,0x1F8},{32,0x050},{33,0x050},{34,0x152},{37,0x150} };
    /* Read from an MS2131 with stock firmware */
    static const uint8_t d090[] = { 0x02,0x00,0x3C,0x20 }, d096[] = { 0x11,0x10,0x50,0x10,0x50,0xFF,0x08 };
    int n;
    memset(codec, 0xFF, sizeof codec); xreg[0xD090] = 1; xreg[0xF015] = 0x17; xreg[0xF0A6] = 1; xreg[0xF0A4] = 8; xreg[0xD0A7] = 0x42;
    codec_init();
    CHECK(codec_dbg_present && errors == 0 && writes == (int)(sizeof want / sizeof *want));
    for (unsigned i = 0; i < sizeof want / sizeof *want; i++) if (codec[want[i].r] != want[i].v) { printf("R%d = %03x\n", want[i].r, codec[want[i].r]); CHECK(0); }
    CHECK(!memcmp(&xreg[0xD090], d090, 4) && !memcmp(&xreg[0xD096], d096, 7) && xreg[0xD0A7] == 0xB2);
    CHECK((xreg[0xF00C] & 0x20) && (xreg[0xF004] & 0x20) && (xreg[0xF005] & 0x18) == 0x18 && xreg[0xF015] == 0x07 && xreg[0xF0A4] == 0 && xreg[0xF0A6] == 0);

    n = writes; muted = 1; codec_tick(); muted = 0; codec_tick();              /* HDMI: the mic stays silent */
    CHECK(writes == n && xreg[0xF0A2] == 8);
    MIC_JACK = 1; codec_tick(); codec_tick();
    CHECK(writes == n + 2 && xreg[0xF0A2] == 9 && codec[21] == 0x1C3 && codec[22] == 0x1C3);
    for (int db = 0; db <= 40; db++) { volume = (int16_t)(-db * 256); codec_tick(); CHECK(codec[21] == 0x1C3 - 2 * db && codec[22] == codec[21]); }
    muted = 1; codec_tick(); CHECK(codec[21] == 0x100 && codec[22] == 0x100 && xreg[0xF0A2] == 9);
    muted = 0; volume = 0; codec_tick(); CHECK(codec[21] == 0x1C3);
    MIC_JACK = 0; codec_tick(); CHECK(codec[21] == 0x100 && xreg[0xF0A2] == 8 && errors == 0);
    MIC_JACK = 1; deaf = 1; codec_tick(); CHECK(codec[21] == 0x100 && codec[22] == 0x1C3);              /* one side missed, */
    MIC_JACK = 0; codec_tick(); CHECK(!deaf && codec[21] == 0x100 && codec[22] == 0x100 && errors == 0);    /* and unplugged */

    n = writes; codec_tick(); CHECK(writes == n && codec_get_out_level() == CODEC_OUT_MAX);          /* output jack level */
    for (unsigned l = 0; l <= CODEC_OUT_MAX; l++) { codec_set_out_level((uint8_t)l); codec_tick(); CHECK(codec[2] == (0x180 | l) && codec[3] == codec[2]); }
    codec_set_out_level(0xFF); n = writes; codec_tick(); CHECK(writes == n && codec_get_out_level() == CODEC_OUT_MAX && codec[2] == 0x1FF);
    CHECK(codec[21] == 0x100 && codec[10] == 0x1E8 && xreg[0xF0A2] == 8 && errors == 0);
    codec_set_out_level(0x60); memset(codec, 0xFF, sizeof codec); codec_init(); CHECK(codec[2] == 0x1E0 && codec[3] == 0x1E0);  /* saved level: set before init */
    n = writes; codec_tick(); CHECK(writes == n);
    codec_set_out_level(CODEC_OUT_MAX); codec_tick(); CHECK(codec[2] == 0x1FF && errors == 0);
    for (int miss = 1; miss <= 2; miss++) {                                                           /* a write the codec misses is sent again */
        deaf = miss; codec_set_out_level((uint8_t)(0x40 + miss)); codec_tick(); CHECK(codec[2] != (0x1C0 | miss) || codec[3] != codec[2]);
        codec_tick(); CHECK(!deaf && codec[2] == (0x1C0 | miss) && codec[3] == codec[2] && errors == 0);
        n = writes; codec_tick(); CHECK(writes == n);
    }
    codec_set_out_level(CODEC_OUT_MAX); codec_tick(); CHECK(codec[2] == 0x1FF && errors == 0);

    fitted = 0; xreg[0xF0A2] = 8; codec_init(); n = writes; MIC_JACK = 1; codec_tick(); /* board without a codec */
    CHECK(!codec_dbg_present && writes == n && xreg[0xF0A2] == 8);
    codec_set_out_level(0x50); codec_init(); codec_tick(); CHECK(writes == n && out_written == CODEC_OUT_MAX);
    puts("codec: all tests passed"); return 0;
}
#endif
