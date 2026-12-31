/* SPDX-License-Identifier: MIT */
#include "ms2130_regs.h"
#include "hw.h"
#include "video.h"
#include "video_common.h"
#include "uvc.h"
#include "dwc3.h"
#include "hdmirx.h"
#include "usb_hid.h"

/*
 * MS2130S video path, in the register order of the stock firmware (docs/MS2130S.md):
 * HDMI input -> pre-scaler (0xF60x) -> frame buffer (0xF58x, SDRAM) -> scaler (0xF62x)
 * -> output timing (0xF638..0xF65D) -> packetizer (0xF72x) -> DWC3 SRAM -> EP 0x83.
 * MJPEG goes through the encoder at 0xFE00 between the output timing and the packetizer.
 * MJPEG above 1080 lines or 60 fps skips the frame buffer: input -> scaler -> encoder, and the
 * SDRAM holds the finished JPEGs (0xF86x). NV12 has two buffers (0xF58x luma, 0xFE8x chroma).
 * Replaces video.c, whose clock, scaler and timing registers the S does not have.
 */
/* Clock generator channel n at 0xD100 + n * 0x40. 1 = USB, 2 = SDRAM, 3 = output pixel clock
 * (and the receiver's reference until a stream starts). Rates in kHz. */
#define CLK_SDRAM     2u
#define CLK_PIXEL     3u
#define SDRAM_RATE    200000uL

/* Debug / tuning, see docs/DEVELOPMENT.md */
__xdata uint8_t  vid_dbg_opts;        /* b2 leave the pipeline off (packetizer only) */
__xdata uint8_t  vid_dbg_flush_ms = 40u;   /* packetizer flush at a stream start, nominal ms */
__xdata uint8_t  vid_dbg_clk2;        /* 0xD196 / 0xD1D6 after setup */
__xdata uint8_t  vid_dbg_clk3;
__xdata uint8_t  vid_dbg_mode;        /* PIPE_* of the last start */
__xdata uint8_t  vid_dbg_starts;
__xdata uint16_t vid_dbg_latch;       /* ms until 0xF620 cleared at the last start, 0xFFFF = never */
__xdata uint16_t vid_dbg_src_rate;    /* input frame rate x 100 */
__xdata sdram_cal_t sdram_dbg_cal;    /* read phase of the SDRAM */

static __bit video_streaming;
static __xdata uint8_t  in_state;
/* Input encoding as 0xF130 wants it (HDMI_CS_* counts differently) */
#define IN_RGB    0u
#define IN_YUV444 1u
#define IN_YUV422 2u
#define IN_YUV420 3u
static __xdata uint8_t  in_encoding;
static __xdata uint8_t  pic_contrast = 128u;
static __xdata uint8_t  pic_brightness;
static __xdata uint8_t  pic_saturation = 128u;
static __xdata uint8_t  pic_hue;
static __xdata uint8_t  out_fmt;
static __xdata uint8_t  out_half;         /* 1 = the output runs with two pixels per clock */
static __xdata uint8_t  h_extra;          /* columns stored beyond the output width */
static __xdata uint8_t  in_rgb_full = 1u;
static __xdata uint16_t cur_htot, cur_vtot;
static __xdata uint16_t src_w, src_h, mem_w, mem_h;
static __xdata uint8_t  aspect_on = 1u;
static __xdata uint16_t in_full_w, in_full_h;  /* input size of the last start */
static __xdata uint16_t disp_w, disp_h;        /* size of the picture in the output frame, black beside and below it */
static __xdata uint16_t want_w, want_h;        /* the same as aspect_size() found it, before the path is known */

/* Paths through the chip, the stock firmware's numbers. PIPE_FIT = the input is scaled on its way
 * to the encoder, and the output runs at the input's frame rate */
#define PIPE_ONE     0x01u   /* one frame buffer: input slower than the output */
#define PIPE_TWO     0x02u   /* tear-free, output follows the input */
#define PIPE_NV12    0x10u
#define PIPE_DIRECT  0x20u   /* no buffer: same size and rate */
#define PIPE_JPEG1   0x04u   /* encoded frames repeated (input slower than the output) ... */
#define PIPE_JPEG    0x08u   /* ... or dropped */
#define PIPE_RAWIN   0x20u   /* with one of the two above: input unscaled */
#define PIPE_FIT     0x40u
#define PIPE_JBUF    (PIPE_JPEG1 | PIPE_JPEG)

/* Output timing per frame size: htot, vtot, h margin (sync + back porch), v margin, hsync, vsync */
typedef struct { uint16_t w, h, ht, vt, hm; uint8_t vm, hs, vs; } vmode_t;
static const __code vmode_t vmodes[] = {
    {1920u, 1080u, 2200u, 1125u,  96u, 20u,  44u, 5u}, {1600u, 1200u, 2160u, 1250u, 248u, 20u, 192u, 3u},
    {1360u,  768u, 1792u,  795u, 184u, 13u, 112u, 6u}, {1280u, 1024u, 1688u, 1066u, 180u, 20u, 112u, 3u},
    {1280u,  960u, 1712u,  994u, 176u, 16u, 136u, 3u}, {1280u,  720u, 1650u,  750u, 130u, 15u,  40u, 5u},
    {1024u,  768u, 1344u,  806u, 148u, 18u, 136u, 6u}, { 800u,  600u, 1056u,  628u, 108u, 14u, 128u, 4u},
    { 720u,  576u,  864u,  625u,  64u, 24u,  64u, 5u}, { 720u,  480u,  858u,  525u,  60u, 20u,  62u, 6u},
    { 640u,  480u,  800u,  525u,  64u, 20u,  96u, 2u}, {2560u, 1440u, 3000u, 1500u, 100u, 20u,  10u, 5u},
    {3840u, 2160u, 4360u, 2250u, 100u, 82u,  10u, 5u}, {4096u, 2160u, 4360u, 2250u, 100u, 82u,  10u, 5u},
    {2560u, 1080u, 3000u, 1125u, 100u, 20u,  10u, 5u}, {1920u, 1200u, 2200u, 1250u,  96u, 20u,  44u, 5u},
    {1280u,  800u, 1650u,  835u, 130u, 15u,  40u, 5u}, { 640u,  360u,  800u,  525u,  64u, 20u,  96u, 2u},
    { 384u,  216u,  800u,  525u,  64u, 20u,  96u, 2u}, { 320u,  240u,  800u,  525u,  64u, 20u,  96u, 2u}
};
#define VMODES ((uint8_t)(sizeof(vmodes) / sizeof(vmodes[0])))
/* The one of the stream. In RAM it takes 290 B less code to use */
static __xdata vmode_t mode;

static void mode_load(uint8_t i) {
    const __code uint8_t *from = (const __code uint8_t *)&vmodes[i];
    for (uint8_t n = 0u; n < sizeof(mode); n++) ((__xdata uint8_t *)&mode)[n] = from[n];
}

static void set8(uint16_t a, uint8_t m) { XREG(a) |= m; }
static void clr8(uint16_t a, uint8_t m) { XREG(a) &= (uint8_t)~m; }
static void mod8(uint16_t a, uint8_t m, uint8_t v) { XREG(a) = (uint8_t)((XREG(a) & (uint8_t)~m) | v); }

/* Not delay_ms(): the length of these waits was tried on a card, and they serve USB */
static void wait_ms(uint8_t ms) {
    while (ms--) {
        for (uint16_t i = 0u; i < 2000u; i++) {
            /* a USB event that waits a millisecond can cost an audio packet */
            if ((uint8_t)i == 0u) usb_hid_drain_start_audio();
            __asm nop __endasm;
        }
    }
}

/* Stock 0x9FFA (bank 1): VCO between 1.25 and 2.5 GHz, 20-bit fraction. Returns the status. */
static uint8_t clock_set(uint8_t ch, uint32_t rate) {
    static __xdata uint32_t m, f;
    uint16_t base = 0xD100u + ((uint16_t)ch << 6);
    uint8_t gate = (uint8_t)(1u << ch);
    uint8_t div = 7u, n, st = 0u;

    m = rate << 8;
    while (m >= 2500000uL && div) {
        div--;
        m >>= 1;
    }
    f = ((m % 24000uL) << 17) / 3000uL;

    clr8(base + 1u, 0x40u);
    set8(base, 0x07u);
    clr8(0xF00Eu, gate);
    clr8(base + 1u, 0x02u);
    XREG(base + 8u) = (uint8_t)(m / 24000uL);
    XREG(base + 9u) = (uint8_t)f;
    XREG(base + 10u) = (uint8_t)(f >> 8);
    XREG(base + 11u) = (uint8_t)(f >> 16);
    mod8(base + 7u, 0x01u, f ? 1u : 0u);
    mod8(base, 0xF0u, (m <= 1480000uL) ? 0x10u : 0x20u);
    XREG(base + 3u) = 0x20u;
    XREG(base + 5u) = div;
    clr8(base + 7u, 0x20u);
    XREG(base + 15u) = 0u;
    clr8(base, 0x07u);
    wait_ms(1u);
    set8(0xF00Eu, gate);
    set8(base + 1u, 0x02u);
    XREG(base + 16u) = 1u;
    for (n = 0u; n < 10u; n++) {
        st = XREG(base + 22u) & 0x07u;
        if (st == 7u) break;
        wait_ms(1u);
    }
    return st;
}

uint8_t video_receiver_clock(void) {
    uint8_t n, st = clock_set(CLK_PIXEL, 160000uL);

    /* Stock gives this one 100 polls, and carries on without a lock as well */
    for (n = 90u; n && st != 7u; n--) {
        wait_ms(1u);
        st = XREG(0xD1D6) & 0x07u;
    }
    return st;
}

/* --- SDRAM --- */
/* Only the low 5 bits of tap count */
static void sdram_tap_load(uint8_t tap) {
    mod8(0xF5C1u, 0x1Fu, tap & 0x1Fu);
    XREG(0xF5CF) |= 0x80u;
    XREG(0xF5CF) &= (uint8_t)~0x80u;
}

static const __code regop_t sdram_start_table[] = {
    REG_CLR(0xF015, 0x01),
    REG_WR (0xF014, 0x33),
    REG_SET(0xF003, 0x40),
    REG_SET(0xF00B, 0x40),
    REG_WR (0xF014, 0x23),
    REG_CLR(0xF5EA, 0x06),
    REG_WR (0xF5E5, 0x51),
    REG_CLR(0xF508, 0x70),
    REG_SET(0xF507, 0x04),
    REG_MOD(0xF513, 0x3F, 0x30),
    REG_MOD(0xF510, 0x07, 0x01),
    REG_SET(0xF510, 0x08),
    REG_CLR(0xF514, 0x02),
    REG_SET(0xF5ED, 0x01),
    REG_END
};

static void sdram_start(void) {
    vid_dbg_clk2 = clock_set(CLK_SDRAM, SDRAM_RATE);
    run_table(sdram_start_table);
    wait_ms(2u);
    XREG(0xF5CF) &= (uint8_t)~0x20u;
}

/* The same as video_sdram_calibrate() of the other boards, but at one clock and without stock's fallback, which this chip
 * doesn't have.
 * Bit 0 of 0xF5C0 starts a test and reads 1 after it when the phase works. Every phase fails
 * while the pixel clock (channel 3) is stopped. */
static void sdram_train(void) {
    uint8_t tap, pass = 0u;

    for (tap = 0u; tap < 32u; tap++) {
        sdram_tap_load(tap);
        XREG(0xF5C0) |= 0x01u;
        wait_ms(10u);
        pass >>= 1;
        if (XREG(0xF5C0) & 0x01u) pass |= 0x80u;
        if ((tap & 7u) == 7u) sdram_dbg_cal.pass[tap >> 3] = pass;
    }
    video_tap_choose(&sdram_dbg_cal);
}

/* --- Pipeline --- */

/* Two whole 1M-word halves of the 16 MiB; stock's power-on layout */
static const __code regop_t frame_buffer_table[] = {
    REG_WR(0xF583, 0x0D),
    REG_WR(0xF58C, 0x25),
    REG_WR(0xF584, 0xFF), REG_WR(0xF591, 0x00),     /* ends and starts */
    REG_WR(0xF585, 0xFF), REG_WR(0xF592, 0x00),
    REG_WR(0xF586, 0x0F), REG_WR(0xF593, 0x00),
    REG_WR(0xF587, 0xFF), REG_WR(0xF594, 0x00),
    REG_WR(0xF588, 0xFF), REG_WR(0xF595, 0x00),
    REG_WR(0xF589, 0x1F), REG_WR(0xF596, 0x10),
    REG_WR(0xF5A5, 0x00), REG_WR(0xF5A6, 0x00), REG_WR(0xF5A7, 0x18),
    REG_WR(0xF5A8, 0xFF), REG_WR(0xF5A9, 0xFF), REG_WR(0xF5AA, 0x1F),
    REG_END
};
static const __code regop_t processing_table[] = {
    REG_SET(0xF632, 0x80),         /* scaler takes sizes, not steps */
    REG_SET(0xF633, 0x80),
    REG_MOD(0xF636, 0x06, 0x02),
    REG_WR (0xFC84, 0x7A),
    REG_CLR(0xFC8E, 0x11),
    REG_CLR(0xFC8F, 0x11),
    REG_CLR(0xFCBA, 0x1F),
    REG_END
};

static void input_format(void);

/* 0xFCB9 bit 0 puts the pattern generator in place of the picture, 0xFCBA bits 4:0 select what it shows:
 * the MS2130's 0xF6E9 and 0xF6EA with the same codes (0 to 4 = black, blue, green, red, white).
 * video_pattern_code() says which one */
static void pic_apply(void) {
    uint8_t code = video_pattern_code();
    if (!code) {
        XREG(0xFCB9) &= (uint8_t)~0x01u;
        input_format();
        return;
    }
    input_format();                 /* the generator makes YCbCr: no rgb_exact() for it */
    mod8(0xFCBAu, 0x1Fu, code - 1u);
    XREG(0xFCB9) |= 0x01u;
}

void video_pattern_update(void) {
    if (video_streaming) pic_apply();
}

/* Stock 0xAD93: stop input and output, then reset the video blocks */
static const __code regop_t stop_table[] = {
    REG_CLR(0xFCBA, 0x1F),
    REG_SET(0xFCB9, 0x01),
    REG_CLR(0xF007, 0xF3),
    REG_CLR(0xF04C, 0x07),
    REG_SET(0xF050, 0x01),
    REG_CLR(0xF06C, 0x01),
    REG_SET(0xF06C, 0x06),
    REG_SET(0xF06D, 0x20),
    REG_CLR(0xF06E, 0x07),
    REG_CLR(0xF06F, 0x0F),
    REG_CLR(0xF008, 0x04),
    REG_CLR(0xF065, 0x01),
    REG_CLR(0xF136, 0x0C),
    REG_CLR(0xF660, 0x01),
    /* The SDRAM is powered down as well: without its restart no frame reached the output */
    REG_WR (0xF014, 0x32),
    REG_SET(0xF015, 0x01),
    REG_END
};
static const __code regop_t reset_table[] = {
    REG_SET(0xF5CF, 0x20),
    REG_CLR(0xF5ED, 0x01),
    REG_CLR(0xF00B, 0xF8),
    REG_CLR(0xF003, 0xF8),
    REG_CLR(0xF00C, 0x7F),
    REG_CLR(0xF004, 0x7F),
    REG_END
};

static void pipeline_stop(void) {
    run_table(stop_table);
    wait_ms(1u);
    run_table(reset_table);
}

static uint16_t min16(uint16_t a, uint16_t b) { return (a < b) ? a : b; }

/* Input frame rate x 100 from the period in 24 MHz ticks */
static uint16_t input_rate(void) {
    uint32_t t = dwc_hdmi_read32(HDMI_MD_FRAME_TICKS);
    return (t < 40000uL) ? 0u : (uint16_t)(2400000000uL / t);
}

/* The 4-tap filter of a horizontal reduction takes pixels outside the picture as 0, below black,
 * which made the outer 2 to 3 columns too bright. So 6 more columns are stored and the output
 * window starts 4 columns early and ends 2 late (the picture comes 1 column late). */
#define H_EXTRA       6u
#define H_EXTRA_LEFT  4u
#define H_EXTRA_RAW   8u         /* NV12, RGB24 and out_half: a multiple of 4 pixels for the buffer pitch */

/* What the SDRAM carries besides the output of 1440p30 from 1440p60 (663 MB/s, clean; 811 was not) */
#define SDRAM_BYTES   700000000uL
/* The same for 1280x720 in YUY2, as frames in and out per second: 240 in and 144 out tore */
#define SDRAM_720P_RATES 379u

/* One buffer has 4 MiB, each half of the tear-free pair 8 MiB. A larger frame ran into the next
 * (1920x1080 RGB24 from 4K30: two pictures, split at 4 of its 6 MB) */
#define FRAME_BYTES_ONE  4194304uL
#define FRAME_BYTES_TWO  8388608uL

/* 1 = a w x h picture can't go through the frame buffer */
static uint8_t too_large(uint16_t w, uint16_t h, uint8_t bpp, uint8_t fps) {
    static __xdata uint32_t n;
    n = (uint32_t)w * h * bpp;
    if (n > ((vid_dbg_mode == PIPE_TWO) ? FRAME_BYTES_TWO : FRAME_BYTES_ONE)) return 1u;
    return (n * (vid_dbg_src_rate / 100u + 1u + fps) > SDRAM_BYTES) ? 1u : 0u;
}

/* MJPEG larger than 1080p through the tear-free buffer, with every frame of a 60 Hz input (PIPE_JBUF
 * loses 1 to 2 %). Clean up to 1440p60 and 4K30; 4K60 and 1080p120 came out as mixed frames. Not for
 * inputs that would lose detail in the buffer. */
static uint8_t jpeg_fits_buffer(uint16_t out_w, uint16_t out_h, uint8_t fps) {
    return (out_h > 1080u && fps <= 60u && (uint32_t)out_w * out_h * fps <= 4096uL * 2160uL * 30uL
            && min16(src_w, out_w) <= 1920u && min16(src_h, out_h) <= 1200u) ? 1u : 0u;
}

static __xdata uint32_t as_a, as_b;     /* fixed places: temporaries would not fit the internal RAM */
static __xdata uint16_t as_n, as_m;

static void aspect_mul(void) { as_a = (uint32_t)as_n * as_m; }

/* as_n = as_a / as_m, even, or the whole frame (full) if less than 8 pixels are missing
 * (1366 x 768 and the like) */
static void aspect_div(uint16_t full) {
    as_a /= as_m;
    as_n = (uint16_t)as_a & (uint16_t)~1u;
    if (as_n < 64u) as_n = 64u;
    if (as_n + 8u >= full) as_n = full;
}

/* Size of the picture in the output frame: an input narrower than the frame gets bars left and right,
 * a wider one a single bar below. It can't be centred: with the picture's first line (0xF644) more than
 * one below the frame's (0xF64C) no frame comes out (docs/MS2130S.md).
 * Not NV12: the last bar of a frame was never sent, so every frame was too short. */
static void aspect_size(void) {
    want_w = mode.w;
    want_h = mode.h;
    if (!aspect_on || !in_full_h || out_fmt == VID_FMT_NV12) return;
    as_n = in_full_w;
    as_m = want_h;
    aspect_mul();
    as_b = as_a;
    as_n = want_w;
    as_m = in_full_h;
    aspect_mul();
    if (as_b < as_a) {
        as_a = as_b;
        aspect_div(want_w);
        if (as_n != want_w) want_w = as_n & (uint16_t)~3u;
    } else {
        as_m = in_full_w;
        aspect_div(want_h);
        want_h = as_n;
    }
}

/* 1 = a size the output timing table knows: PIPE_JBUF needs the timing of a standard input */
static uint8_t is_standard(uint16_t w, uint16_t h) {
    for (uint8_t i = 0u; i < VMODES; i++) {
        if (vmodes[i].w == w && vmodes[i].h == h) return 1u;
    }
    return 0u;
}


/* The buffers' registers start at 0xF580 (picture), 0xF860 (encoded frames) and 0xFE80 (chroma of NV12) */
static void buffer_run(uint16_t base, uint8_t on) {
    mod8(base + 1u, 0x01u, on ? 0x01u : 0u);
    mod8(base + 0x0Bu, 0x80u, on ? 0x80u : 0u);
}

/* First word and end of a buffer's two parts, at the offsets 4..9 and 0x11..0x16 */
static void buffer_ranges(uint16_t base, const __code uint8_t *v) {
    for (uint8_t i = 0u; i < 6u; i++) {
        XREG(base + 4u + i) = v[i];
        XREG(base + 0x11u + i) = v[6u + i];
    }
}

static void buffer_pitch(uint16_t base, uint16_t words) {
    words = (words + 1u) >> 1;
    XREG16(base + 0x17u) = words;
    XREG16(base + 0x19u) = words;
}

static const __code regop_t jpeg_repeat_table[] = {
    REG_SET(0xF861, 0x08),
    REG_SET(0xF86B, 0x20),
    REG_END
};
static const __code regop_t jpeg_drop_table[] = {
    REG_CLR(0xF861, 0x08),
    REG_CLR(0xF86B, 0x20),
    REG_WR (0xF895, 0x80),
    REG_WR (0xF896, 0xF0),
    REG_END
};
/* The buffer isn't on yet (buffer_run()): pipeline_start() does it once the SDRAM runs. On from here, the first
 * JPEG of an unscaled 1440p60 came out cut and 3 more were lost. */
static const __code regop_t jpeg_buffer_table[] = {
    REG_WR (0xF863, 0x0D),
    REG_WR (0xF86C, 0x25),
    REG_SET(0xF861, 0x20),
    REG_SET(0xF04C, 0x04),
    REG_SET(0xF004, 0x10),
    REG_SET(0xF00C, 0x04),
    REG_END
};

/* Encoded frames in the SDRAM (stock 0x884F, bank 1). They leave at an even pace, counted with the
 * 150 MHz USB clock */
static void jpeg_buffer_setup(uint8_t fps) {
    static const __code uint8_t two[12] = { 0xFFu, 0xFFu, 0x0Fu, 0xFFu, 0xFFu, 0x1Fu, 0u, 0u, 0u, 0u, 0u, 0x10u };
    static const __code uint8_t one[12] = { 0xFFu, 0xFFu, 0x1Fu, 0xFFu, 0xFFu, 0x1Fu, 0u, 0u, 0u, 0u, 0u, 0x10u };
    static __xdata uint32_t period;
    buffer_run(0xF580u, 0u);
    period = 1000000uL / fps * 150uL;
    XREG32(0xF141u) = period;
    XREG32(0xF145u) = 62500uL;
    XREG32(0xF149u) = period - 62500uL;
    XREG(0xF151) = 0x10u;
    XREG(0xF884) = 0u;
    if (vid_dbg_mode & PIPE_JPEG1) {
        run_table(jpeg_repeat_table);
        buffer_ranges(0xF860u, two);
        XREG(0xF14F) = 0u;
    } else {
        run_table(jpeg_drop_table);
        buffer_ranges(0xF860u, one);
        XREG(0xF14F) = 3u;
    }
    run_table(jpeg_buffer_table);
}

static const __code regop_t nv12_luma_table[] = {
    REG_WR (0xF5A4, 0x00),
    REG_WR (0xF5BF, 0x07),
    REG_SET(0xFE81, 0x08),
    REG_SET(0xFE8B, 0x20),
    REG_END
};
static const __code regop_t nv12_chroma_table[] = {
    REG_WR (0xFEA4, 0x01),
    REG_SET(0xFE81, 0x20),
    REG_WR (0xFE83, 0x0D),
    REG_WR (0xFE8C, 0x25),
    REG_SET(0xFEBD, 0x10),
    REG_END
};

/* Luma and chroma buffers (stock 0x8A59, bank 1) */
static void nv12_buffer_setup(void) {
    static const __code uint8_t luma[12] = { 0xFFu, 0xFFu, 0x09u, 0xFFu, 0xFFu, 0x19u, 0u, 0u, 0u, 0u, 0u, 0x10u };
    static const __code uint8_t chroma[12] = { 0xFFu, 0xFFu, 0x0Fu, 0xFFu, 0xFFu, 0x1Fu, 0u, 0u, 0x0Au, 0u, 0u, 0x1Au };
    XREG(0xF581) |= 0x08u;
    XREG(0xF58B) |= 0x20u;
    buffer_ranges(0xF580u, luma);
    run_table(nv12_luma_table);
    buffer_ranges(0xFE80u, chroma);
    run_table(nv12_chroma_table);
    buffer_run(0xFE80u, 1u);
}

static uint8_t same_rate(uint8_t fps) {
    uint16_t want = (uint16_t)fps * 100u;
    return (uint16_t)(vid_dbg_src_rate - want + 29u) < 59u;
}

/* Two pixels per clock at the input, and at the output */
static const __code regop_t half_in_table[] = {
    REG_CLR(0xF06C, 0x02),
    REG_SET(0xF007, 0x20),
    REG_END
};
static const __code regop_t half_out_table[] = {
    REG_CLR(0xF06C, 0x04),
    REG_SET(0xF007, 0x40),
    REG_END
};
/* PIPE_TWO, PIPE_ONE */
static const __code regop_t two_buffers_table[] = {
    REG_CLR(0xF581, 0x08),
    REG_CLR(0xF58B, 0x20),
    REG_WR (0xF5A4, 0x12),
    REG_WR (0xF119, 0x00),
    REG_WR (0xF5B5, 0x80),
    REG_WR (0xF5B6, 0xF0),
    REG_END
};
static const __code regop_t one_buffer_table[] = {
    REG_SET(0xF581, 0x08),
    REG_SET(0xF58B, 0x20),
    REG_WR (0xF5A4, 0x00),
    REG_END
};

/* Stock 0x8E9F / 0x8F0C and its policy at 0xB6A0: path, both scalers and the buffer pitch */
static void pipeline_configure(uint16_t out_w, uint16_t out_h, uint8_t fps) {
    static __xdata uint32_t last;
    static __xdata uint16_t pitch, base;
    static __xdata uint8_t  q, enough, same, extra;
    uint8_t bpp = (out_fmt == VID_FMT_RGB24) ? 3u : 2u;

    buffer_run(0xF860u, 0u);
    buffer_run(0xFE80u, 0u);
    XREG(0xF5BF) = 0u;
    run_table(frame_buffer_table);
    vid_dbg_src_rate = input_rate();
    enough = (uint16_t)(vid_dbg_src_rate + 90u) >= (uint16_t)fps * 100u;
    same = src_w == out_w && src_h == out_h;

    /* Two pixels per clock at the output where one would need more than the clock generator's 600 MHz */
    out_half = 0u;
    if (out_fmt == VID_FMT_NV12) {
        out_half = (out_w > 2560u || (out_w == 2560u && fps > 30u) || (out_w == 1920u && fps > 60u)) ? 1u : 0u;
    } else if (out_fmt == VID_FMT_MJPEG && out_w >= 2560u) {
        out_half = (vid_dbg_src_rate >= 6500u || (out_w >= 3840u && vid_dbg_src_rate >= 4950u && src_w != out_w)) ? 1u : 0u;
    }
    /* Above 65 Hz the input is stored at half width, unless the output is identical; and above
     * 297 MHz (4:2:0 at 4K60) */
    if (((vid_dbg_src_rate >= 6500u && src_h >= 720u && out_w >= 1280u) || in_encoding == IN_YUV420)
        && !(same && out_fmt != VID_FMT_NV12
             && (same_rate(fps) || (out_fmt != VID_FMT_MJPEG && in_encoding != IN_YUV420 && fps > 60u
                     && vid_dbg_src_rate / 100u + fps <= SDRAM_720P_RATES)))) {
        run_table(half_in_table);
        src_w >>= 1;
    }
    if (out_half) {
        run_table(half_out_table);
        out_w >>= 1;
        disp_w >>= 1;
    }

    if (out_fmt == VID_FMT_NV12) {
        vid_dbg_mode = PIPE_NV12;
    } else if (out_fmt == VID_FMT_MJPEG && (out_h > 1080u || fps > 60u) && src_h > 600u
               && vid_dbg_src_rate < ((out_h > 1080u) ? 6500u : 0xFFFFu)
               && !(enough && jpeg_fits_buffer(out_half ? out_w << 1 : out_w, out_h, fps))
               && is_standard((XREG(0xF007) & 0x20u) ? src_w << 1 : src_w, src_h)) {
        /* At equal rates PIPE_JPEG left gaps; the other one fills them with the last frame */
        vid_dbg_mode = (enough && !same_rate(fps)) ? PIPE_JPEG : PIPE_JPEG1;
        if (src_w == out_w && src_h == out_h) {
            vid_dbg_mode |= PIPE_RAWIN;
            if (same_rate(fps) && out_h < 1080u) vid_dbg_mode = PIPE_DIRECT;
        } else {
            vid_dbg_mode |= PIPE_FIT;
        }
    } else if (out_fmt == VID_FMT_RGB24 && src_w == out_w && src_h == out_h && same_rate(fps)) {
        vid_dbg_mode = PIPE_DIRECT;
    } else {
        vid_dbg_mode = enough ? PIPE_TWO : PIPE_ONE;
    }

    base = 0xF580u;
    if (vid_dbg_mode == PIPE_DIRECT) {
        buffer_run(0xF580u, 0u);
    } else if (vid_dbg_mode & PIPE_JBUF) {
        base = 0xF860u;
        jpeg_buffer_setup(fps);
    } else if (vid_dbg_mode == PIPE_NV12) {
        nv12_buffer_setup();
    } else if (vid_dbg_mode == PIPE_TWO) {
        run_table(two_buffers_table);
    } else {
        run_table(one_buffer_table);
    }
    if (base == 0xF580u && vid_dbg_mode != PIPE_DIRECT) {
        XREG(0xF581) |= 0x20u;
        XREG(0xF007) |= 0x01u;
    }
    run_table(processing_table);

    mem_w = min16(src_w, disp_w);
    /* PIPE_JBUF scales on the way in, with the input's lines: no line is left for a bar */
    if (vid_dbg_mode & PIPE_JBUF) disp_h = out_h;
    mem_h = min16(src_h, disp_h);
    h_extra = 0u;
    if (vid_dbg_mode & PIPE_RAWIN) {
        XREG(0xF06C) |= 0x01u;       /* input straight to the encoder; without it a flat grey or green picture */
    } else if (vid_dbg_mode & PIPE_FIT) {
        XREG(0xF065) |= 0x01u;
        XREG(0xF660) |= 0x01u;
        if (src_w >= mem_w + H_EXTRA_RAW && disp_w == out_w) h_extra = H_EXTRA_RAW;
        mem_w += h_extra;
    } else if (vid_dbg_mode & (PIPE_ONE | PIPE_TWO | PIPE_NV12)) {
        /* Larger frames are stored smaller and enlarged at the output. Stock's limit is 1920x1080,
         * and 1280x720 for RGB24; more is possible where the SDRAM keeps up */
        if (out_fmt == VID_FMT_NV12 || mem_w > 2560u || mem_h > 1440u
            || too_large(mem_w, mem_h, bpp, fps)) {
            mem_w = min16(mem_w, 1920u);
            mem_h = min16(mem_h, 1080u);
        }
        if (bpp == 3u && too_large(mem_w, mem_h, bpp, fps)) {
            mem_w = min16(mem_w, 1280u);
            mem_h = min16(mem_h, 720u);
        }
        extra = (!out_half && (out_fmt == VID_FMT_YUY2 || out_fmt == VID_FMT_MJPEG)) ? H_EXTRA : H_EXTRA_RAW;
        /* Next to a bar they would be seen */
        if (src_w >= mem_w + extra && disp_w == out_w) h_extra = extra;
        mem_w += h_extra;
    }

    XREG16(0xF610u) = src_w;
    XREG16(0xF612u) = src_h;
    XREG16(0xF614u) = mem_w;
    XREG16(0xF616u) = mem_h;
    if (out_fmt == VID_FMT_NV12) {
        mod8(0xF618u, 0x07u, 0x03u);
        XREG(0xF06F) |= 0x01u;
    } else {
        /* 4:2:2 in the buffer; not RGB24, nor the picture that goes to the encoder unscaled */
        q = (bpp == 3u || (vid_dbg_mode & PIPE_RAWIN)) ? 0u : 1u;
        mod8(0xF618u, 0x07u, q);
        XREG(0xF06F) &= (uint8_t)~0x07u;
        mod8(0xF11Bu, 0x01u, q);
    }
    XREG16(0xF11Cu) = mem_w;
    q = (uint8_t)((src_w - 1u) / mem_w);
    /* Stock has 0x08 below 2x, whose edges overshoot by 12 % of the step: a dark and a bright line beside
     * every edge. 0x10 has 2.6 % there, is as sharp, and keeps 1 pixel stripes free of patterns */
    mod8(0xF604u, 0x3Cu, !q ? 0x04u : (q < 4u) ? 0x10u : (q < 8u) ? 0x20u : 0x30u);
    q = (uint8_t)((src_h - 1u) / mem_h);
    mod8(0xF605u, 0xF0u, !q ? 0x30u : (q < 4u) ? 0u : 0x40u);
    mod8(0xF606u, 0xFCu, (q < 4u) ? 0u : (q < 8u) ? 0x08u : 0x10u);
    /* Bits 0 and 1 (as left by reset and by stock) make the step in / (stored - 1): the picture
     * ended one column and one line early, with a dark last line. 1:1 needs them set. */
    mod8(0xF607u, 0x03u, ((src_w > mem_w) ? 0u : 0x01u) | ((src_h > mem_h) ? 0u : 0x02u));
    pitch = mem_w;                          /* of a line in the buffer, in 16-bit words */
    if (out_fmt == VID_FMT_NV12) {
        q = 0x40u;
        extra = 0u;
        pitch >>= 1;
    } else if (bpp == 3u) {
        q = 0x08u;
        extra = 0x04u;
        pitch = (pitch >> 1) * 3u;
    } else {
        q = 0x10u;
        extra = 0x01u;
    }
    mod8(0xF636u, 0x78u, q);
    mod8(0xF637u, 0x07u, extra);

    XREG16(0xF622u) = mem_w;
    XREG16(0xF624u) = disp_w + h_extra;
    XREG16(0xF626u) = mem_h;
    XREG16(0xF628u) = disp_h;
    /* Taken off the stored size for the step of an enlargement: with 0 the last column or line
     * was blended with nothing and came out at half brightness. */
    mod8(0xF634u, 0x07u, (mem_h < disp_h && !(vid_dbg_mode & PIPE_FIT)) ? 1u : 0u);
    mod8(0xF635u, 0x07u, (mem_w < disp_w) ? 1u : 0u);
    mod8(0xF632u, 0x02u, (mem_w == disp_w + h_extra) ? 0x02u : 0u);
    mod8(0xF633u, 0x02u, (mem_h == disp_h) ? 0x02u : 0u);

    /* Tear-free switching between the two halves */
    q = (vid_dbg_mode == PIPE_TWO
         || (!(vid_dbg_mode & (PIPE_JBUF | PIPE_NV12)) && vid_dbg_src_rate > (uint16_t)fps * 100u)) ? 1u : 0u;
    mod8(base + 0x0Eu, 0x22u, q ? 0x22u : 0u);
    mod8(base + 0x02u, 0xC0u, q ? 0x80u : 0u);
    buffer_pitch(base, pitch);
    if (vid_dbg_mode == PIPE_NV12) {
        XREG(0xFE8E) &= (uint8_t)~0x22u;
        XREG(0xFE82) &= (uint8_t)~0xC0u;
        buffer_pitch(0xFE80u, pitch);
    }
    if (vid_dbg_mode == PIPE_TWO) {
        XREG(0xF5BE) = (uint8_t)((pitch + 15u) >> 4);
        last = (((uint32_t)mem_w * mem_h * bpp + 3uL) >> 2) - 1uL;
        XREG(0xF584) = (uint8_t)last;
        XREG(0xF585) = (uint8_t)(last >> 8);
        XREG(0xF586) = (uint8_t)(last >> 16) & 0x1Fu;
    }
    if (vid_dbg_mode & (PIPE_ONE | PIPE_TWO | PIPE_NV12)) {
        buffer_run(0xF580u, 1u);
    }
    XREG(0xF600) |= 0x01u;
    XREG(0xF620) |= 0x01u;
}

/* --- MJPEG encoder ---
 * The MS2130's block at 0xFE00 instead of 0xF800, with eight engines that take turns, one
 * 16x8 MCU each. Every MCU starts with a restart marker (DRI = 1). The registers are
 * write-only: reads return whatever was on the bus. */

#define JPEG_ENGINES 8u

/* The encoder takes a write with its pixel clock, down to 4 MHz at 640x480 and 10 fps. Back to
 * back, writes got lost below about 30 fps: the SOF0 width lost its high byte (640 became 128).
 * The loop is more than ten times as long as the gap that failed. */
static void jpeg_put(uint16_t reg, uint8_t v) {
    uint8_t n;
    XREG(reg) = v;
    for (n = 40u; n; n--) { __asm nop __endasm; }
}

/* The same for one register after the other, from jpeg_at on */
static __xdata uint16_t jpeg_at;
static void jpeg_next(uint8_t v) {
    jpeg_put(jpeg_at++, v);
}

/* Once per start, before the pipeline runs: done again on a running bridge, as stock does,
 * the SOF0 marker had a height or width of 0. */
static void jpeg_configure(uint16_t w, uint16_t h) {
    uint16_t count;
    uint16_t rows = h >> 3;
    uint16_t cols = w >> 4;                  /* 256 at 4096 */
    uint8_t rem = (uint8_t)cols & 7u, i;

    jpeg_put(0xFE20, 0x02u);
    jpeg_put(0xFE20, 0u);
    jpeg_put(0xFE20, 0x01u);                 /* 7:6 = 0: eight engines */
    jpeg_at = 0xFE00u;
    for (i = 0u; i < 4u; i++) jpeg_next(0u);
    cols >>= 3;
    for (i = 0u; i < JPEG_ENGINES; i++) {
        count = rows * (cols + (i < rem ? 1u : 0u)) - 1u;
        jpeg_next((uint8_t)(h >> 8));
        jpeg_next((uint8_t)h);
        jpeg_next(0x01u);
        jpeg_next(0xE6u);           /* the MS2130's 0xE2 + restart markers */
        jpeg_next(0u);
        jpeg_next(0u);
        jpeg_next((uint8_t)(count >> 8));
        jpeg_next((uint8_t)count);
        if (!i) jpeg_at = 0xFE30u;
        usb_hid_drain();
    }
    jpeg_at = 0xFE0Cu;
    jpeg_next((uint8_t)(w >> 8));
    jpeg_next((uint8_t)w);
    for (i = 0u; i < 18u; i++) {
        static const __code uint8_t comp[18] = {  /* 4:2:2 */
            0, 0, 0, 0, 0x21, 0x10, 0, 0, 0x11, 0x07, 0, 0, 0x11, 0x07, 0, 0, 0, 1
        };
        jpeg_next(comp[i]);
    }
    jpeg_put(0xFE26, 0u);
    for (i = 0u; i < 128u; i++) {
        jpeg_put(0xFE27, video_jpeg_quant(i));
        if ((i & 15u) == 0u) usb_hid_drain();
    }
    jpeg_at = 0xFE21u;
    jpeg_next((uint8_t)w);        /* low byte first here */
    jpeg_next((uint8_t)(w >> 8));
    jpeg_next((uint8_t)h);
    jpeg_next((uint8_t)(h >> 8));
    jpeg_at = 0xFE00u;
    for (i = 0u; i < 3u; i++) jpeg_next(0u);
    jpeg_next(0x01u);
}

/* PIPE_FIT: the output runs line-locked to the input. Output lines and the delay between the two
 * pictures (0xF664), stock 0xA7F1 */
static uint8_t fit_timing(void) {
    static __xdata uint32_t a, b;
    uint8_t vm = mode.vm;
    uint16_t blank, off;
    cur_vtot = (uint16_t)((uint32_t)hdmirx_get_input_vtot() * mode.h / src_h);
    if (cur_vtot <= mode.h) cur_vtot = mode.vt;     /* no usable reading (0): it is a divisor below */
    blank = cur_vtot - mode.h;
    if (blank <= vm + 2u) vm = (uint8_t)(blank >> 1);
    a = 1000000uL / mode.h * vm;
    b = 1000000uL / src_h * ((uint16_t)dwc_hdmi_read32(0xE194u) + (uint16_t)(dwc_hdmi_read32(0xE190u) >> 16));
    a = (b > a) ? b - a : a - b;
    off = (uint16_t)((cur_vtot + a / (1000000uL / cur_vtot)) % cur_vtot) + mode.h / src_h;
    if (mode.h >= src_h) off += 6u;
    else off += 0xAAAAu / min16(mode.w >> out_half, src_w) - 3u;
    XREG16(0xF664u) = off;
    return vm;
}

static void timing_configure(uint8_t fps) {
    static __xdata uint16_t t[8];
    static __xdata uint32_t rate;
    uint8_t i, vm = mode.vm;
    uint16_t w = mode.w >> out_half, h = mode.h;
    cur_htot = mode.ht;
    cur_vtot = mode.vt;
    if (vid_dbg_mode & PIPE_FIT) {
        vm = fit_timing();
        fps = (uint8_t)((vid_dbg_src_rate + 50u) / 100u);
    } else if (vid_dbg_mode == PIPE_NV12) {
        cur_vtot += h >> 1;             /* the chroma lines follow the luma's */
        h += (h >> 1) + 7u;
    }
    /* With 0xF007 bit 7 the output waits for the input and follows it frame by frame, if its own
     * clock is fast enough. At 0.05 % some sizes ran free and 1280x960 dropped one frame in 6
     * (1280x720 one in 44); 0.5 % was still not enough, 1 % and 2 % were for every size.
     * At other rates there is nothing to follow, and the margin would change the frame rate. */
    rate = (uint32_t)cur_htot * cur_vtot * fps / 1000uL;
    if (vid_dbg_mode & (PIPE_ONE | PIPE_TWO)) {
        rate += 1uL + (rate >> ((vid_dbg_mode == PIPE_TWO
                                 && vid_dbg_src_rate <= (uint16_t)fps * 101u) ? 6 : 11));
        /* MJPEG: see jpeg_fits_buffer(). 4K60 from an input that PIPE_FIT can't take (1080p120) has
         * fewer frames. Stock stops at 200 MHz: 44 fps at 1440p60, 20 at 4K30 */
        if (out_fmt == VID_FMT_MJPEG && rate > 300000uL) rate = 300000uL;
    } else if ((vid_dbg_mode & PIPE_FIT) && rate <= 40000uL) {
        cur_htot <<= 1;                         /* the encoder needs more than 40 MHz here */
        rate <<= 1;
    }
    if (rate > 600000uL) rate = 600000uL;
    vid_dbg_clk3 = clock_set(CLK_PIXEL, rate);
    if (out_fmt == VID_FMT_MJPEG
        && (rate >= 300000uL || (vid_dbg_mode == PIPE_DIRECT && in_encoding == IN_YUV420))) XREG(0xF008) |= 0x04u;
    t[0] = cur_htot >> out_half;
    t[1] = cur_vtot;
    t[2] = mode.hs;
    t[3] = mode.vs;
    t[4] = mode.hm;
    t[5] = mode.hm + w;
    t[6] = vm;
    t[7] = vm + h;
    for (i = 0u; i < 8u; i++) XREG16(0xF638u + ((uint16_t)i << 1)) = t[i];
    for (i = 4u; i < 8u; i++) XREG16(0xF640u + ((uint16_t)i << 1)) = t[i];
    /* Only the picture window, not the frame's at 0xF648 */
    if (h_extra) {
        XREG16(0xF640u) = t[4] - H_EXTRA_LEFT;
        XREG16(0xF642u) = t[5] + (h_extra - H_EXTRA_LEFT);
    } else if (disp_w != w) {
        t[0] = t[4] + ((w - disp_w) >> 1);
        XREG16(0xF640u) = t[0];
        XREG16(0xF642u) = t[0] + disp_w;
    }
    if (disp_h != mode.h) XREG16(0xF646u) = t[6] + disp_h;
    XREG16(0xF65Au) = t[7];
    XREG16(0xF65Cu) = t[1] - t[7];
    mod8(0xF04Cu, 0x02u, (out_fmt == VID_FMT_MJPEG) ? 0x02u : 0u);
    if (out_fmt == VID_FMT_RGB24) {
        XREG(0xF06D) &= (uint8_t)~0x20u;
        mod8(0xF06Eu, 0x07u, 0x02u);
    }
    XREG(0xFC80) &= (uint8_t)~0x01u;          /* no sharpening (stock turns it on): 1:1 is pixel-exact */
    XREG(0xFC85) &= (uint8_t)~0x02u;
}

/* Stock 0xAB86 */
static void pipeline_start(uint8_t fps) {
    static const __code uint8_t yuv420[31] = {
        0x10, 0x56, 0xD0, 0x20, 0x10, 0x01, 0x31, 0x00, 0x40, 0x00, 0x00, 0x0E, 0x00, 0xFF, 0x03, 0x00,
        0x00, 0x21, 0x00, 0x02, 0x00, 0x04, 0x07, 0x00, 0x00, 0x00, 0x00, 0x08, 0x01, 0x11, 0x00
    };
    uint16_t base = (vid_dbg_mode & PIPE_JBUF) ? 0xF860u : 0xF580u;
    uint8_t buffered = (vid_dbg_mode != PIPE_DIRECT) ? 1u : 0u;
    run_table(clocks_on_table);
    if (out_fmt == VID_FMT_MJPEG) jpeg_configure(mode.w, mode.h);
    if (vid_dbg_mode == PIPE_TWO) XREG(0xF007) |= 0x83u;
    else if (vid_dbg_mode == PIPE_ONE || vid_dbg_mode == PIPE_NV12) XREG(0xF007) |= 0x03u;
    if (in_encoding == IN_YUV420) {                /* 4:2:0 input: line buffer for its chroma (stock's values) */
        XREG(0xF007) |= 0x10u;
        XREG(0xF006) |= 0x04u;
        for (uint8_t i = 0u; i < sizeof(yuv420); i++) XREG(0xD240u + i) = yuv420[i];
    }
    wait_ms(50u);                           /* an input and an output frame */
    if (fps < 30u) wait_ms(20u);
    XREG(0xF620) |= 0x01u;
    for (vid_dbg_latch = 0u; vid_dbg_latch < 20u; vid_dbg_latch++) {
        if (!(XREG(0xF620) & 0x01u)) break;
        wait_ms(1u);
    }
    if (XREG(0xF620) & 0x01u) vid_dbg_latch = 0xFFFFu;
    XREG(0xF04C) |= 0x01u;
    buffer_run(base, 0u);
    sdram_start();
    if (sdram_dbg_cal.tap == 0xFFu) sdram_train();
    sdram_tap_load(sdram_dbg_cal.tap);
    XREG(0xF500) |= 0x01u;
    if (buffered) buffer_run(base, 1u);
    wait_ms(40u);                           /* black until the buffer holds a picture */
    video_blank(0u);
}

static uint8_t full_scale(uint8_t v, uint8_t k) {
    uint16_t r = ((uint16_t)v * k) >> 7;
    return (r > 255u) ? 255u : (uint8_t)r;
}

/* RGB24 straight from the input, bit for bit: only without scaling, for a full range source (a limited one
 * would come out as 16..235) and with nothing for the picture controls and the pattern generator to do */
static uint8_t rgb_exact(void) {
    return (out_fmt == VID_FMT_RGB24 && vid_dbg_mode == PIPE_DIRECT && in_encoding == IN_RGB && in_rgb_full
            && !video_pattern_code()
            && !pic_brightness && pic_contrast == 128u && pic_saturation == 128u && !pic_hue) ? 1u : 0u;
}

/* 0xF130: 1:0 input encoding, 4 = BT.709 instead of BT.601 for RGB (as the MS2130 driver, BT.601).
 * 0xF131: 4 = full-range RGB in, limited-range YCbCr out. Measured with exact patches. */
static void input_format(void) {
    uint8_t exact = rgb_exact();
    XREG(0xFC8E) = exact ? 0x11u : 0u;
    XREG(0xFC8F) = exact ? 0x11u : 0u;
    if (out_fmt == VID_FMT_RGB24) mod8(0xF136u, 0x0Cu, exact ? 0x0Cu : 0x08u);
    if (exact) {
        mod8(0xF130u, 0x13u, 0x11u);
        XREG(0xF131) &= (uint8_t)~0x30u;
        return;
    }
    mod8(0xF131u, 0x20u, (in_encoding == IN_YUV420) ? 0x20u : 0u);
    mod8(0xF130u, 0x13u, in_encoding);
    mod8(0xF131u, 0x10u, (in_encoding == IN_RGB && in_rgb_full) ? 0x10u : 0u);
    /* The full-range conversion rounds down (white came out as 233 to 234): one step of contrast
     * brings it to 235 */
    if (out_fmt != VID_FMT_RGB24) {
        XREG(0xFC90) = pic_brightness;
        XREG(0xFC91) = (in_encoding == IN_RGB && in_rgb_full && pic_contrast != 0xFFu) ? pic_contrast + 1u : pic_contrast;
        XREG(0xFC92) = pic_saturation;
        return;
    }
    /* RGB24 comes out of the converter as 16..235 (with stock too). These controls work on the
     * YCbCr before it and scale around 0: x 149 / 128 and - 18 make it 0..255. */
    {
        int16_t b = (int16_t)(int8_t)pic_brightness - 18;
        XREG(0xFC90) = (b < -128) ? 0x80u : (uint8_t)b;
        XREG(0xFC91) = full_scale(pic_contrast, 149u);
        XREG(0xFC92) = full_scale(pic_saturation, 151u);
    }
}

static const __code regop_t video_init_table[] = {
    REG_WR (0xF151, 0xFF),
    REG_WR (0xF150, 0x40),
    REG_SET(0xF005, 0x20),
    REG_SET(0xF00E, 0x3F),
    REG_SET(0xF131, 0x08),
    REG_SET(0xF135, 0x08),
    REG_END
};

void video_init(void) {
    run_table(video_init_table);
    (void)video_receiver_clock();       /* the training needs it running */
    sdram_start();
    sdram_train();
    sdram_tap_load(sdram_dbg_cal.tap);
    run_table(frame_buffer_table);
    XREG(0xF056) |= 0x01u;
    run_table(processing_table);
    XREG(0xFCB9) |= 0x01u;
    video_set_bcsh(0, 0x80u, 0x80u, 0);
    pipeline_stop();
}

static void packetizer_setup(void) {
    XREG16(REG_PKT_EVT_BASE_L) = DWC3_DMA_EVT_BUF;
    XREG16(REG_VID_PKT_BASE_L) = DWC3_DMA_VID_BUF0;
    XREG16(REG_VID_PKT_TOTAL_L) = uvc_max_payload() << 1;
    XREG16(REG_VID_PKT_HALF_L) = uvc_max_payload();
    XREG16(REG_VID_PKT_TRB_L) = DWC3_DMA_BULK_TRB;
    /* The packetizer keeps its place in the two halves over a stop, while the USB ring starts at
     * the first one: every other stream stalled. Held in reset while it runs, it starts over. */
    XREG(REG_VID_PKT_CTRL) = VID_PKT_RUN;
    XREG(REG_VID_PKT_MODE) = 0x80u;
    wait_ms(vid_dbg_flush_ms);
    XREG(REG_VID_PKT_MODE) = 0u;
    XREG(REG_VID_PKT_CTRL) = VID_PKT_STOP;
    uvc_put_header(DWC3_DMA_VID_BUF0, UVC_HDR_EOH | UVC_HDR_STAMPS);
    uvc_put_header(DWC3_DMA_VID_BUF1, UVC_HDR_EOH | UVC_HDR_STAMPS);
}

/* The packetizer has to run before the output starts: the timing generator stops for good when
 * nothing takes its first lines. */
uint8_t video_stream_start(uint16_t width, uint16_t height, uint32_t frame_interval_100ns, uint8_t fmt) {
    uint8_t i, fps;
    for (i = 0u; i < VMODES - 1u; i++) {
        if (vmodes[i].w == width && vmodes[i].h == height) break;
    }
    mode_load(i);
    fps = frame_interval_100ns ? (uint8_t)((10000000uL + (frame_interval_100ns >> 1)) / frame_interval_100ns) : 60u;
    /* As stock: YUY2 at 3840x2160 and 30 fps is 498 MB/s, more than USB 3.0 carries (395 measured) */
    if (fmt == VID_FMT_YUY2 && width == 3840u && fps == 30u) fps = 25u;
    out_fmt = fmt;
    vid_dbg_starts++;
    video_streaming = 1u;

    pipeline_stop();
    packetizer_setup();
    dwc3_ep_bulk_in_prepare_hw_ring();
    XREG(REG_VID_PKT_CTRL) = VID_PKT_RUN;
    dwc3_ep_bulk_in_kick_hw_ring();
    if (vid_dbg_opts & 0x04u) return 1u;
    if (!hdmirx_get_input_size(&width, &height)) {
        width = mode.w;
        height = mode.h;
    }
    src_w = in_full_w = width;
    src_h = in_full_h = height;
    /* Interlaced: see video_calc_geometry() in video_timing.c. A copy, because a function for these lines took 50 B more
     * on the MS2131 */
    if (hdmirx_is_interlaced()) {
        in_full_h <<= 1;
        if (in_full_w >= 1440u && in_full_h <= 576u) in_full_w = 720u;
    }
    aspect_size();
    disp_w = want_w;
    disp_h = want_h;
    usb_hid_drain();
    /* NV12 comes out at the input's rate at most. Read 4 times as fast as it is written (240 fps from
     * 60 Hz) it tore, twice was clean */
    if (fmt == VID_FMT_NV12) {
        width = input_rate();
        if (width && fps > width / 40u) fps = (uint8_t)((width + 25u) / 50u);
    }
    pipeline_configure(mode.w, mode.h, fps);
    input_format();                         /* depends on the path */
    usb_hid_drain();
    timing_configure(fps);
    usb_hid_drain();
    pipeline_start(fps);
    return 1u;
}

void video_stream_stop(void) {
    if (video_streaming) {
        video_streaming = 0u;
        XREG(REG_VID_PKT_CTRL) = VID_PKT_STOP;
        jpeg_put(0xFE03, 0u);          /* encoder off */
        jpeg_put(0xFE20, 0x02u);
        pipeline_stop();
    }
    dwc3_ep_bulk_in_stop();
}

/* The picture controls have stock's ranges in the same registers as the MS2130 */
void video_set_bcsh(int8_t brightness, uint8_t contrast, uint8_t saturation, int8_t hue) {
    pic_brightness = (uint8_t)brightness;
    pic_contrast = contrast;
    pic_saturation = saturation;
    pic_hue = (uint8_t)hue;
    input_format();
    XREG(0xFC93) = (uint8_t)hue;
}

void video_set_input_colorspace(uint8_t cs, uint8_t rgb_full_range) {
    in_rgb_full = rgb_full_range;
    in_encoding = (cs == HDMI_CS_YCBCR422) ? IN_YUV422 : (cs == HDMI_CS_YCBCR444) ? IN_YUV444
                  : (cs == HDMI_CS_RGB) ? IN_RGB : IN_YUV420;
    input_format();
}

uint8_t video_check_input(uint16_t out_w, uint16_t out_h, uint32_t frame_interval_100ns, uint8_t fmt) {
    uint16_t w, h;
    (void)out_w; (void)out_h; (void)frame_interval_100ns; (void)fmt;
    if (!hdmirx_is_locked()) in_state = VID_IN_NO_SIGNAL;
    else in_state = hdmirx_get_input_size(&w, &h) ? VID_IN_LIVE : VID_IN_OOR_SIZE;
    return in_state;
}

uint8_t  video_is_live(void)         { return video_streaming; }
uint8_t  video_get_input_state(void) { return hdmirx_is_locked() ? in_state : VID_IN_NO_SIGNAL; }
uint16_t video_get_mem_w(void)       { return mem_w - h_extra; }
uint16_t video_get_htot(void)        { return cur_htot; }
uint16_t video_get_vtot(void)        { return cur_vtot; }
void     video_set_pillarbox(uint8_t enabled) { aspect_on = enabled; }
/* 1 = the running stream has to start again to show the picture as set now */
uint8_t  video_aspect_changed(void) {
    static __xdata uint16_t w, h;
    if (!video_streaming) return 0u;
    w = want_w;
    h = want_h;
    aspect_size();
    return (w != want_w || h != want_h) ? 1u : 0u;
}
