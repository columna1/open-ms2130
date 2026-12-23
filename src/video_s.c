/* SPDX-License-Identifier: MIT */
#include "ms2130_regs.h"
#include "video.h"
#include "dwc3.h"
#include "hdmirx.h"
#include "usb_hid.h"

/*
 * MS2130S video path, in the register order of the stock firmware (docs/MS2130S.md):
 * HDMI input -> pre-scaler (0xF60x) -> frame buffer (0xF58x, SDRAM) -> scaler (0xF62x)
 * -> output timing (0xF638..0xF65D) -> packetizer (0xF72x) -> DWC3 SRAM -> EP 0x83.
 * MJPEG goes through the encoder at 0xFE00 between the output timing and the packetizer.
 * Replaces video.c, whose clock, scaler and timing registers the S does not have.
 */
/* Clock generator channel n at 0xD100 + n * 0x40. 1 = USB, 2 = SDRAM, 3 = output pixel clock
 * (and the receiver's reference until a stream starts). Rates in kHz. */
#define CLK_SDRAM     2u
#define CLK_PIXEL     3u
#define SDRAM_RATE    200000uL

/* Debug / tuning, see docs/DEVELOPMENT.md */
__xdata uint8_t  vid_dbg_opts = 0u;        /* b2 leave the pipeline off (packetizer only) */
__xdata uint8_t  vid_dbg_flush_ms = 40u;   /* packetizer flush at a stream start, nominal ms */
__xdata uint8_t  vid_dbg_clk2 = 0u;        /* 0xD196 / 0xD1D6 after setup */
__xdata uint8_t  vid_dbg_clk3 = 0u;
__xdata uint8_t  vid_dbg_mode = 0u;        /* 2 = buffered, 1 = input slower than the output */
__xdata uint8_t  vid_dbg_starts = 0u;
__xdata uint16_t vid_dbg_latch = 0u;       /* ms until 0xF620 cleared at the last start, 0xFFFF = never */
__xdata uint16_t vid_dbg_src_rate = 0u;    /* input frame rate x 100 */
__xdata uint8_t  sdram_dbg_tap = 0xFFu;    /* chosen read phase, 0xFF = none passed */
__xdata uint8_t  sdram_dbg_win = 0u;       /* length of the passing run around it */
__xdata uint8_t  sdram_dbg_pass[4];

static __xdata uint8_t  video_streaming = 0u;
static __xdata uint8_t  in_state = VID_IN_NO_SIGNAL;
static __xdata uint8_t  fit_policy = 1u;
static __xdata uint8_t  in_encoding = 0u;
static __xdata uint8_t  pic_contrast = 128u;
static __xdata uint8_t  h_extra = 0u;          /* columns stored beyond the output width */
static __xdata uint8_t  in_rgb_full = 1u;
static __xdata uint16_t cur_htot = 0u, cur_vtot = 0u;
static __xdata uint16_t src_w, src_h, mem_w, mem_h;

/* Output timing per frame size: htot, vtot, h margin (sync + back porch), v margin, hsync, vsync */
typedef struct { uint16_t w, h, ht, vt, hm; uint8_t vm, hs, vs; } vmode_t;
static const __code vmode_t vmodes[] = {
    {1920u, 1080u, 2200u, 1125u,  96u, 20u,  44u, 5u}, {1600u, 1200u, 2160u, 1250u, 248u, 20u, 192u, 3u},
    {1360u,  768u, 1792u,  795u, 184u, 13u, 112u, 6u}, {1280u, 1024u, 1688u, 1066u, 180u, 20u, 112u, 3u},
    {1280u,  960u, 1712u,  994u, 176u, 16u, 136u, 3u}, {1280u,  720u, 1650u,  750u, 130u, 15u,  40u, 5u},
    {1024u,  768u, 1344u,  806u, 148u, 18u, 136u, 6u}, { 800u,  600u, 1056u,  628u, 108u, 14u, 128u, 4u},
    { 720u,  576u,  864u,  625u,  64u, 24u,  64u, 5u}, { 720u,  480u,  858u,  525u,  60u, 20u,  62u, 6u},
    { 640u,  480u,  800u,  525u,  64u, 20u,  96u, 2u}
};
#define VMODES ((uint8_t)(sizeof(vmodes) / sizeof(vmodes[0])))

static void set8(uint16_t a, uint8_t m) { XREG(a) |= m; }
static void clr8(uint16_t a, uint8_t m) { XREG(a) &= (uint8_t)~m; }
static void mod8(uint16_t a, uint8_t m, uint8_t v) { XREG(a) = (uint8_t)((XREG(a) & (uint8_t)~m) | v); }
static void put16(uint16_t a, uint16_t v) {
    XREG(a) = (uint8_t)v;
    XREG(a + 1u) = (uint8_t)(v >> 8);
}

static void wait_ms(uint8_t ms) {
    while (ms--) {
        for (uint16_t i = 0u; i < 2000u; i++) {
            /* a USB event that waits a millisecond can cost an audio packet */
            if ((uint8_t)i == 0u) usb_hid_drain();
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

/* --- SDRAM --- */

static void sdram_tap_load(uint8_t tap) {
    mod8(0xF5C1u, 0x1Fu, tap);
    set8(0xF5CFu, 0x80u);
    clr8(0xF5CFu, 0x80u);
}

static void sdram_start(void) {
    vid_dbg_clk2 = clock_set(CLK_SDRAM, SDRAM_RATE);
    clr8(0xF015u, 0x01u);
    XREG(0xF014) = 0x33u;
    set8(0xF003u, 0x40u);
    set8(0xF00Bu, 0x40u);
    XREG(0xF014) = 0x23u;
    clr8(0xF5EAu, 0x06u);
    XREG(0xF5E5) = 0x51u;
    clr8(0xF508u, 0x70u);
    set8(0xF507u, 0x04u);
    mod8(0xF513u, 0x3Fu, 0x30u);
    mod8(0xF510u, 0x07u, 0x01u);
    set8(0xF510u, 0x08u);
    clr8(0xF514u, 0x02u);
    set8(0xF5EDu, 0x01u);
    wait_ms(2u);
    clr8(0xF5CFu, 0x20u);
}

/* Bit 0 of 0xF5C0 starts a test and reads 1 after it when the phase works. Every phase fails
 * while the pixel clock (channel 3) is stopped.
 * Pick the middle of the longest run of passing read phases (31 wraps to 0) */
static void sdram_train(void) {
    uint8_t tap, i, n, best = 0u, start = 0u;
    for (i = 0u; i < 4u; i++) sdram_dbg_pass[i] = 0u;
    for (tap = 0u; tap < 32u; tap++) {
        sdram_tap_load(tap);
        set8(0xF5C0u, 0x01u);
        wait_ms(10u);
        if (XREG(0xF5C0) & 0x01u) sdram_dbg_pass[tap >> 3] |= (uint8_t)(1u << (tap & 7u));
    }
    for (tap = 0u; tap < 32u; tap++) {
        for (n = 0u; n < 32u; n++) {
            i = (tap + n) & 0x1Fu;
            if (!(sdram_dbg_pass[i >> 3] & (uint8_t)(1u << (i & 7u)))) break;
        }
        if (n > best) {
            best = n;
            start = tap;
        }
    }
    sdram_dbg_win = best;
    sdram_dbg_tap = best ? (uint8_t)((start + (best >> 1)) & 0x1Fu) : 0xFFu;
}

/* --- Pipeline --- */

/* Two whole 1M-word halves of the 16 MiB; stock's power-on layout */
static void frame_buffer_init(void) {
    static const __code uint8_t v[6] = { 0xFFu, 0xFFu, 0x0Fu, 0xFFu, 0xFFu, 0x1Fu };
    uint8_t i;
    XREG(0xF583) = 0x0Du;
    XREG(0xF58C) = 0x25u;
    for (i = 0u; i < 6u; i++) {
        XREG(0xF584u + i) = v[i];
        XREG(0xF591u + i) = (i == 5u) ? 0x10u : 0u;
    }
    XREG(0xF5A5) = 0x00u; XREG(0xF5A6) = 0x00u; XREG(0xF5A7) = 0x18u;
    XREG(0xF5A8) = 0xFFu; XREG(0xF5A9) = 0xFFu; XREG(0xF5AA) = 0x1Fu;
}

static void processing_init(void) {
    set8(0xF632u, 0x80u);          /* scaler takes sizes, not steps */
    set8(0xF633u, 0x80u);
    mod8(0xF636u, 0x06u, 0x02u);
    XREG(0xFC84) = 0x7Au;
    clr8(0xFC8Eu, 0x11u);
    clr8(0xFC8Fu, 0x11u);
    clr8(0xFCBAu, 0x1Fu);
}

/* Stock 0xAD93: stop input and output, then reset the video blocks */
static void pipeline_stop(void) {
    set8(0xFCB9u, 0x01u);
    XREG(0xF007) &= 0x0Cu;
    clr8(0xF04Cu, 0x07u);
    set8(0xF050u, 0x01u);
    clr8(0xF06Cu, 0x01u);
    set8(0xF06Cu, 0x06u);
    set8(0xF06Du, 0x20u);
    clr8(0xF06Eu, 0x07u);
    clr8(0xF06Fu, 0x0Fu);
    clr8(0xF008u, 0x04u);
    clr8(0xF065u, 0x01u);
    clr8(0xF136u, 0x0Cu);
    clr8(0xF660u, 0x01u);
    /* The SDRAM is powered down as well: without its restart no frame reached the output */
    XREG(0xF014) = 0x32u;
    set8(0xF015u, 0x01u);
    wait_ms(1u);
    set8(0xF5CFu, 0x20u);
    clr8(0xF5EDu, 0x01u);
    XREG(0xF00B) &= 0x07u;
    XREG(0xF003) &= 0x07u;
    XREG(0xF00C) &= 0x80u;
    XREG(0xF004) &= 0x80u;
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

/* Stock 0x8E9F / 0x8F0C: frame buffer mode, both scalers and the buffer pitch */
static void pipeline_configure(uint16_t out_w, uint16_t out_h, uint8_t fps) {
    static __xdata uint32_t last;
    uint8_t q;

    clr8(0xF861u, 0x01u);
    clr8(0xF86Bu, 0x80u);
    clr8(0xFE81u, 0x01u);
    clr8(0xFE8Bu, 0x80u);
    XREG(0xF5BF) = 0u;
    frame_buffer_init();
    vid_dbg_src_rate = input_rate();
    if ((uint16_t)(vid_dbg_src_rate + 90u) >= (uint16_t)fps * 100u) {
        vid_dbg_mode = 2u;
        clr8(0xF581u, 0x08u);
        clr8(0xF58Bu, 0x20u);
        XREG(0xF5A4) = 0x12u;
        XREG(0xF119) = 0u;
        XREG(0xF5B5) = 0x80u;
        XREG(0xF5B6) = 0xF0u;
    } else {
        vid_dbg_mode = 1u;
        set8(0xF581u, 0x08u);
        set8(0xF58Bu, 0x20u);
        XREG(0xF5A4) = 0u;
    }
    set8(0xF581u, 0x20u);
    set8(0xF007u, 0x01u);
    processing_init();

    /* Above 65 Hz the input is stored at half width, unless the output is identical */
    if (vid_dbg_src_rate >= 6500u && src_h >= 720u && out_w >= 1280u
        && !(src_w == out_w && src_h == out_h && fps > 60u)) {
        clr8(0xF06Cu, 0x02u);
        set8(0xF007u, 0x20u);
        src_w >>= 1;
    }
    mem_w = min16(min16(src_w, out_w), 1920u);
    mem_h = min16(min16(src_h, out_h), 1080u);
    h_extra = (src_w >= mem_w + H_EXTRA) ? H_EXTRA : 0u;
    mem_w += h_extra;

    put16(0xF610u, src_w);
    put16(0xF612u, src_h);
    put16(0xF614u, mem_w);
    put16(0xF616u, mem_h);
    mod8(0xF618u, 0x07u, 0x01u);
    clr8(0xF06Fu, 0x07u);
    set8(0xF11Bu, 0x01u);
    put16(0xF11Cu, mem_w);
    q = (uint8_t)((src_w - 1u) / mem_w);
    mod8(0xF604u, 0x3Cu, !q ? 0x04u : (q < 2u) ? 0x08u : (q < 4u) ? 0x10u : (q < 8u) ? 0x20u : 0x30u);
    q = (uint8_t)((src_h - 1u) / mem_h);
    mod8(0xF605u, 0xF0u, !q ? 0x30u : (q < 4u) ? 0u : 0x40u);
    mod8(0xF606u, 0xFCu, (q < 4u) ? 0u : (q < 8u) ? 0x08u : 0x10u);
    /* Bits 0 and 1 (as left by reset and by stock) make the step in / (stored - 1): the picture
     * ended one column and one line early, with a dark last line. 1:1 needs them set. */
    mod8(0xF607u, 0x03u, ((src_w > mem_w) ? 0u : 0x01u) | ((src_h > mem_h) ? 0u : 0x02u));
    mod8(0xF636u, 0x78u, 0x10u);
    mod8(0xF637u, 0x07u, 0x01u);

    put16(0xF622u, mem_w);
    put16(0xF624u, out_w + h_extra);
    put16(0xF626u, mem_h);
    put16(0xF628u, out_h);
    /* Taken off the stored size for the step of an enlargement: with 0 the last column or line
     * was blended with nothing and came out at half brightness. */
    mod8(0xF634u, 0x07u, (mem_h < out_h) ? 1u : 0u);
    mod8(0xF635u, 0x07u, (mem_w < out_w) ? 1u : 0u);
    mod8(0xF632u, 0x02u, (mem_w == out_w + h_extra) ? 0x02u : 0u);
    mod8(0xF633u, 0x02u, (mem_h == out_h) ? 0x02u : 0u);

    clr8(0xF582u, 0x40u);
    if (vid_dbg_mode == 2u || vid_dbg_src_rate > (uint16_t)fps * 100u) {
        set8(0xF58Eu, 0x22u);
        set8(0xF582u, 0x80u);
    } else {
        clr8(0xF58Eu, 0x22u);
        clr8(0xF582u, 0x80u);
    }
    put16(0xF597u, (mem_w + 1u) >> 1);
    put16(0xF599u, (mem_w + 1u) >> 1);
    if (vid_dbg_mode == 2u) {
        XREG(0xF5BE) = (uint8_t)((mem_w + 15u) >> 4);
        last = (((uint32_t)mem_w * mem_h) >> 1) - 1uL;
        XREG(0xF584) = (uint8_t)last;
        XREG(0xF585) = (uint8_t)(last >> 8);
        XREG(0xF586) = (uint8_t)(last >> 16) & 0x1Fu;
    }
    set8(0xF581u, 0x01u);
    set8(0xF58Bu, 0x80u);
    set8(0xF600u, 0x01u);
    set8(0xF620u, 0x01u);
}

/* --- MJPEG encoder ---
 * The MS2130's block at 0xFE00 instead of 0xF800, with eight engines that take turns, one
 * 16x8 MCU each. Every MCU starts with a restart marker (DRI = 1). The registers are
 * write-only: reads return whatever was on the bus. */

/* The same IJG quality 75 tables as video.c, zig-zag, luma then chroma */
static const __code uint8_t jpeg_qtab_q75[128] = {
    /* Luma (K.1 * 0.50, zig-zag order) */
    0x08, 0x06, 0x06, 0x07, 0x06, 0x05, 0x08, 0x07, 0x07, 0x07, 0x09, 0x09, 0x08, 0x0A, 0x0C, 0x14,
    0x0D, 0x0C, 0x0B, 0x0B, 0x0C, 0x19, 0x12, 0x13, 0x0F, 0x14, 0x1D, 0x1A, 0x1F, 0x1E, 0x1D, 0x1A,
    0x1C, 0x1C, 0x20, 0x24, 0x2E, 0x27, 0x20, 0x22, 0x2C, 0x23, 0x1C, 0x1C, 0x28, 0x37, 0x29, 0x2C,
    0x30, 0x31, 0x34, 0x34, 0x34, 0x1F, 0x27, 0x39, 0x3D, 0x38, 0x32, 0x3C, 0x2E, 0x33, 0x34, 0x32,
    /* Chroma (K.2 * 0.50, zig-zag order; hardware inserts DQT table ID 0x01 automatically) */
    0x09, 0x09, 0x09, 0x0C, 0x0B, 0x0C, 0x18, 0x0D, 0x0D, 0x18, 0x32, 0x21, 0x1C, 0x21, 0x32, 0x32,
    0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
    0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
    0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32
};

#define JPEG_ENGINES 8u

/* The encoder takes a write with its pixel clock, down to 4 MHz at 640x480 and 10 fps. Back to
 * back, writes got lost below about 30 fps: the SOF0 width lost its high byte (640 became 128).
 * The loop is more than ten times as long as the gap that failed. */
static void jpeg_put(uint16_t reg, uint8_t v) {
    uint8_t n;
    XREG(reg) = v;
    for (n = 40u; n; n--) { __asm nop __endasm; }
}

/* Once per start, before the pipeline runs: done again on a running bridge, as stock does,
 * the SOF0 marker had a height or width of 0. */
static void jpeg_configure(uint16_t w, uint16_t h) {
    uint16_t reg = 0xFE04u, count;
    uint16_t rows = h >> 3;
    uint8_t cols = (uint8_t)(w >> 4);
    uint8_t rem = cols & 7u, i;

    jpeg_put(0xFE20, 0x02u);
    jpeg_put(0xFE20, 0u);
    jpeg_put(0xFE20, 0x01u);                 /* 7:6 = 0: eight engines */
    for (i = 0u; i < 4u; i++) jpeg_put(0xFE00u + i, 0u);
    cols >>= 3;
    for (i = 0u; i < JPEG_ENGINES; i++) {
        count = rows * (uint8_t)(cols + (i < rem ? 1u : 0u)) - 1u;
        jpeg_put(reg, (uint8_t)(h >> 8));
        jpeg_put(reg + 1u, (uint8_t)h);
        jpeg_put(reg + 2u, 0x01u);
        jpeg_put(reg + 3u, 0xE6u);           /* the MS2130's 0xE2 + restart markers */
        jpeg_put(reg + 4u, 0u);
        jpeg_put(reg + 5u, 0u);
        jpeg_put(reg + 6u, (uint8_t)(count >> 8));
        jpeg_put(reg + 7u, (uint8_t)count);
        reg = i ? reg + 8u : 0xFE30u;
        usb_hid_drain();
    }
    jpeg_put(0xFE0C, (uint8_t)(w >> 8));
    jpeg_put(0xFE0D, (uint8_t)w);
    for (i = 0u; i < 18u; i++) {
        static const __code uint8_t comp[18] = {  /* 4:2:2 */
            0, 0, 0, 0, 0x21, 0x10, 0, 0, 0x11, 0x07, 0, 0, 0x11, 0x07, 0, 0, 0, 1
        };
        jpeg_put(0xFE0Eu + i, comp[i]);
    }
    jpeg_put(0xFE26, 0u);
    for (i = 0u; i < 128u; i++) {
        jpeg_put(0xFE27, jpeg_qtab_q75[i]);
        if ((i & 15u) == 0u) usb_hid_drain();
    }
    jpeg_put(0xFE21u, (uint8_t)w);        /* low byte first here */
    jpeg_put(0xFE22u, (uint8_t)(w >> 8));
    jpeg_put(0xFE23u, (uint8_t)h);
    jpeg_put(0xFE24u, (uint8_t)(h >> 8));
    for (i = 0u; i < 3u; i++) jpeg_put(0xFE00u + i, 0u);
    jpeg_put(0xFE03, 0x01u);
}

static void timing_configure(const __code vmode_t *m, uint8_t fps, uint8_t is_mjpeg) {
    static __xdata uint16_t t[8];
    static __xdata uint32_t rate;
    uint8_t i;
    cur_htot = m->ht;
    cur_vtot = m->vt;
    /* With 0xF007 bit 7 the output waits for the input and follows it frame by frame, if its own
     * clock is fast enough. At 0.05 % some sizes ran free and 1280x960 dropped one frame in 6
     * (1280x720 one in 44); 0.5 % was still not enough, 1 % and 2 % were for every size.
     * At other rates there is nothing to follow, and the margin would change the frame rate. */
    rate = (uint32_t)m->ht * m->vt * fps / 1000uL;
    rate += 1uL + (rate >> ((vid_dbg_mode == 2u
                             && vid_dbg_src_rate <= (uint16_t)fps * 101u) ? 6 : 11));
    vid_dbg_clk3 = clock_set(CLK_PIXEL, rate);
    t[0] = m->ht;
    t[1] = m->vt;
    t[2] = m->hs;
    t[3] = m->vs;
    t[4] = m->hm;
    t[5] = m->hm + m->w;
    t[6] = m->vm;
    t[7] = m->vm + m->h;
    for (i = 0u; i < 8u; i++) put16(0xF638u + ((uint16_t)i << 1), t[i]);
    for (i = 4u; i < 8u; i++) put16(0xF640u + ((uint16_t)i << 1), t[i]);
    if (h_extra) {                 /* only the picture window, not the frame's at 0xF648 */
        put16(0xF640u, t[4] - H_EXTRA_LEFT);
        put16(0xF642u, t[5] + (H_EXTRA - H_EXTRA_LEFT));
    }
    put16(0xF65Au, t[7]);
    put16(0xF65Cu, t[1] - t[7]);
    mod8(0xF04Cu, 0x02u, is_mjpeg ? 0x02u : 0u);
    clr8(0xFC80u, 0x01u);          /* no sharpening (stock turns it on): 1:1 is pixel-exact */
    clr8(0xFC85u, 0x02u);
}

/* Stock 0xAB86 */
static void pipeline_start(const __code vmode_t *m, uint8_t fps, uint8_t is_mjpeg) {
    set8(0xF003u, 0xFCu);
    set8(0xF004u, 0x6Fu);
    set8(0xF00Bu, 0xFCu);
    set8(0xF00Cu, 0x7Bu);
    clr8(0xF050u, 0x01u);
    if (is_mjpeg) jpeg_configure(m->w, m->h);
    set8(0xF007u, (vid_dbg_mode == 2u) ? 0x83u : 0x03u);
    wait_ms(50u);                           /* an input and an output frame */
    if (fps < 30u) wait_ms(20u);
    set8(0xF620u, 0x01u);
    for (vid_dbg_latch = 0u; vid_dbg_latch < 20u; vid_dbg_latch++) {
        if (!(XREG(0xF620) & 0x01u)) break;
        wait_ms(1u);
    }
    if (XREG(0xF620) & 0x01u) vid_dbg_latch = 0xFFFFu;
    set8(0xF04Cu, 0x01u);
    clr8(0xF581u, 0x01u);
    clr8(0xF58Bu, 0x80u);
    sdram_start();
    if (sdram_dbg_tap == 0xFFu) sdram_train();
    sdram_tap_load(sdram_dbg_tap & 0x1Fu);
    set8(0xF500u, 0x01u);
    set8(0xF581u, 0x01u);
    set8(0xF58Bu, 0x80u);
    wait_ms(40u);                           /* black until the buffer holds a picture */
    clr8(0xFCB9u, 0x01u);
}

/* 0xF130: 1:0 input encoding, 4 = BT.709 instead of BT.601 for RGB (as the MS2130 driver, BT.601).
 * 0xF131: 4 = full-range RGB in, limited-range YCbCr out. Measured with exact patches. */
static void input_format(void) {
    mod8(0xF130u, 0x13u, in_encoding);
    mod8(0xF131u, 0x10u, (!in_encoding && in_rgb_full) ? 0x10u : 0u);
    /* The full-range conversion rounds down (white came out as 233 to 234): one step of contrast
     * brings it to 235 */
    XREG(0xFC91) = (!in_encoding && in_rgb_full && pic_contrast != 0xFFu) ? pic_contrast + 1u : pic_contrast;
}

void video_init(void) {
    XREG(0xF151) = 0xFFu;
    XREG(0xF150) = 0x40u;
    set8(0xF005u, 0x20u);
    set8(0xF00Eu, 0x3Fu);
    set8(0xF131u, 0x08u);
    set8(0xF135u, 0x08u);
    clock_set(CLK_PIXEL, 160000uL);     /* the training needs it; hdmirx_init() sets its own rate */
    sdram_start();
    sdram_train();
    sdram_tap_load(sdram_dbg_tap & 0x1Fu);
    frame_buffer_init();
    set8(0xF056u, 0x01u);
    processing_init();
    set8(0xFCB9u, 0x01u);
    video_set_bcsh(0, 0x80u, 0x80u, 0);
    pipeline_stop();
}

static void packetizer_setup(void) {
    uint8_t half = usb_hid_is_superspeed() ? (uint8_t)(DWC3_DMA_VID_BUF1 >> 8) : 0x3Cu;
    XREG(REG_PKT_EVT_BASE_L) = (uint8_t)(DWC3_DMA_EVT_BUF & 0xFFu);
    XREG(REG_PKT_EVT_BASE_H) = (uint8_t)(DWC3_DMA_EVT_BUF >> 8);
    put16(REG_VID_PKT_BASE_L, DWC3_DMA_VID_BUF0);
    put16(REG_VID_PKT_TOTAL_L, (uint16_t)half << 9);
    put16(REG_VID_PKT_HALF_L, (uint16_t)half << 8);
    put16(REG_VID_PKT_TRB_L, DWC3_DMA_BULK_TRB);
    /* The packetizer keeps its place in the two halves over a stop, while the USB ring starts at
     * the first one: every other stream stalled. Held in reset while it runs, it starts over. */
    XREG(REG_VID_PKT_CTRL) = VID_PKT_RUN;
    XREG(REG_VID_PKT_MODE) = 0x80u;
    wait_ms(vid_dbg_flush_ms);
    XREG(REG_VID_PKT_MODE) = 0u;
    XREG(REG_VID_PKT_CTRL) = VID_PKT_STOP;
    dwc3_mem_write32(DWC3_DMA_VID_BUF0, 0x00008C0CuL);
    dwc3_mem_write32(DWC3_DMA_VID_BUF1, 0x00008C0CuL);
    for (uint8_t i = 4u; i < 12u; i += 4u) {
        dwc3_mem_write32(DWC3_DMA_VID_BUF0 + i, 0uL);
        dwc3_mem_write32(DWC3_DMA_VID_BUF1 + i, 0uL);
    }
}

/* The packetizer has to run before the output starts: the timing generator stops for good when
 * nothing takes its first lines. */
uint8_t video_stream_start(uint16_t width, uint16_t height, uint32_t frame_interval_100ns, uint8_t is_mjpeg) {
    uint8_t i, fps;
    for (i = 0u; i < VMODES - 1u; i++) {
        if (vmodes[i].w == width && vmodes[i].h == height) break;
    }
    fps = frame_interval_100ns ? (uint8_t)((10000000uL + (frame_interval_100ns >> 1)) / frame_interval_100ns) : 60u;
    vid_dbg_starts++;
    video_streaming = 1u;

    pipeline_stop();
    packetizer_setup();
    dwc3_ep_bulk_in_prepare_hw_ring();
    XREG(REG_VID_PKT_CTRL) = VID_PKT_RUN;
    dwc3_ep_bulk_in_kick_hw_ring(0u);
    if (vid_dbg_opts & 0x04u) return 1u;
    if (!hdmirx_get_input_size(&width, &height)) {
        width = vmodes[i].w;
        height = vmodes[i].h;
    }
    src_w = width;
    src_h = height;
    usb_hid_drain();
    input_format();
    pipeline_configure(vmodes[i].w, vmodes[i].h, fps);
    usb_hid_drain();
    timing_configure(&vmodes[i], fps, is_mjpeg);
    usb_hid_drain();
    pipeline_start(&vmodes[i], fps, is_mjpeg);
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
    XREG(0xFC90) = (uint8_t)brightness;
    pic_contrast = contrast;
    input_format();
    XREG(0xFC92) = saturation;
    XREG(0xFC93) = (uint8_t)hue;
}

void video_set_input_colorspace(uint8_t cs, uint8_t rgb_full_range) {
    in_rgb_full = rgb_full_range;
    in_encoding = (cs == HDMI_CS_YCBCR422) ? 2u : (cs == HDMI_CS_YCBCR444) ? 1u : (cs == HDMI_CS_RGB) ? 0u : 3u;
    input_format();
}

uint8_t video_check_input(uint16_t out_w, uint16_t out_h, uint32_t frame_interval_100ns, uint8_t is_mjpeg) {
    uint16_t w, h;
    (void)out_w; (void)out_h; (void)frame_interval_100ns; (void)is_mjpeg;
    if (!hdmirx_is_locked()) in_state = VID_IN_NO_SIGNAL;
    else in_state = hdmirx_get_input_size(&w, &h) ? VID_IN_LIVE : VID_IN_OOR_SIZE;
    return in_state;
}

uint8_t  video_is_live(void)         { return video_streaming; }
uint8_t  video_get_input_state(void) { return hdmirx_is_locked() ? in_state : VID_IN_NO_SIGNAL; }
uint16_t video_get_mem_w(void)       { return mem_w - h_extra; }
uint16_t video_get_sdram_load(void)  { return 0u; }
uint16_t video_get_htot(void)        { return cur_htot; }
uint16_t video_get_vtot(void)        { return cur_vtot; }
uint8_t  video_get_pclk_div(void)    { return 0u; }
uint8_t  video_is_gated(void)        { return !video_streaming; }
uint32_t video_get_jpeg_last(void)   { return 0uL; }
uint32_t video_get_jpeg_avg(void)    { return 0uL; }
uint32_t video_get_jpeg_peak(void)   { return 0uL; }
void     video_set_fit(uint8_t enabled) { fit_policy = enabled; }
uint8_t  video_get_fit(void)         { return fit_policy; }
void     video_set_pillarbox(uint8_t enabled) { (void)enabled; }
void     video_set_low_latency(uint8_t enabled) { (void)enabled; }
uint8_t  video_get_low_latency(void) { return 0u; }
void     video_set_first_copy(uint8_t enabled) { (void)enabled; }
uint8_t  video_get_first_copy(void)  { return 0u; }
void     video_set_fast_sdram(uint8_t enabled) { (void)enabled; }
uint8_t  video_get_fast_sdram(void)  { return 0u; }
uint8_t  video_get_sdram_clock(void) { return 3u; }     /* none of the MS2130's */
void     video_idle_power_down(void) { }
void     video_pkt_flush_end(void)   { }
