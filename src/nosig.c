/* SPDX-License-Identifier: MIT */
#include "nosig.h"
#include "video.h"
#include "dwc3.h"
#include "usb_hid.h"
#include "uvc.h"
#include "ms2130_regs.h"

/*
 * DWC3 SRAM layout while in NO SIGNAL mode (0x0000..0xE1BF, safely below Audio 0xF000):
 *   0x0000 .. 0x3C0F : BUF_BG4    (12 B hdr + 4 solid dark-slate rows = 15,372 B @ 1080p)
 *   0x3C10 .. 0xA57F : BUF_ROW[7] (7 x (12 B hdr + 1 text row), stride 0x0F10 = 3,856 B)
 *   0xA580 .. 0xE1BF : BUF_IND[4] (4 x (12 B hdr + 1 indicator row), stride 0x0F10 = 3,856 B)
 * Wider than 1920 (2560x1440) 12 full rows don't fit below 0xF000, so a text or indicator
 * row is sent as three payloads, background | centre chunk | background:
 *   0x0000 .. 0x640B : BUF_BG5    (12 B hdr + 5 background rows, 2560 wide)
 *   0x6410 .. 0xA30F : 7 text chunks (12 B hdr + up to 1146 px), stride 0x0900
 *   0xA310 .. 0xAF0F : 4 indicator chunks (12 B hdr + up to 378 px), stride 0x0300
 * (~200 payloads of 5 rows per frame: the per-payload CPU time sets the frame rate)
 */
#define NOSIG_BUF_BG4        0x0000u
#define NOSIG_ROW_STRIDE     0x0F10u
#define NOSIG_BUF_ROW_BASE   0x3C10u
#define NOSIG_BUF_IND_BASE   0xA580u
#define NOSIG_WIDE_ROW_BASE  0x6410u
#define NOSIG_WIDE_ROW_STRIDE 0x0900u
#define NOSIG_WIDE_IND_BASE  0xA310u
#define NOSIG_WIDE_IND_STRIDE 0x0300u

/* YUYV macro-pixels (2 pixels = 4 bytes LE: Y0 | U<<8 | Y1<<16 | V<<24) */
#define YUYV_BG      0x7E168216uL /* Deep charcoal-slate (Y=22, U=130, V=126) */
#define YUYV_TEXT    0x80DC80DCuL /* Crisp off-white     (Y=220, U=128, V=128) */
#define YUYV_DOT_DIM 0x7C308430uL /* Muted slate dot     (Y=48, U=132, V=124) */
#define YUYV_DOT_LIT 0x64A0A0A0uL /* Soft cyan-teal dot  (Y=160, U=160, V=100) */
#define YUYV_DOT_OOR 0xA4A048A0uL /* Amber dot (OUT OF RANGE) (Y=160, U=72, V=164) */

/* 5x7 bitmap font: 0=' ', 1='N', 2='O', 3='S', 4='I', 5='G', 6='A', 7='L', 8='U', 9='T',
 * 10='F', 11='R', 12='E' */
static const __code uint8_t font5x7[13][7] = {
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }, /* 0: ' ' */
    { 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 }, /* 1: 'N' */
    { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, /* 2: 'O' */
    { 0x0E, 0x11, 0x10, 0x0E, 0x01, 0x11, 0x0E }, /* 3: 'S' */
    { 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E }, /* 4: 'I' */
    { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0E }, /* 5: 'G' */
    { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 }, /* 6: 'A' */
    { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F }, /* 7: 'L' */
    { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, /* 8: 'U' */
    { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 }, /* 9: 'T' */
    { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10 }, /* 10: 'F' */
    { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 }, /* 11: 'R' */
    { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F }, /* 12: 'E' */
};

/* Messages as glyph indices (NOSIG_MSG_*), up to NS_MSG_MAX glyphs */
#define NS_MSG_MAX 12u
static const __code uint8_t msg_glyphs[2][NS_MSG_MAX] = {
    { 1, 2, 0, 3, 4, 5, 1, 6, 7 },                 /* "NO SIGNAL" */
    { 2, 8, 9, 0, 2, 10, 0, 11, 6, 1, 5, 12 },     /* "OUT OF RANGE" */
};
static const __code uint8_t msg_len[2] = { 9u, 12u };

/* Ping-pong animation sequence across 4 indicator segments: 0-1-2-3-2-1 */
static const __code uint8_t anim_seq[6] = { 0, 1, 2, 3, 2, 1 };

static __xdata uint8_t  ns_active = 0;
static __xdata uint8_t  ns_aborted = 0;
static __xdata uint8_t  ns_handover_req = 0;
static __xdata uint16_t ns_width = 0;
static __xdata uint16_t ns_height = 0;
static __xdata uint16_t ns_rendered_w = 0;
static __xdata uint8_t  ns_fid = 0;
static __xdata uint8_t  ns_frame_div = 0;
static __xdata uint8_t  ns_anim_idx = 0;
static __xdata uint8_t  ns_is_mjpeg = 0;
static __xdata uint8_t  ns_rendered_mjpeg = 0;
static __xdata uint16_t ns_rendered_h = 0;
static __xdata uint8_t  ns_msg = NOSIG_MSG_NO_SIGNAL;     /* message to show */
static __xdata uint8_t  ns_rendered_msg = 0xFFu;          /* message in DWC3 SRAM */

/* Frame scanout state (row cursor 0..ns_height) */
static __xdata uint16_t ns_cur_y = 0;
static __xdata uint16_t ns_text_y0 = 468u;
static __xdata uint16_t ns_text_y1 = 552u;
static __xdata uint16_t ns_ind_y0  = 576u;
static __xdata uint16_t ns_ind_y1  = 588u;
static __xdata uint8_t  ns_scale   = 12u;
/* Row buffers: x origin / width (px) of the text and indicator rows, their SRAM base and
 * stride, background rows per payload; ns_wide = three payloads per text/indicator row */
static __xdata uint8_t  ns_wide = 0u;
static __xdata uint8_t  ns_piece = 0u;
static __xdata uint8_t  ns_bg_rows = 4u;
static __xdata uint16_t ns_trx0, ns_trw, ns_irx0, ns_irw;
static __xdata uint16_t ns_row_base, ns_row_stride, ns_ind_base, ns_ind_stride;

static void write_uvc_hdr(uint16_t buf_addr, uint8_t flags) {
    uint32_t w0 = 0x0000000CuL | ((uint32_t)flags << 8);
    dwc3_mem_write32(buf_addr + 0u, w0);
    dwc3_mem_write32(buf_addr + 4u, 0uL);
    dwc3_mem_write32(buf_addr + 8u, 0uL);
}

static void fill_solid_words(uint16_t addr, uint16_t word_cnt, uint32_t yuyv) {
    for (uint16_t i = 0; i < word_cnt; i++) {
        dwc3_mem_write32((uint16_t)(addr + (i << 2)), yuyv);
    }
}

/* Glyph pixel size for a frame width: even (whole YUYV words), 12 at 1920, 4 at <= 800 */
static uint8_t nosig_scale(uint16_t width) {
    uint8_t scale = (uint8_t)((width / 160u) & (uint16_t)~1u);
    return (scale < 4u) ? 4u : scale;
}

/*
 * Pre-render all static rows into DWC3 SRAM once for the active width (up to 1920).
 * Calls usb_hid_poll() between rows so USB EP0/HID/Audio stay completely responsive.
 */
static void nosig_render_sram(uint16_t width) {
    uint16_t row_words = width >> 1; /* 2 pixels per 32-bit YUYV word */
    uint8_t  scale     = nosig_scale(width);
    uint8_t  nglyph    = msg_len[ns_msg];
    uint16_t text_w    = (uint16_t)((uint16_t)(6u * nglyph - 1u) * scale);
    uint16_t text_x0   = ((width - text_w) >> 1) & (uint16_t)~1u;
    uint16_t seg_w     = (uint16_t)(4u * scale);
    uint16_t seg_gap   = (uint16_t)(2u * scale);
    uint16_t ind_tot_w = (uint16_t)(4u * seg_w + 3u * seg_gap);
    uint16_t ind_x0    = ((width - ind_tot_w) >> 1) & (uint16_t)~1u;

    ns_wide = (width > 1920u) ? 1u : 0u;
    ns_bg_rows = ns_wide ? 5u : 4u;
    ns_trx0 = ns_wide ? text_x0 : 0u;
    ns_trw  = ns_wide ? text_w : width;
    ns_irx0 = ns_wide ? ind_x0 : 0u;
    ns_irw  = ns_wide ? ind_tot_w : width;
    ns_row_base   = ns_wide ? NOSIG_WIDE_ROW_BASE : NOSIG_BUF_ROW_BASE;
    ns_row_stride = ns_wide ? NOSIG_WIDE_ROW_STRIDE : NOSIG_ROW_STRIDE;
    ns_ind_base   = ns_wide ? NOSIG_WIDE_IND_BASE : NOSIG_BUF_IND_BASE;
    ns_ind_stride = ns_wide ? NOSIG_WIDE_IND_STRIDE : NOSIG_ROW_STRIDE;

    /* 1. Fill BUF_BG4 (4 solid dark-slate rows; 5 when wide) */
    write_uvc_hdr(NOSIG_BUF_BG4, 0x80u);
    for (uint8_t r = 0; r < ns_bg_rows; r++) {
        uint16_t dst = (uint16_t)(NOSIG_BUF_BG4 + 12u + (uint16_t)r * (width << 1));
        fill_solid_words(dst, row_words, YUYV_BG);
        usb_hid_poll();
    }

    /* 2. Render 7 bitmap font rows for centered "NO SIGNAL" */
    for (uint8_t fr = 0; fr < 7u; fr++) {
        uint16_t buf = (uint16_t)(ns_row_base + (uint16_t)fr * ns_row_stride);
        uint16_t pix = (uint16_t)(buf + 12u);
        uint16_t x   = text_x0;

        write_uvc_hdr(buf, 0x80u);
        fill_solid_words(pix, ns_trw >> 1, YUYV_BG);

        for (uint8_t ci = 0; ci < nglyph; ci++) {
            uint8_t bits = font5x7[msg_glyphs[ns_msg][ci]][fr];
            for (uint8_t col = 0; col < 5u; col++) {
                if (bits & (uint8_t)(0x10u >> col)) {
                    uint16_t w_off = (x - ns_trx0) >> 1;
                    fill_solid_words((uint16_t)(pix + (w_off << 2)), scale >> 1, YUYV_TEXT);
                }
                x = (uint16_t)(x + scale);
            }
            x = (uint16_t)(x + scale); /* 1-column letter spacing */
        }
        usb_hid_poll();
    }

    /* 3. Render 4 animated indicator bar phases */
    for (uint8_t p = 0; p < 4u; p++) {
        uint16_t buf = (uint16_t)(ns_ind_base + (uint16_t)p * ns_ind_stride);
        uint16_t pix = (uint16_t)(buf + 12u);
        uint16_t x   = ind_x0;

        write_uvc_hdr(buf, 0x80u);
        fill_solid_words(pix, ns_irw >> 1, YUYV_BG);

        for (uint8_t s = 0; s < 4u; s++) {
            uint32_t color = (s != p) ? YUYV_DOT_DIM
                           : (ns_msg == NOSIG_MSG_OUT_OF_RANGE) ? YUYV_DOT_OOR : YUYV_DOT_LIT;
            fill_solid_words((uint16_t)(pix + (((x - ns_irx0) >> 1) << 2)), seg_w >> 1, color);
            x = (uint16_t)(x + seg_w + seg_gap);
        }
        usb_hid_poll();
    }

    ns_rendered_w = width;
    ns_rendered_msg = ns_msg;
}

static void nosig_send_next_chunk(void) {
    uint16_t buf_addr;
    uint16_t pkt_len;
    uint16_t rows_this;
    uint16_t cx0 = 0u, cw = 0u;   /* centre chunk of a wide row */
    uint8_t  flags = (uint8_t)(0x80u | ns_fid);

    if (!ns_active) return;

    if (ns_cur_y >= ns_text_y0 && ns_cur_y < ns_text_y1) {
        uint8_t fr = (uint8_t)((ns_cur_y - ns_text_y0) / ns_scale);
        buf_addr = (uint16_t)(ns_row_base + (uint16_t)fr * ns_row_stride);
        rows_this = 1u;
        cx0 = ns_trx0; cw = ns_trw;
    } else if (ns_cur_y >= ns_ind_y0 && ns_cur_y < ns_ind_y1) {
        uint8_t phase = anim_seq[ns_anim_idx];
        buf_addr = (uint16_t)(ns_ind_base + (uint16_t)phase * ns_ind_stride);
        rows_this = 1u;
        cx0 = ns_irx0; cw = ns_irw;
    } else {
        buf_addr = NOSIG_BUF_BG4;
        rows_this = ns_bg_rows;
        /* 12 + 4 rows is 15372 B at 1920 wide: over the 15360 B High-Speed payload */
        if ((uint16_t)(12u + rows_this * (ns_width << 1)) > uvc_max_payload()) rows_this = 2u;
        /* Never run into the text / indicator rows or past the frame end */
        {
            uint16_t lim = (ns_cur_y < ns_text_y0) ? ns_text_y0
                         : (ns_cur_y < ns_ind_y0)  ? ns_ind_y0 : ns_height;
            if ((uint16_t)(ns_cur_y + rows_this) > lim) rows_this = (uint16_t)(lim - ns_cur_y);
        }
    }

    pkt_len = (uint16_t)(12u + rows_this * (ns_width << 1));
    if (ns_wide && cw) {
        /* background left of the chunk, the chunk, background right of it */
        if (ns_piece == 0u) {
            ns_piece = 1u;
            pkt_len = (uint16_t)(12u + (cx0 << 1));
            buf_addr = NOSIG_BUF_BG4;
            rows_this = 0u;
        } else if (ns_piece == 1u) {
            ns_piece = 2u;
            pkt_len = (uint16_t)(12u + (cw << 1));
            rows_this = 0u;
        } else {
            ns_piece = 0u;
            pkt_len = (uint16_t)(12u + ((ns_width - cx0 - cw) << 1));
            buf_addr = NOSIG_BUF_BG4;
        }
    }

    ns_cur_y = (uint16_t)(ns_cur_y + rows_this);
    if (ns_cur_y >= ns_height) {
        flags |= 0x02u; /* UVC EOF on final payload of frame */
    }

    dwc3_mem_write32(buf_addr, 0x0000000CuL | ((uint32_t)flags << 8));
    dwc3_ep_bulk_in_start(DWC3_EP_BULK_IN_NUM, buf_addr, pkt_len);
}


/* ------------------------------------------------------------------------
 * MJPEG NO SIGNAL screen.
 *
 * The hardware JPEG encoder only sees the video pipeline, so the MJPEG no-signal
 * frame is a baseline JPEG composed by the 8051 and streamed from DWC3 SRAM the
 * same way as the YUY2 screen. The image is block-art: every 8x8 block is a flat
 * colour, so only DC coefficients are coded. Custom Huffman tables make a flat
 * block cost 2 bits (DC diff 0 = '0', EOB = '0'), i.e. a flat 4:2:2 MCU is one
 * 0x00 byte. A restart interval of one MCU row (DRI) resets the DC predictors and
 * byte-aligns every row, so each distinct row (background, 7 font rows, 4 indicator
 * phases) is encoded once and replayed with its RSTn / EOI marker patched in.
 * Reference model: tools/nosig_jpeg.py (byte-exact).
 *
 * DWC3 SRAM layout while active (each buffer starts with a 12-byte UVC header):
 *   0x0000 .. 0x00FF : JPEG headers (SOI, DQT, SOF0, DHT, DRI, SOS)
 *   0x0100 .. 0x06FF : 8 background rows with RST0..RST7 (sent in one payload; 1324 B at 2560)
 *   0x0700 .. 0x12FF : 12 single rows (bg, font 0..6, indicator 0..3), stride 0x100
 *                      (an MCU row is at most 213 B, "OUT OF RANGE" at 2560 wide)
 * ------------------------------------------------------------------------ */
#define NSJ_HDR_BUF     0x0000u
#define NSJ_BG8_BUF     0x0100u
#define NSJ_ROW_BASE    0x0700u
#define NSJ_ROW_STRIDE  0x0100u
#define NSJ_KIND_BG     0u
#define NSJ_KIND_FONT0  1u   /* 1..7 */
#define NSJ_KIND_IND0   8u   /* 8..11 */
#define NSJ_NUM_KINDS   12u

/* DQT (one table, DC q = 8 so a DC value is exactly (level - 128)), SOF0 tail,
 * DHT (DC: cat0 '0', cat1..7 4-bit 1000..1110, cat8 5-bit 11110; AC: EOB '0'). */
static const __code uint8_t nsj_dht[48] = {
    0xFF, 0xC4, 0x00, 0x2E,
    0x00, 1, 0, 0, 7, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 1, 2, 3, 4, 5, 6, 7, 8,
    0x10, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0x00
};
static const __code uint8_t nsj_sof_comps[10] = { 0x03, 0x01, 0x21, 0x00, 0x02, 0x11, 0x00, 0x03, 0x11, 0x00 };
static const __code uint8_t nsj_sos[14] = {
    0xFF, 0xDA, 0x00, 0x0C, 0x03, 0x01, 0x00, 0x02, 0x00, 0x03, 0x00, 0x00, 0x3F, 0x00
};

static __xdata uint8_t  nsj_buf[232];          /* one encoded MCU row (<= 213 B at 2560 wide) */
static __xdata uint8_t  nsj_len;
static __xdata uint8_t  nsj_acc;
static __xdata uint8_t  nsj_nbits;
static __xdata uint8_t  nsj_row_len[NSJ_NUM_KINDS];
static __xdata uint8_t  nsj_hdr_len;
static __xdata uint16_t nsj_mcu_rows;
static __xdata uint16_t nsj_row;               /* next MCU row to send */
static __xdata uint8_t  nsj_hdr_sent;
static __xdata uint8_t  nsj_wait;              /* frame done, waiting for pacing */
static __xdata uint16_t nsj_frame_uf;          /* target frame period in 125 us uframes */
static __xdata uint16_t nsj_start_uf;          /* uframe when the current frame started */
/* Geometry */
static __xdata uint16_t nsj_text_x0, nsj_ind_x0, nsj_seg_pitch;
static __xdata uint8_t  nsj_gp_shift, nsj_seg_w, nsj_rows_per_font, nsj_ind_rows;
static __xdata uint16_t nsj_text_r0, nsj_ind_r0, nsj_block_end;
/* Current block colour, relative to 128 */
static __xdata int8_t   nsj_y, nsj_cb, nsj_cr;
/* SRAM byte writer */
static __xdata uint16_t sw_addr;
static __xdata uint32_t sw_word;
static __xdata uint8_t  sw_lane;

static void sw_begin(uint16_t aligned_addr) {
    sw_addr = aligned_addr;
    sw_word = 0uL;
    sw_lane = 0u;
}

static void sw_byte(uint8_t b) {
    sw_word |= (uint32_t)b << (uint8_t)(sw_lane << 3);
    if (++sw_lane == 4u) {
        dwc3_mem_write32(sw_addr, sw_word);
        sw_addr += 4u;
        sw_word = 0uL;
        sw_lane = 0u;
    }
}

static void sw_end(void) {
    if (sw_lane) dwc3_mem_write32(sw_addr, sw_word);
}

static void sw_code(const __code uint8_t *p, uint8_t n) {
    while (n--) sw_byte(*p++);
}

static void sram_patch_byte(uint16_t addr, uint8_t val) {
    uint16_t a = addr & 0xFFFCu;
    uint8_t sh = (uint8_t)((addr & 3u) << 3);
    uint32_t w = dwc3_mem_read32(a);
    w &= ~((uint32_t)0xFFu << sh);
    w |= (uint32_t)val << sh;
    dwc3_mem_write32(a, w);
}

static void nsj_put(uint16_t code, uint8_t n) {
    while (n) {
        n--;
        nsj_acc = (uint8_t)((nsj_acc << 1) | ((code >> n) & 1u));
        if (++nsj_nbits == 8u) {
            nsj_buf[nsj_len++] = nsj_acc;
            if (nsj_acc == 0xFFu) nsj_buf[nsj_len++] = 0x00u; /* byte stuffing */
            nsj_acc = 0u;
            nsj_nbits = 0u;
        }
    }
}

static void nsj_dc(int16_t diff) {
    uint16_t a = (diff < 0) ? (uint16_t)(-diff) : (uint16_t)diff;
    uint8_t cat = 0u;
    while (a) { cat++; a >>= 1; }
    if (cat == 0u) {
        nsj_put(0u, 2u);                      /* DC '0' + EOB '0' */
        return;
    }
    if (cat <= 7u) nsj_put((uint16_t)(0x8u | (cat - 1u)), 4u);
    else           nsj_put(0x1Eu, 5u);
    nsj_put((diff > 0) ? (uint16_t)diff : (uint16_t)(diff + (int16_t)((1u << cat) - 1u)), cat);
    nsj_put(0u, 1u);                          /* EOB */
}

static void nsj_set(uint8_t y, uint8_t cb, uint8_t cr) {
    nsj_y  = (int8_t)(y - 128u);
    nsj_cb = (int8_t)(cb - 128u);
    nsj_cr = (int8_t)(cr - 128u);
}

/* Colour of the 8-px block starting at x for row kind (same palette as YUY2). */
static void nsj_color(uint8_t kind, uint16_t x) {
    nsj_set(22u, 128u, 128u);                                   /* background */
    if (kind >= NSJ_KIND_FONT0 && kind < NSJ_KIND_IND0) {
        if (x >= nsj_text_x0) {
            uint16_t col = (uint16_t)((x - nsj_text_x0) >> nsj_gp_shift);
            uint8_t ci = (uint8_t)(col / 6u);
            uint8_t cc = (uint8_t)(col % 6u);
            if (ci < msg_len[ns_msg] && cc < 5u &&
                (font5x7[msg_glyphs[ns_msg][ci]][kind - NSJ_KIND_FONT0] & (uint8_t)(0x10u >> cc))) {
                nsj_set(220u, 128u, 128u);                      /* text */
            }
        }
    } else if (kind >= NSJ_KIND_IND0) {
        if (x >= nsj_ind_x0) {
            uint16_t rel = x - nsj_ind_x0;
            uint8_t s = (uint8_t)(rel / nsj_seg_pitch);
            if (s < 4u && (rel % nsj_seg_pitch) < nsj_seg_w) {
                if (s != (uint8_t)(kind - NSJ_KIND_IND0)) nsj_set(48u, 132u, 124u);  /* dim */
                else if (ns_msg == NOSIG_MSG_OUT_OF_RANGE) nsj_set(160u, 72u, 164u); /* amber */
                else                                       nsj_set(160u, 160u, 100u); /* lit */
            }
        }
    }
}

static void nsj_encode_row(uint8_t kind) {
    int8_t py = 0, pcb = 0, pcr = 0, y0, cb, cr;
    nsj_len = 0u;
    nsj_acc = 0u;
    nsj_nbits = 0u;
    for (uint16_t x = 0; x < ns_width; x += 16u) {
        nsj_color(kind, x);
        y0 = nsj_y; cb = nsj_cb; cr = nsj_cr;
        nsj_color(kind, (uint16_t)(x + 8u));
        nsj_dc((int16_t)y0 - py);
        nsj_dc((int16_t)nsj_y - y0);
        py = nsj_y;
        nsj_dc((int16_t)cb - pcb); pcb = cb;
        nsj_dc((int16_t)cr - pcr); pcr = cr;
    }
    if (nsj_nbits) nsj_put((uint16_t)((1u << (8u - nsj_nbits)) - 1u), (uint8_t)(8u - nsj_nbits));
}

static uint8_t nsj_kind(uint16_t r) {
    if (r >= nsj_text_r0 && r < nsj_text_r0 + 7u * nsj_rows_per_font) {
        return (uint8_t)(NSJ_KIND_FONT0 + (r - nsj_text_r0) / nsj_rows_per_font);
    }
    if (r >= nsj_ind_r0 && r < nsj_ind_r0 + nsj_ind_rows) {
        return (uint8_t)(NSJ_KIND_IND0 + anim_seq[ns_anim_idx]);
    }
    return NSJ_KIND_BG;
}

static void nsj_render_sram(void) {
    uint16_t gp = (ns_width >= 1600u) ? 16u : 8u;
    uint16_t ind_w;

    /* Geometry (block aligned; mirrors tools/nosig_jpeg.py layout()) */
    nsj_gp_shift      = (ns_width >= 1600u) ? 4u : 3u;
    nsj_rows_per_font = (uint8_t)(gp >> 3);
    ind_w             = (uint16_t)(6u * msg_len[ns_msg] - 1u) * gp;  /* text width */
    /* Too narrow for the text (MJPEG glyph pixels are whole 8x8 blocks: "NO SIGNAL" is 424 px,
     * wider than 384x216 / 320x240): show only the indicator, which is amber for OUT OF RANGE */
    nsj_text_x0       = (ind_w > ns_width) ? 0xFFFFu
                      : (uint16_t)(((ns_width - ind_w) >> 1) & 0xFFF8u);
    nsj_seg_w         = (ns_width >= 1600u) ? 48u : 32u;
    nsj_seg_pitch     = (uint16_t)(nsj_seg_w + ((ns_width >= 1600u) ? 32u : 16u));
    ind_w             = (uint16_t)(4u * nsj_seg_w + 3u * (nsj_seg_pitch - nsj_seg_w));
    nsj_ind_x0        = (uint16_t)(((ns_width - ind_w) >> 1) & 0xFFF0u);
    nsj_ind_rows      = (ns_width >= 1600u) ? 2u : 1u;
    nsj_mcu_rows      = ns_height >> 3;
    nsj_text_r0       = (uint16_t)((nsj_mcu_rows - (7u * nsj_rows_per_font + 2u + nsj_ind_rows)) >> 1);
    nsj_ind_r0        = (uint16_t)(nsj_text_r0 + 7u * nsj_rows_per_font + 2u);
    nsj_block_end     = (uint16_t)(nsj_ind_r0 + nsj_ind_rows);

    /* 1. JPEG headers after a 12-byte UVC header slot */
    sw_begin(NSJ_HDR_BUF);
    for (uint8_t i = 0; i < 12u; i++) sw_byte(0u);
    sw_byte(0xFFu); sw_byte(0xD8u);                                  /* SOI */
    sw_byte(0xFFu); sw_byte(0xDBu); sw_byte(0x00u); sw_byte(0x43u);  /* DQT */
    sw_byte(0x00u); sw_byte(8u);
    for (uint8_t i = 0; i < 63u; i++) sw_byte(1u);
    sw_byte(0xFFu); sw_byte(0xC0u); sw_byte(0x00u); sw_byte(0x11u);  /* SOF0 */
    sw_byte(8u);
    sw_byte((uint8_t)(ns_height >> 8)); sw_byte((uint8_t)ns_height);
    sw_byte((uint8_t)(ns_width >> 8));  sw_byte((uint8_t)ns_width);
    sw_code(nsj_sof_comps, sizeof(nsj_sof_comps));
    sw_code(nsj_dht, sizeof(nsj_dht));                               /* DHT */
    sw_byte(0xFFu); sw_byte(0xDDu); sw_byte(0x00u); sw_byte(0x04u);  /* DRI */
    sw_byte(0x00u); sw_byte((uint8_t)(ns_width >> 4));
    sw_code(nsj_sos, sizeof(nsj_sos));                               /* SOS */
    sw_end();
    nsj_hdr_len = (uint8_t)(2u + 69u + 19u + sizeof(nsj_dht) + 6u + sizeof(nsj_sos));
    usb_hid_poll();

    /* 2. Every distinct MCU row, each followed by an 0xFF 0xD0 marker slot */
    for (uint8_t k = 0; k < NSJ_NUM_KINDS; k++) {
        nsj_encode_row(k);
        nsj_row_len[k] = nsj_len;
        sw_begin((uint16_t)(NSJ_ROW_BASE + (uint16_t)k * NSJ_ROW_STRIDE));
        for (uint8_t i = 0; i < 12u; i++) sw_byte(0u);
        for (uint8_t i = 0; i < nsj_len; i++) sw_byte(nsj_buf[i]);
        sw_byte(0xFFu); sw_byte(0xD0u);
        sw_end();

        if (k == NSJ_KIND_BG) {
            /* 3. Eight background rows with RST0..RST7 for one-payload bulk sends */
            sw_begin(NSJ_BG8_BUF);
            for (uint8_t i = 0; i < 12u; i++) sw_byte(0u);
            for (uint8_t r = 0; r < 8u; r++) {
                for (uint8_t i = 0; i < nsj_len; i++) sw_byte(nsj_buf[i]);
                sw_byte(0xFFu); sw_byte((uint8_t)(0xD0u + r));
            }
            sw_end();
        }
        usb_hid_poll();
    }
}

static uint16_t nsj_uframe(void) {
    return (uint16_t)((dwc3_reg_read(DWC3_DSTS) >> 3) & 0x3FFFuL);
}

static void nsj_send_next(void) {
    uint16_t buf_addr, pkt_len;
    uint8_t flags = (uint8_t)(0x80u | ns_fid);

    if (!ns_active) return;

    if (!nsj_hdr_sent) {
        nsj_hdr_sent = 1u;
        nsj_start_uf = nsj_uframe();
        buf_addr = NSJ_HDR_BUF;
        pkt_len = (uint16_t)(12u + nsj_hdr_len);
    } else {
        uint16_t r = nsj_row;
        uint16_t last = (uint16_t)(nsj_mcu_rows - 1u);
        if ((r & 7u) == 0u && (uint16_t)(r + 8u) <= last &&
            ((uint16_t)(r + 8u) <= nsj_text_r0 || r >= nsj_block_end)) {
            buf_addr = NSJ_BG8_BUF;
            pkt_len = (uint16_t)(12u + 8u * ((uint16_t)nsj_row_len[NSJ_KIND_BG] + 2u));
            nsj_row = (uint16_t)(r + 8u);
        } else {
            uint8_t k = nsj_kind(r);
            buf_addr = (uint16_t)(NSJ_ROW_BASE + (uint16_t)k * NSJ_ROW_STRIDE);
            pkt_len = (uint16_t)(12u + nsj_row_len[k] + 2u);
            /* Patch marker: RSTn between rows, EOI after the last one */
            sram_patch_byte((uint16_t)(buf_addr + 12u + nsj_row_len[k] + 1u),
                            (r == last) ? 0xD9u : (uint8_t)(0xD0u + (r & 7u)));
            if (r == last) flags |= 0x02u;  /* UVC EOF */
            nsj_row = (uint16_t)(r + 1u);
        }
    }

    dwc3_mem_write32(buf_addr, 0x0000000CuL | ((uint32_t)flags << 8));
    dwc3_ep_bulk_in_start(DWC3_EP_BULK_IN_NUM, buf_addr, pkt_len);
}

/* Main-loop hook: start the next MJPEG frame once its pacing period elapsed. */
void nosig_poll(void) {
    if (!ns_active || !nsj_wait) return;
    if ((uint16_t)((nsj_uframe() - nsj_start_uf) & 0x3FFFu) < nsj_frame_uf) return;
    nsj_wait = 0u;
    nsj_send_next();
}

void nosig_init(void) {
    ns_active = 0u;
    ns_aborted = 0u;
    ns_handover_req = 0u;
    ns_rendered_w = 0u;
    ns_fid = 0u;
    ns_frame_div = 0u;
    ns_anim_idx = 0u;
}

void nosig_invalidate_sram(void) {
    ns_rendered_w = 0u;
}

void nosig_stream_start(uint16_t width, uint16_t height, uint8_t is_mjpeg, uint32_t frame_interval_100ns) {
    video_pkt_flush_end(); /* the CPU is about to own DWC3 SRAM */
    video_idle_power_down(); /* NO SIGNAL is CPU-drawn: the video pipeline is idle */
    ns_width = width;
    ns_height = height;
    ns_is_mjpeg = is_mjpeg;
    ns_aborted = 0u;
    ns_handover_req = 0u;
    nsj_wait = 0u;

    if (is_mjpeg) {
        /* Pace composed MJPEG frames at the committed frame interval (125 us uframes) */
        uint32_t uf = frame_interval_100ns / 1250uL;
        nsj_frame_uf = (uf < 8uL) ? 8u : (uf > 4000uL) ? 4000u : (uint16_t)uf;
        xdata_write(REG_VID_PKT_CTRL, VID_PKT_STOP);
        if (!ns_rendered_mjpeg || ns_rendered_w != width || ns_rendered_h != height
            || ns_rendered_msg != ns_msg) {
            nsj_render_sram();
            ns_rendered_w = width;
            ns_rendered_h = height;
            ns_rendered_mjpeg = 1u;
            ns_rendered_msg = ns_msg;
        }
        if (ns_aborted) return;
        ns_active = 1u;
        nsj_row = 0u;
        nsj_hdr_sent = 0u;
        nsj_send_next();
        return;
    }

    /* Text (7 glyph rows) + 2-row gap + indicator (1 row), centred: 468/552/576/588 at 1080p */
    ns_scale   = nosig_scale(width);
    ns_text_y0 = (uint16_t)(((height - 10u * ns_scale) >> 1) - ns_scale);
    ns_text_y1 = (uint16_t)(ns_text_y0 + 7u * ns_scale);
    ns_ind_y0  = (uint16_t)(ns_text_y1 + 2u * ns_scale);
    ns_ind_y1  = (uint16_t)(ns_ind_y0 + ns_scale);

    /* Ensure hardware video packetizer is off while CPU owns DWC3 SRAM */
    xdata_write(REG_VID_PKT_CTRL, VID_PKT_STOP);

    if (ns_rendered_mjpeg || ns_rendered_w != width || ns_rendered_msg != ns_msg) {
        nosig_render_sram(width);
        ns_rendered_mjpeg = 0u;
    }

    /* Stream may have been stopped by CLEAR_FEATURE during usb_hid_poll() in render */
    if (ns_aborted) return;

    ns_active = 1u;
    ns_cur_y = 0u;
    ns_piece = 0u;
    nosig_send_next_chunk();
}

void nosig_stream_stop(void) {
    ns_active = 0u;
    nsj_wait = 0u;
    ns_aborted = 1u;
    ns_handover_req = 0u;
}

void nosig_set_message(uint8_t msg) {
    ns_msg = (msg == NOSIG_MSG_OUT_OF_RANGE) ? NOSIG_MSG_OUT_OF_RANGE : NOSIG_MSG_NO_SIGNAL;
}

uint8_t nosig_get_message(void) {
    return ns_msg;
}

uint8_t nosig_shown_message(void) {
    return ns_rendered_msg;
}

void nosig_request_hdmi_handover(void) {
    if (ns_active) {
        ns_handover_req = 1u;
    }
}

uint8_t nosig_is_active(void) {
    return ns_active;
}

uint8_t nosig_on_xfer_complete(void) {
    if (!ns_active) return 0u;

    if (ns_is_mjpeg) {
        if (nsj_row >= nsj_mcu_rows) {
            /* JPEG frame finished (EOI sent) */
            nsj_row = 0u;
            nsj_hdr_sent = 0u;
            ns_fid ^= 1u;
            if (++ns_frame_div >= 14u) {
                ns_frame_div = 0u;
                if (++ns_anim_idx >= 6u) ns_anim_idx = 0u;
            }
            if (ns_handover_req) {
                ns_active = 0u;
                ns_handover_req = 0u;
                ns_rendered_w = 0u; /* Hardware 0xF120 will overwrite DWC3 SRAM */
                return 1u;
            }
            nsj_wait = 1u;          /* nosig_poll() starts the next frame on time */
            return 0u;
        }
        nsj_send_next();
        return 0u;
    }

    if (ns_cur_y >= ns_height) {
        /* Frame finished cleanly on EOF boundary */
        ns_cur_y = 0u;
        ns_fid ^= 1u;
        if (++ns_frame_div >= 14u) {
            ns_frame_div = 0u;
            if (++ns_anim_idx >= 6u) ns_anim_idx = 0u;
        }
        if (ns_handover_req) {
            /* Cleanly hand EP 0x83 over to hardware live-HDMI DMA at exact frame boundary! */
            ns_active = 0u;
            ns_handover_req = 0u;
            ns_rendered_w = 0u; /* Hardware 0xF120 will overwrite 0x0000..0xEFFF */
            return 1u;
        }
    }

    nosig_send_next_chunk();
    return 0u;
}
