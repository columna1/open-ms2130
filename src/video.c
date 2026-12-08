#include "video.h"
#include "ms2130_regs.h"
#include "dwc3.h"
#include "hdmirx.h"

/* Helper to write XDATA registers directly */
#define XREG(addr) (*((volatile __xdata uint8_t *)(addr)))

static void write_u16le(uint16_t addr, uint16_t val) {
    XREG(addr)     = (uint8_t)(val & 0xFFu);
    XREG(addr + 1) = (uint8_t)(val >> 8);
}

static void delay_loops(uint16_t n) {
    while (n--) {
        __asm nop __endasm;
    }
}

/*
 * PLL #2 (0xD120..0xD12B): SDRAM / Video System PLL.
 * Live-verified stock values: 00 03 01 4a f4 02 00 2c 90 10 04 00.
 */
static void video_pll2_init(void) {
    REG_PLL_RST  |= 0x02;
    delay_loops(2000);
    REG_PLL_PWR0 |= 0x02;
    delay_loops(2000);
    REG_PLL_PWR1 |= 0x02;
    REG_PLL_RST  &= (uint8_t)~0x02;

    XREG(0xD120) |= 0x10;
    XREG(0xD127)  = 0x2C;
    XREG(0xD128)  = 0x90;

    XREG(0xD120) &= (uint8_t)~0x01;
    REG_PLL_GATE &= (uint8_t)~0x02;

    XREG(0xD121)  = 0x03;
    XREG(0xD122)  = 0x01;
    XREG(0xD123)  = 0x4A;
    XREG(0xD124)  = 0xF4;
    XREG(0xD125)  = 0x02;
    XREG(0xD126)  = 0x00;
    XREG(0xD129)  = 0x10;
    XREG(0xD12A)  = 0x04;

    XREG(0xD120) |= 0x01;
    delay_loops(2000);
    REG_PLL_GATE |= 0x02;

    for (uint16_t t = 0; t < 50000u; t++) {
        if (XREG(0xD12B) & 0x01) break;
    }
}

/*
 * PLL #3 / VPLL (0xD140..0xD156): Fractional Output Pixel Clock PLL.
 * Exact formula from stock 0x5085..0x51B6 (24 MHz reference):
 *   f_vco = 24 MHz * int_div = 2376 MHz (int_div = 99 = 0x63, frac = 0)
 *   post_div_idx = 3 (div 16) -> 148.50 MHz (1080p60 / 720p120)
 *   post_div_idx = 4 (div 32) ->  74.25 MHz (720p60)
 */
static __xdata uint8_t current_vpll_div = 0xFF;

static void video_vpll_set(uint8_t post_div_idx) {
    if (post_div_idx == current_vpll_div) return;

    /* Power down / gate VPLL before reconfiguring (stock 0xAB19(0)) */
    XREG(0xD141) &= (uint8_t)~0x40;
    XREG(0xD140)  = (XREG(0xD140) & (uint8_t)~0x07) | 0x07;
    REG_PLL_GATE &= (uint8_t)~0x01;
    XREG(0xD141) &= (uint8_t)~0x02;

    /* Integer multiplier = 115 (0x73), fractional = 0 -> ~60.0 fps @ 1080p with post_div=3, F006=3 */
    XREG(0xD148)  = 0x73;
    XREG(0xD149)  = 0x00;
    XREG(0xD14A)  = 0x00;
    XREG(0xD14B)  = 0x00;
    XREG(0xD147) &= (uint8_t)~0x01; /* frac_en = 0 */

    /* Loop filter / charge pump for 2.376 GHz VCO (stock 0xC891 entry 1) */
    XREG(0xD140)  = (XREG(0xD140) & 0x0F) | 0x20;
    XREG(0xD143)  = 0x02;

    /* Post divider & update */
    XREG(0xD145)  = post_div_idx;
    XREG(0xD14F)  = 0x00;

    /* Power up & ungate VPLL (stock 0xAB19(1), ~10 ms settle) */
    XREG(0xD140) &= (uint8_t)~0x07;
    for (uint8_t d = 0; d < 20u; d++) {
        delay_loops(2000);
    }
    REG_PLL_GATE |= 0x01;
    XREG(0xD141) |= 0x02;
    XREG(0xD150)  = 0x01; /* latch */

    /* Wait for lock (stock 0xACB1: 0xD156 & 0x07 == 0x07) */
    for (uint16_t t = 0; t < 50000u; t++) {
        if ((XREG(0xD156) & 0x07) == 0x07) break;
    }
    current_vpll_div = post_div_idx;
}

static __xdata uint16_t cur_out_w = 1920u;
static __xdata uint16_t cur_out_h = 1080u;
static __xdata uint8_t  cur_is_120hz = 0u;
static __xdata uint8_t  video_streaming = 0u;

static void video_configure_scaler(uint16_t out_w, uint16_t out_h) {
    uint16_t in_w = out_w;
    uint16_t in_h = out_h;
    uint16_t mem_w, mem_h;
    uint16_t pre_h = 0x1000u, pre_v = 0x1000u;
    uint16_t post_h = 0x1000u, post_v = 0x1000u;

    if (hdmirx_get_input_size(&in_w, &in_h)) {
        mem_w = (in_w < out_w) ? in_w : out_w;
        mem_h = (in_h < out_h) ? in_h : out_h;
        if (in_w > mem_w) pre_h = (uint16_t)(((uint32_t)in_w << 12) / mem_w);
        if (in_h > mem_h) pre_v = (uint16_t)(((uint32_t)in_h << 12) / mem_h);
        if (mem_w < out_w) post_h = (uint16_t)(((uint32_t)mem_w << 12) / out_w);
        if (mem_h < out_h) post_v = (uint16_t)(((uint32_t)mem_h << 12) / out_h);
    } else {
        mem_w = out_w;
        mem_h = out_h;
    }

    /* Pre-scaler (input -> SDRAM; filter config from stock 0xA164 / 0xA509) */
    XREG(0xF601) = (in_w > mem_w) ? 0x4Bu : 0x47u;
    write_u16le(0xF602, pre_h);
    write_u16le(0xF604, in_w);
    write_u16le(0xF606, mem_w);
    XREG(0xF608) = 0x11;
    XREG(0xF609) = (in_h > mem_h) ? 0x00u : 0x03u;
    write_u16le(0xF60A, pre_v);
    write_u16le(0xF60C, in_h);
    write_u16le(0xF60E, mem_h);
    XREG(0xF610) = 0x0F;
    XREG(0xF611) = 0x5B;
    XREG(0xF612) = 0x03;
    XREG(0xF613) = 0x10;
    XREG(0xF614) = 0x0C;
    XREG(0xF615) = 0x03;

    /* Post-scaler (SDRAM -> UVC output) */
    XREG(0xF65A) = 0x00;
    write_u16le(0xF65B, post_h);
    write_u16le(0xF65D, post_v);
    XREG(0xF65F) = 0x06;
    write_u16le(0xF660, out_w);
    write_u16le(0xF662, out_h);

    /* SDRAM FRC stride = mem_w / 2 in 32-bit words */
    write_u16le(0xF597, mem_w >> 1);
    write_u16le(0xF599, mem_w >> 1);
}

void video_update_scaler(void) {
    video_configure_scaler(cur_out_w, cur_out_h);
    XREG(0xF600) = 0x01;
}

/*
 * Configure Output Timing Generator (0xF600..0xF6EF) and Pre/Post Scalers.
 */
static void video_timing_configure(uint16_t width, uint16_t height, uint8_t is_120hz) {
    uint16_t hde_start = 96u;
    uint16_t hde_end   = hde_start + width;
    uint16_t vde_start = 20u;
    uint16_t vde_end   = vde_start + height;
    uint16_t htot, vtot;

    cur_out_w = width;
    cur_out_h = height;
    cur_is_120hz = is_120hz;

    if (width == 1920u) {
        /* 1080p60: 2370x1125 @ 160.00 MHz (480/3) = 60.01 Hz, 67.51 kHz line rate (matches 1080p60!) */
        htot = 2370u;
        vtot = 1125u;
    } else if (is_120hz) {
        /* 720p120: 1778x750 @ 160.00 MHz (480/3) = 119.99 Hz */
        htot = 1778u;
        vtot = 750u;
    } else {
        /* 720p60: 1778x750 @ 80.00 MHz (480/6) = 59.99 Hz */
        htot = 1778u;
        vtot = 750u;
    }

    /* Pre/post scaler & FRC stride */
    video_configure_scaler(width, height);

    /* Timing generator totals & sync widths (0xF621..0xF629) */
    XREG(0xF621) = 0x0C;
    write_u16le(0xF622, htot);
    write_u16le(0xF624, vtot);
    write_u16le(0xF626, 44u);
    write_u16le(0xF628, 5u);

    /* Active windows: all 3 identical blocks (0xF62E, 0xF63A, 0xF646) */
    for (uint8_t b = 0; b < 3u; b++) {
        uint16_t base = 0xF62Eu + (uint16_t)(b * 12u);
        write_u16le(base + 0u,  hde_start);
        write_u16le(base + 2u,  hde_end);
        write_u16le(base + 4u,  vde_start);
        write_u16le(base + 6u,  vde_end);
        write_u16le(base + 8u,  vde_start);
        write_u16le(base + 10u, vde_end);
    }

    /* Output formatter YUY2 defaults */
    XREG(0xF669) = 0x80;
    XREG(0xF66A) = 0x80;
    XREG(0xF66B) = 0x02;

    /* Sharpening & luma/chroma range-lift bypass (native low-latency tuning) */
    XREG(0xF6B0) = 0x00;
    XREG(0xF6B4) = 0x7A;
    XREG(0xF6B5) = 0x00; /* stock 0x92F5 clears bit 1 */
    XREG(0xF6BE) = 0x11;
    XREG(0xF6BF) = 0x11;

    /* Neutral BCSH */
    XREG(0xF6C0) = 0x00;
    XREG(0xF6C1) = 0x80;
    XREG(0xF6C2) = 0x80;
    XREG(0xF6C3) = 0x00;

    /* Enable built-in hardware color-bar pattern only when HDMI is not locked */
    XREG(0xF6EA) = 0x01; /* pattern 1 (0 = black, 9 = gray ramp) */
    if (!hdmirx_is_locked()) {
        XREG(0xF6E9) = 0x01;
    } else {
        XREG(0xF6E9) = 0x00;
    }

    /* Latch timing & video processing registers */
    XREG(0xF620) = 0x01;
    XREG(0xF600) = 0x01;
}

static void video_bridge_reset(void) {
    /* Flush & assert soft reset on video-to-USB bridge (stock 0x3908 + 0xB1B3) */
    XREG(0xF04D) &= (uint8_t)~0x60;
    XREG(0xF007) &= (uint8_t)~0x03;
    XREG(0xF04C) &= (uint8_t)~0x01;
    XREG(0xF050) |= 0x01;
    XREG(0xF00B) &= (uint8_t)~0x80;
    XREG(0xF00C) &= (uint8_t)~0x01;
}

static void video_bridge_enable(void) {
    /* Release video-to-USB bridge soft reset & enable YUY2 path (stock 0x399F + 0x3966) */
    XREG(0xF050) &= (uint8_t)~0x01;
    XREG(0xF00B) |= 0x80;
    XREG(0xF00C) |= 0x01;
    XREG(0xF04C)  = (XREG(0xF04C) & (uint8_t)~0x02) | 0x01;
    XREG(0xF007) |= 0x03;
    XREG(0xF04D) |= 0x60;
}

/*
 * SDRAM & FRC init (stock 0x62FF + 0x81F0 + 0xB0B4 + 0xAAE4 + 0x6A8E)
 * configured natively in single-buffer low-latency mode
 * (Buffer 1 = Buffer 0 = 0x000000..0x0FFFFF, saving ~17 ms latency).
 */
static void video_sdram_frc_init(void) {
    /* 1. Set SDRAM clock divider before releasing SDRAM reset (stock 0x62FF..0x6318) */
    XREG(0xF00B) &= (uint8_t)~0x40;
    XREG(0xF014)  = 0x33;
    XREG(0xF015)  = (XREG(0xF015) & (uint8_t)~0x01) | 0x16;
    XREG(0xF003) |= 0x40;
    delay_loops(500);
    XREG(0xF00B) |= 0x40;
    XREG(0xF014)  = 0x23;

    /* 2. SDRAM controller timing (stock 0x81F0(0, 2)) */
    XREG(0xF5EA) &= (uint8_t)~0x06;
    XREG(0xF5E5)  = 0x51;
    XREG(0xF508) &= (uint8_t)~0x70;
    XREG(0xF507) |= 0x04;
    XREG(0xF513)  = 0x30;
    XREG(0xF510)  = 0x19;
    XREG(0xF514) &= (uint8_t)~0x02;

    /* 3. Power up SDRAM & release refresh/write inhibit (stock 0xB0B4(1) + F5C1=0) */
    XREG(0xF5ED) |= 0x01;
    for (uint8_t d = 0; d < 20u; d++) {
        delay_loops(2000);
    }
    XREG(0xF5CF) &= (uint8_t)~0x20;
    XREG(0xF5C1)  = 0x00;

    /* 4. Run SDRAM auto-calibration (stock 0xAAE4) */
    XREG(0xF5E0)  = 0x80;
    XREG(0xF5E0)  = 0x81;
    for (uint8_t d = 0; d < 25u; d++) {
        delay_loops(2000);
    }
    XREG(0xF5E0)  = 0x00;
    XREG(0xF5C0) |= 0x01; /* Clear BIST status bit (W1C, stock 0xBD64) */

    /* 5. FRC memory map (stock 0x6A8E, single-buffer low-latency) */
    XREG(0xF583)  = 0x10;
    XREG(0xF58C)  = 0x25;
    XREG(0xF056) |= 0x01;

    /* Stride = 1920/2 = 0x03C0 */
    write_u16le(0xF597, 0x03C0u);
    write_u16le(0xF599, 0x03C0u);

    /* Buffer 0: 0x000000..0x0FFFFF */
    XREG(0xF591) = 0x00; XREG(0xF592) = 0x00; XREG(0xF593) = 0x00;
    XREG(0xF584) = 0xFF; XREG(0xF585) = 0xFF; XREG(0xF586) = 0x0F;

    /* Buffer 1: 0x000000..0x0FFFFF (native single-buffer low-latency!) */
    XREG(0xF594) = 0x00; XREG(0xF595) = 0x00; XREG(0xF596) = 0x00;
    XREG(0xF587) = 0xFF; XREG(0xF588) = 0xFF; XREG(0xF589) = 0x0F;

    /* Aux/audio buffer: 0x180000..0x1FFFFF */
    XREG(0xF5A5) = 0x00; XREG(0xF5A6) = 0x00; XREG(0xF5A7) = 0x18;
    XREG(0xF5A8) = 0xFF; XREG(0xF5A9) = 0xFF; XREG(0xF5AA) = 0x1F;

    XREG(0xF581) |= 0x21;
    XREG(0xF58B) |= 0x80;
    XREG(0xF500) |= 0x01; /* Trigger SDRAM init once (stock 0x731A) */
}

void video_init(void) {
    current_vpll_div = 0xFF;
    video_streaming = 0u;

    /* 1. Bring up PLL2 (video/SDRAM clock) and VPLL */
    video_pll2_init();
    REG_PLL_PWR0 |= 0x04;
    REG_PLL_PWR1 |= 0x04;
    REG_PLL_RST  &= (uint8_t)~0x04;
    video_vpll_set(3u);

    /* 2. Enable video pipeline clocks & release soft resets (keep F00B bit 6 for SDRAM init) */
    XREG(0xF003)  = 0xBF;
    XREG(0xF004) |= 0x01;
    XREG(0xF006)  = 0x02; /* Output clock divider (480/3 = 160 MHz -> 1080p60 / 720p120) */
    XREG(0xF00B)  = (XREG(0xF00B) | 0xBCu) & (uint8_t)~0x40;
    XREG(0xF00D) |= 0x04;

    XREG(0xF017) = 0x22;
    XREG(0xF018) = 0x22;
    XREG(0xF019) = 0x88;
    XREG(0xF01A) = 0x88;
    XREG(0xF01B) = 0x82;

    XREG(0xF031) |= 0x01;
    XREG(0xF030) |= 0x10;
    XREG(0xF039)  = (XREG(0xF039) & (uint8_t)~0x0E) | 0x04;
    XREG(0xF03A) |= 0x0A;
    XREG(0xF03B)  = 0x01;
    XREG(0xF03E)  = 0x01;

    XREG(0xF010) = 0x44;
    XREG(0xF011) = 0x44;
    XREG(0xF012) = 0x04;
    XREG(0xF056) |= 0x01;

    /* 3. Initialize SDRAM & FRC in native single-buffer low-latency mode */
    video_sdram_frc_init();

    /* 4. Enable video-to-USB bridge & pre-configure 1080p60 timing */
    video_bridge_enable();
    video_timing_configure(1920u, 1080u, 0u);
}

void video_watchdog_poll(void) {
    /* Stock 0x60B4..0x60E3: while streaming, 0xF620 bit 0 must self-clear on each
     * output VSYNC. If it stayed set since the last poll (~100 ms), the video-to-USB
     * bridge FIFO stalled (e.g. during HDMI hot-unplug) -> pulse bridge reset (0xB1B0). */
    if (!video_streaming) return;
    if (XREG(0xF620) & 0x01u) {
        video_bridge_reset();
        delay_loops(500);
        video_bridge_enable();
    }
    XREG(0xF620) = 0x01;
}

void video_stream_start(uint16_t width, uint16_t height, uint32_t frame_interval_100ns) {
    uint8_t is_120hz = (width == 1280u && frame_interval_100ns <= 100000uL) ? 1u : 0u;

    /* 0. Reset video-to-USB bridge FIFO cleanly before starting new stream (stock 0xB1B0) */
    XREG(0xF120) = 0x80;
    video_bridge_reset();
    delay_loops(500);
    video_bridge_enable();

    /* 1. Set output clock divider (0xF006: 2 = 160 MHz, 5 = 80 MHz) & Timing Gen */
    XREG(0xF006) = (width == 1920u || is_120hz) ? 0x02u : 0x05u;
    video_timing_configure(width, height, is_120hz);

    /* 2. Configure Hardware Video Packetizer (0xF10C..0xF12F) while stopped (0xF120=0x80) */
    XREG(0xF10C) = 0x00;
    XREG(0xF10D) = 0xFA; /* DWC3 Event Buffer base 0xFA00 */
    XREG(0xF120) = 0x80;

    XREG(0xF122) = 0x00; /* Ping-pong buffer base = 0x0000 */
    XREG(0xF123) = 0x00;
    XREG(0xF124) = 0x00; /* Total ping-pong size = 0xF000 (60 KB) */
    XREG(0xF125) = 0xF0;
    XREG(0xF126) = 0x00; /* Single buffer size = 0x7800 (30 KB) */
    XREG(0xF127) = 0x78;
    XREG(0xF128) = (uint8_t)(DWC3_DMA_BULK_TRB & 0xFFu);
    XREG(0xF129) = (uint8_t)(DWC3_DMA_BULK_TRB >> 8);
    XREG(0xF12A) = 0x00;

    /* 3. Stamp 12-byte UVC headers & pre-populate circular 3-TRB ring WHILE 0xF120=0x80
     *    so 8051 TRB writes never race with the hardware packetizer! */
    dwc3_mem_write32(0x0000u, 0x00008C0CuL);
    dwc3_mem_write32(0x7800u, 0x00008C0CuL);
    dwc3_ep_bulk_in_prepare_hw_ring();

    /* 4. Enable hardware packetizer & immediately kick DWC3 DEPSTRTXFER back-to-back */
    video_streaming = 1u;
    XREG(0xF120) = 0x89;
    dwc3_ep_bulk_in_kick_hw_ring(3u);
}

void video_stream_stop(void) {
    video_streaming = 0u;
    XREG(0xF120) = 0x80; /* Stop hardware video packetizer */
    video_bridge_reset(); /* Flush video-to-USB bridge FIFO */
    dwc3_ep_bulk_in_stop(3u);
}
