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

#ifdef BOARD_MS2130S
/*
 * MS2130S, NV12 (1 byte per pixel, then half as many rows of chroma) and RGB24 (3 bytes): all in
 * grey, so that a pixel is one repeated byte, and text and indicator always as centre chunks:
 *   0x0000 .. 0x640B : background rows (NV12: up to 0x300B, chroma rows from 0x3200)
 *   0x6410 .. 0xC60F : 7 text chunks, stride 0x0E00;  .. 0xDA0F : 4 indicator chunks, stride 0x0500
 */
#define NOSIG_RAW_ROW_STRIDE 0x0E00u
#define NOSIG_RAW_IND_BASE   0xC610u
#define NOSIG_RAW_IND_STRIDE 0x0500u
#define NOSIG_BUF_CHROMA     0x3200u
static __xdata uint8_t ns_bpp;          /* bytes per pixel in the rows: YUY2 2, NV12 1, RGB24 3 */
static __xdata uint8_t ns_chroma;       /* 1 = NV12: height / 2 more rows */
#define px_bytes(n)     ((uint16_t)((n) * ns_bpp))
#else
#define ns_bpp    2u
#define ns_chroma 0u
/* Constants on the other boards: the general versions cost them ~100 B */
#define px_bytes(n)     ((uint16_t)((n) << 1))
#define px_words(n)     ((uint16_t)(n) >> 1)
#define ns_total_rows() ns_height
#endif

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

static __bit ns_active;
static __xdata uint8_t  ns_aborted;
static __bit ns_handover_req;
static __xdata uint16_t ns_width;
static __xdata uint16_t ns_height;
static __xdata uint16_t ns_rendered_w;
static __xdata uint8_t  ns_fid;
static __xdata uint8_t  ns_frame_div;
static __xdata uint8_t  ns_anim_idx;
static __xdata uint8_t  ns_is_mjpeg;
static __xdata uint8_t  ns_rendered_mjpeg;
static __xdata uint16_t ns_rendered_h;
static __xdata uint8_t  ns_msg;           /* message to show */
static __xdata uint8_t  ns_rendered_msg;  /* message in DWC3 SRAM */

/* Frame scanout state (row cursor 0..ns_height) */
static __xdata uint16_t ns_cur_y;
static __xdata uint16_t ns_text_y0;
static __xdata uint16_t ns_text_y1;
static __xdata uint16_t ns_ind_y0;
static __xdata uint16_t ns_ind_y1;
static __xdata uint8_t  ns_scale;
/* Row buffers: x origin / width (px) of the text and indicator rows, their SRAM base and
 * stride, background rows per payload; ns_wide = three payloads per text/indicator row */
static __bit ns_wide;
static __xdata uint8_t  ns_piece;
static __xdata uint8_t  ns_bg_rows;
static __xdata uint16_t ns_trx0, ns_trw, ns_irx0, ns_irw;
static __xdata uint16_t ns_row_base, ns_row_stride, ns_ind_base, ns_ind_stride;

#define UVC_EOF 0x02u   /* UVC header flag: last payload of a frame */

/* First word of a payload's 12-byte UVC header: length and flags (the rest stays 0) */
static void write_uvc_flags(uint16_t buf_addr, uint8_t flags) {
    dwc3_mem_write32(buf_addr, ((uint16_t)flags << 8) | 12u);
}

static void write_uvc_hdr(uint16_t buf_addr) {
    write_uvc_flags(buf_addr, 0x80u);
    dwc3_mem_write32(buf_addr + 4u, 0uL);
    dwc3_mem_write32(buf_addr + 8u, 0uL);
}

/* Set the header's flags and send the payload */
static void send_payload(uint16_t buf_addr, uint16_t len, uint8_t eof) {
    write_uvc_flags(buf_addr, 0x80u | ns_fid | eof);
    dwc3_ep_bulk_in_start(buf_addr, len);
}

#ifdef BOARD_MS2130S
/* n pixels in words */
static uint16_t px_words(uint16_t n) {
    if (ns_bpp == 1u) return n >> 2;
    if (ns_bpp == 3u) return (uint16_t)(n * 3u) >> 2;
    return n >> 1;
}
#endif

static void fill_solid_words(uint16_t addr, uint16_t word_cnt, uint32_t yuyv) {
#ifdef BOARD_MS2130S
    if (ns_bpp != 2u) yuyv = (yuyv & 0xFFuL) * 0x01010101uL;    /* its luma as grey */
#endif
    for (uint16_t i = 0; i < word_cnt; i++) {
        dwc3_mem_write32((uint16_t)(addr + (i << 2)), yuyv);
    }
}

/* Glyph pixel size for a frame width: even (whole YUYV words), 12 at 1920, 4 at <= 800 */
static uint8_t nosig_scale(uint16_t width) {
    uint8_t scale = (uint8_t)((width / 160u) & (uint16_t)~1u);
#ifdef BOARD_MS2130S
    scale = (scale + 3u) & (uint8_t)~3u;    /* whole words in NV12 and RGB24 too: 4 pixels */
    if (scale > 16u) return 16u;            /* the buffers' limit, from 2560 up */
#endif
    return (scale < 4u) ? 4u : scale;
}

/*
 * Pre-render all static rows into DWC3 SRAM once for the active width.
 * Calls usb_hid_poll() between rows so USB EP0/HID/Audio stay completely responsive.
 */
#pragma save
#pragma nogcse /* needs too much internal RAM with it, see Makefile */
static void nosig_render_sram(uint16_t width) {
    uint16_t row_bytes = px_bytes(width);
#ifdef BOARD_MS2130S
    uint16_t align     = (ns_bpp == 2u) ? (uint16_t)~1u : (uint16_t)~3u;   /* pixels per whole word */
#else
#define align ((uint16_t)~1u)
#endif
    uint8_t  scale     = nosig_scale(width);
    uint8_t  nglyph    = msg_len[ns_msg];
    uint16_t text_w    = (uint16_t)((uint16_t)(6u * nglyph - 1u) * scale);
    uint16_t text_x0   = ((width - text_w) >> 1) & align;
    uint16_t seg_w     = (uint16_t)(4u * scale);
    uint16_t seg_gap   = (uint16_t)(2u * scale);
    uint16_t ind_tot_w = (uint16_t)(4u * seg_w + 3u * seg_gap);
    uint16_t ind_x0    = ((width - ind_tot_w) >> 1) & align;

    if (width > 1920u || ns_bpp != 2u) {
        ns_wide = 1u;
#ifdef BOARD_MS2130S
        ns_bg_rows = (uint8_t)((ns_chroma ? 12288u : 25600u) / row_bytes);
#else
        ns_bg_rows = 5u;
#endif
        ns_trx0 = text_x0;
        ns_trw  = text_w;
        ns_irx0 = ind_x0;
        ns_irw  = ind_tot_w;
        ns_row_base   = NOSIG_WIDE_ROW_BASE;
        ns_row_stride = NOSIG_WIDE_ROW_STRIDE;
        ns_ind_base   = NOSIG_WIDE_IND_BASE;
        ns_ind_stride = NOSIG_WIDE_IND_STRIDE;
#ifdef BOARD_MS2130S
        if (ns_bpp != 2u) {
            ns_row_stride = NOSIG_RAW_ROW_STRIDE;
            ns_ind_base   = NOSIG_RAW_IND_BASE;
            ns_ind_stride = NOSIG_RAW_IND_STRIDE;
        }
#endif
    } else {
        ns_wide = 0u;
        ns_bg_rows = 4u;
        ns_trx0 = 0u;
        ns_trw  = width;
        ns_irx0 = 0u;
        ns_irw  = width;
        ns_row_base   = NOSIG_BUF_ROW_BASE;
        ns_row_stride = NOSIG_ROW_STRIDE;
        ns_ind_base   = NOSIG_BUF_IND_BASE;
        ns_ind_stride = NOSIG_ROW_STRIDE;
    }

    /* 1. Fill BUF_BG4 (4 solid dark-slate rows; 5 when wide) */
    write_uvc_hdr(NOSIG_BUF_BG4);
    for (uint8_t r = 0; r < ns_bg_rows; r++) {
        uint16_t dst = (uint16_t)(NOSIG_BUF_BG4 + 12u + (uint16_t)r * row_bytes);
        fill_solid_words(dst, row_bytes >> 2, YUYV_BG);
#ifdef BOARD_MS2130S
        if (ns_chroma) fill_solid_words(dst + NOSIG_BUF_CHROMA, row_bytes >> 2, 0x80uL);
#endif
        usb_hid_poll();
    }
#ifdef BOARD_MS2130S
    if (ns_chroma) write_uvc_hdr(NOSIG_BUF_CHROMA);
#endif

    /* 2. Render 7 bitmap font rows for centered "NO SIGNAL" */
    for (uint8_t fr = 0; fr < 7u; fr++) {
        uint16_t buf = (uint16_t)(ns_row_base + (uint16_t)fr * ns_row_stride);
        uint16_t pix = (uint16_t)(buf + 12u);
        uint16_t x   = text_x0;

        write_uvc_hdr(buf);
        fill_solid_words(pix, px_words(ns_trw), YUYV_BG);

        for (uint8_t ci = 0; ci < nglyph; ci++) {
            uint8_t bits = font5x7[msg_glyphs[ns_msg][ci]][fr];
            for (uint8_t col = 0; col < 5u; col++) {
                if (bits & (uint8_t)(0x10u >> col)) {
                    uint16_t w_off = px_words(x - ns_trx0);
                    fill_solid_words((uint16_t)(pix + (w_off << 2)), px_words(scale), YUYV_TEXT);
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

        write_uvc_hdr(buf);
        fill_solid_words(pix, px_words(ns_irw), YUYV_BG);

        for (uint8_t s = 0; s < 4u; s++) {
            uint32_t color = (s != p) ? YUYV_DOT_DIM
                           : (ns_msg == NOSIG_MSG_OUT_OF_RANGE) ? YUYV_DOT_OOR : YUYV_DOT_LIT;
            fill_solid_words((uint16_t)(pix + (px_words(x - ns_irx0) << 2)), px_words(seg_w), color);
            x = (uint16_t)(x + seg_w + seg_gap);
        }
        usb_hid_poll();
    }

    ns_rendered_w = width;
    ns_rendered_msg = ns_msg;
}
#pragma restore

#ifdef BOARD_MS2130S
static uint16_t ns_total_rows(void) {
    return ns_chroma ? ns_height + (ns_height >> 1) : ns_height;
}
#endif

static void nosig_send_next_chunk(void) {
    uint16_t buf_addr;
    uint16_t pkt_len;
    uint16_t rows_this;
    uint16_t cx0 = 0u, cw = 0u;   /* centre chunk of a wide row */
    uint16_t row_bytes = px_bytes(ns_width);
#ifdef BOARD_MS2130S
    uint16_t end = ns_height;
#else
#define end ns_height
#endif
    uint8_t  eof = 0u;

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
#ifdef BOARD_MS2130S
        if (ns_cur_y >= ns_height) {        /* NV12 chroma */
            buf_addr = NOSIG_BUF_CHROMA;
            end += ns_height >> 1;
        }
#endif
        /* 12 + 4 rows is 15372 B at 1920 wide: over the 15360 B High-Speed payload */
        if ((uint16_t)(12u + rows_this * row_bytes) > uvc_max_payload()) rows_this = 2u;
        /* Never run into the text / indicator rows or past the frame end */
        {
            uint16_t lim = (ns_cur_y < ns_text_y0) ? ns_text_y0
                         : (ns_cur_y < ns_ind_y0)  ? ns_ind_y0 : end;
            if ((uint16_t)(ns_cur_y + rows_this) > lim) rows_this = (uint16_t)(lim - ns_cur_y);
        }
    }

    pkt_len = (uint16_t)(12u + rows_this * row_bytes);
    if (ns_wide && cw) {
        /* background left of the chunk, the chunk, background right of it */
        if (ns_piece == 0u) {
            ns_piece = 1u;
            pkt_len = (uint16_t)(12u + px_bytes(cx0));
            buf_addr = NOSIG_BUF_BG4;
            rows_this = 0u;
        } else if (ns_piece == 1u) {
            ns_piece = 2u;
            pkt_len = (uint16_t)(12u + px_bytes(cw));
            rows_this = 0u;
        } else {
            ns_piece = 0u;
            pkt_len = (uint16_t)(12u + px_bytes(ns_width - cx0 - cw));
            buf_addr = NOSIG_BUF_BG4;
        }
    }

    ns_cur_y = (uint16_t)(ns_cur_y + rows_this);
    if (ns_cur_y >= ns_total_rows()) {
        eof = UVC_EOF; /* on the final payload of a frame */
    }

    send_payload(buf_addr, pkt_len, eof);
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
 *   0x1300 .. 0x230B : reset frame: 4096 zero bytes of its scan
 *   0x230C .. 0x231B : reset frame end (0x3F, EOI)
 *
 * Reset frame: the live frames from the hardware encoder carry no DRI marker, and a
 * decoder that keeps the previous frame's restart interval (Intel QSV) then decodes
 * only the first MCU row of every live frame after this screen (issue #21). So before
 * the handover one plain background frame is sent with an explicit DRI of 0 and no
 * RSTn: the first MCU is 18 bits (Y DC -106, then three zero DCs), every later flat
 * MCU is one 0x00 byte, and the last byte is 2 zero bits padded with 1s (16,362 B at
 * 1080p). Its headers are the screen's with the DRI value patched to 0, and its first
 * MCU is the 2 bytes after them, there for every frame but sent only with this one.
 * ------------------------------------------------------------------------ */
#define NSJ_HDR_BUF     0x0000u
#define NSJ_BG8_BUF     0x0100u
#ifdef BOARD_MS2130S
/* Up to 4096 wide: 8 rows take 2076 B, a row at most 309 B */
#define NSJ_ROW_BASE    0x0A00u
#define NSJ_ROW_STRIDE  0x0180u
#define NSJ_ZERO_BUF    0x1C00u
#define NSJ_ROW_MAX     320u
typedef uint16_t nsj_len_t;
typedef uint32_t nsj_zeros_t;       /* 69119 at 4096x2160 */
#else
#define NSJ_ROW_BASE    0x0700u
#define NSJ_ROW_STRIDE  0x0100u
#define NSJ_ZERO_BUF    0x1300u
#define NSJ_ROW_MAX     232u        /* <= 213 B at 2560 wide */
typedef uint8_t nsj_len_t;
typedef uint16_t nsj_zeros_t;
#endif
#define NSJ_ZERO_LEN    4096u
#define NSJ_RST_END_BUF (NSJ_ZERO_BUF + 12u + NSJ_ZERO_LEN)
#define NSJ_KIND_BG     0u
#define NSJ_KIND_FONT0  1u   /* 1..7 */
#define NSJ_KIND_IND0   8u   /* 8..11 */
#define NSJ_NUM_KINDS   12u

/* JPEG headers: SOI, DQT (one table, DC q = 8 so a DC value is exactly (level - 128)), then 63 x 1 ... */
static const __code uint8_t nsj_soi_dqt[8] = { 0xFF, 0xD8,  0xFF, 0xDB, 0x00, 0x43, 0x00, 8 };
/* ... SOF0 up to the size ... */
static const __code uint8_t nsj_sof[5] = { 0xFF, 0xC0, 0x00, 0x11, 8 };
/* ... its components, DHT (DC: cat0 '0', cat1..7 4-bit 1000..1110, cat8 5-bit 11110; AC: EOB '0'),
 * DRI up to the interval ... */
static const __code uint8_t nsj_dht[10 + 48 + 4] = {
    0x03, 0x01, 0x21, 0x00, 0x02, 0x11, 0x00, 0x03, 0x11, 0x00,
    0xFF, 0xC4, 0x00, 0x2E,
    0x00, 1, 0, 0, 7, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 1, 2, 3, 4, 5, 6, 7, 8,
    0x10, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0x00,
    0xFF, 0xDD, 0x00, 0x04
};
/* ... and SOS */
static const __code uint8_t nsj_sos[14] = {
    0xFF, 0xDA, 0x00, 0x0C, 0x03, 0x01, 0x00, 0x02, 0x00, 0x03, 0x00, 0x00, 0x3F, 0x00
};
#define NSJ_HDR_LEN (sizeof(nsj_soi_dqt) + 63u + sizeof(nsj_sof) + 4u + sizeof(nsj_dht) + 2u + sizeof(nsj_sos))
/* In NSJ_HDR_BUF, for the reset frame: the DRI value's low byte, and its first MCU after the headers */
#define NSJ_DRI_LO  (12u + sizeof(nsj_soi_dqt) + 63u + sizeof(nsj_sof) + 4u + sizeof(nsj_dht) + 1u)
#define NSJ_RST_MCU (12u + NSJ_HDR_LEN)

static __xdata uint8_t  nsj_buf[NSJ_ROW_MAX];  /* one encoded MCU row */
static __xdata nsj_len_t nsj_len;
static __xdata uint8_t  nsj_acc;
static __xdata uint8_t  nsj_nbits;
static __xdata nsj_len_t nsj_row_len[NSJ_NUM_KINDS];
static __xdata uint16_t nsj_mcu_rows;
static __xdata uint16_t nsj_row;               /* next MCU row to send */
static __xdata uint8_t  nsj_hdr_sent;
static __bit nsj_reset;             /* 1 = sending the reset frame (handover pending) */
static __xdata nsj_zeros_t nsj_zeros;             /* zero scan bytes of the reset frame still to send */
static __xdata uint8_t  nsj_wait;              /* frame done, waiting for pacing */
static __xdata uint16_t nsj_frame_uf;          /* target frame period in 125 us uframes */
static __xdata uint16_t nsj_start_uf;          /* uframe when the current frame started */
/* Geometry */
static __xdata uint16_t nsj_text_x0, nsj_ind_x0, nsj_seg_pitch;
static __xdata uint8_t  nsj_gp_shift, nsj_seg_w, nsj_ind_rows;
static __xdata uint16_t nsj_text_r0, nsj_ind_r0, nsj_block_end;
/* Current block colour, relative to 128 */
static __xdata int8_t   nsj_y, nsj_cb, nsj_cr;
/* SRAM byte writer: DWC3 SRAM only takes 32-bit words */
static __xdata uint16_t sw_addr;
static __xdata uint8_t  sw_word[4];
static __xdata uint8_t  sw_lane;

static void sw_flush(void) {
    dwc3_mem_write32(sw_addr, LE32(sw_word));
    LE32(sw_word) = 0uL;
    sw_lane = 0u;
}

static void sw_begin(uint16_t aligned_addr) {
    sw_addr = aligned_addr;
    LE32(sw_word) = 0uL;
    sw_lane = 0u;
}

static void sw_byte(uint8_t b) {
    sw_word[sw_lane] = b;
    if (++sw_lane == 4u) {
        sw_flush();
        sw_addr += 4u;
    }
}

static void sw_end(void) {
    if (sw_lane) sw_flush();
}

static void sw_bytes(const uint8_t *p, nsj_len_t n) {
    while (n--) sw_byte(*p++);
}

static void sw_fill(uint8_t b, uint8_t n) {
    while (n--) sw_byte(b);
}

/* The encoded row, then its marker (RSTn or EOI) */
static void sw_row(uint8_t marker) {
    sw_bytes(nsj_buf, nsj_len);
    sw_byte(0xFFu);
    sw_byte(marker);
}

static void sram_patch_byte(uint16_t addr, uint8_t val) {
    sw_addr = addr & 0xFFFCu;
    LE32(sw_word) = dwc3_mem_read32(sw_addr);
    sw_word[(uint8_t)addr & 3u] = val;
    sw_flush();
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

/* Colour of the 8-px block starting at x for row kind (the background is a bit greyer than with YUY2). */
static void nsj_color(uint8_t kind, uint16_t x) {
    nsj_set(22u, 128u, 128u);                                   /* background */
    if (kind >= NSJ_KIND_FONT0 && kind < NSJ_KIND_IND0) {
        if (x >= nsj_text_x0) {
            uint16_t col = (uint16_t)((x - nsj_text_x0) >> nsj_gp_shift);
            uint8_t ci = (uint8_t)(col / 6u);
            uint8_t cc = (uint8_t)((uint8_t)col - (uint8_t)(ci * 6u));  /* col % 6, without the library's modulo */
            if (ci < msg_len[ns_msg] && cc < 5u &&
                (font5x7[msg_glyphs[ns_msg][ci]][kind - NSJ_KIND_FONT0] & (uint8_t)(0x10u >> cc))) {
                nsj_set(220u, 128u, 128u);                      /* text */
            }
        }
    } else if (kind >= NSJ_KIND_IND0) {
        if (x >= nsj_ind_x0) {
            uint16_t rel = x - nsj_ind_x0;
            uint16_t q = rel / nsj_seg_pitch;
            uint8_t s = (uint8_t)q;
            if (s < 4u && (uint16_t)(rel - q * nsj_seg_pitch) < nsj_seg_w) {   /* rel % nsj_seg_pitch */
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
    if (r >= nsj_text_r0 && r < nsj_text_r0 + 7u * nsj_ind_rows) {
        return (uint8_t)(NSJ_KIND_FONT0 + (r - nsj_text_r0) / nsj_ind_rows);
    }
    if (r >= nsj_ind_r0 && r < nsj_ind_r0 + nsj_ind_rows) {
        return (uint8_t)(NSJ_KIND_IND0 + anim_seq[ns_anim_idx]);
    }
    return NSJ_KIND_BG;
}

/* Reset frame (see above): its first MCU (Y -106 = '1110' 0010101, EOB, then '00' x 3) after the
 * screen's headers, the zero bytes, and its end (2 zero bits, 1s, EOI); the UVC header slots are
 * zeroed too, a USB poll every 1 KB. tests/nosig_test.c checks it against tools/nosig_jpeg.py. */
static void nsj_render_reset(void) {
    uint16_t a = NSJ_ZERO_BUF;
    sram_patch_byte(NSJ_HDR_BUF + NSJ_RST_MCU, 0xE2u);
    sram_patch_byte(NSJ_HDR_BUF + NSJ_RST_MCU + 1u, 0xA0u);
    do {
        dwc3_mem_write32(a, 0uL);
        a += 4u;
        if (!(a & 0x3FCu)) usb_hid_poll();
    } while (a != NSJ_RST_END_BUF + 12u);
    dwc3_mem_write32(NSJ_RST_END_BUF + 12u, 0x00D9FF3FuL);
}

static void nsj_render_sram(void) {
    uint16_t ind_w;

    /* Geometry (block aligned; mirrors tools/nosig_jpeg.py layout()) */
    nsj_gp_shift      = 3u;                 /* a glyph pixel is 8 px, */
    nsj_seg_w         = 32u;
    nsj_seg_pitch     = 32u + 16u;
    nsj_ind_rows      = 1u;                 /* MCU rows of the indicator, and of one row of the font */
    if (ns_width >= 1600u) {                /* or 16 */
        nsj_gp_shift  = 4u;
        nsj_seg_w     = 48u;
        nsj_seg_pitch = 48u + 32u;
        nsj_ind_rows  = 2u;
    }
    ind_w             = (uint16_t)(uint8_t)(6u * msg_len[ns_msg] - 1u) << nsj_gp_shift;  /* text width */
    /* Too narrow for the text (MJPEG glyph pixels are whole 8x8 blocks: "NO SIGNAL" is 424 px,
     * wider than 384x216 / 320x240): show only the indicator, which is amber for OUT OF RANGE */
    nsj_text_x0       = (ind_w > ns_width) ? 0xFFFFu
                      : (uint16_t)(((ns_width - ind_w) >> 1) & 0xFFF8u);
    ind_w             = (uint16_t)(4u * nsj_seg_w + 3u * (nsj_seg_pitch - nsj_seg_w));
    nsj_ind_x0        = (uint16_t)(((ns_width - ind_w) >> 1) & 0xFFF0u);
    nsj_mcu_rows      = ns_height >> 3;
    nsj_text_r0       = (uint16_t)((nsj_mcu_rows - (7u * nsj_ind_rows + 2u + nsj_ind_rows)) >> 1);
    nsj_ind_r0        = (uint16_t)(nsj_text_r0 + 7u * nsj_ind_rows + 2u);
    nsj_block_end     = (uint16_t)(nsj_ind_r0 + nsj_ind_rows);

    /* 1. JPEG headers after a 12-byte UVC header slot */
    sw_begin(NSJ_HDR_BUF);
    sw_fill(0u, 12u);
    sw_bytes(nsj_soi_dqt, sizeof(nsj_soi_dqt));
    sw_fill(1u, 63u);
    sw_bytes(nsj_sof, sizeof(nsj_sof));
    sw_byte((uint8_t)(ns_height >> 8)); sw_byte((uint8_t)ns_height);
    sw_byte((uint8_t)(ns_width >> 8));  sw_byte((uint8_t)ns_width);
    sw_bytes(nsj_dht, sizeof(nsj_dht));
    sw_byte((uint8_t)(ns_width >> 12)); sw_byte((uint8_t)(ns_width >> 4));
    sw_bytes(nsj_sos, sizeof(nsj_sos));
    sw_end();
    nsj_render_reset();
    usb_hid_poll();

    /* 2. Every distinct MCU row, each followed by an 0xFF 0xD0 marker slot */
    for (uint8_t k = 0; k < NSJ_NUM_KINDS; k++) {
        nsj_encode_row(k);
        nsj_row_len[k] = nsj_len;
        sw_begin((uint16_t)(NSJ_ROW_BASE + (uint16_t)k * NSJ_ROW_STRIDE));
        sw_fill(0u, 12u);
        sw_row(0xD0u);
        sw_end();

        if (k == NSJ_KIND_BG) {
            /* 3. Eight background rows with RST0..RST7 for one-payload bulk sends */
            sw_begin(NSJ_BG8_BUF);
            sw_fill(0u, 12u);
            for (uint8_t r = 0; r < 8u; r++) sw_row(0xD0u + r);
            sw_end();
        }
        usb_hid_poll();
    }
}

static void nsj_send_next(void) {
    uint16_t buf_addr, pkt_len;
    uint8_t eof = 0u;

    if (!nsj_hdr_sent) {
        nsj_hdr_sent = 1u;
        nsj_start_uf = dwc3_uframe();
        buf_addr = NSJ_HDR_BUF;
        pkt_len = 12u + NSJ_HDR_LEN;
        if (nsj_reset) pkt_len += 2u;       /* and the reset frame's first MCU */
    } else if (nsj_reset) {
        /* Reset frame: the zero bytes in chunks, then the end */
        buf_addr = NSJ_ZERO_BUF;
        pkt_len = (nsj_zeros > NSJ_ZERO_LEN) ? NSJ_ZERO_LEN : (uint16_t)nsj_zeros;
        nsj_zeros -= pkt_len;
        if (!pkt_len) {
            buf_addr = NSJ_RST_END_BUF;
            pkt_len = 3u;
            eof = UVC_EOF;
            nsj_row = nsj_mcu_rows;         /* frame done, see nosig_on_xfer_complete() */
        }
        pkt_len += 12u;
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
            if (r == last) eof = UVC_EOF;
            nsj_row = (uint16_t)(r + 1u);
        }
    }

    send_payload(buf_addr, pkt_len, eof);
}

/* Main-loop hook: start the next MJPEG frame once its pacing period elapsed. */
void nosig_poll(void) {
    if (!ns_active || !nsj_wait) return;
    if ((uint16_t)((dwc3_uframe() - nsj_start_uf) & 0x3FFFu) < nsj_frame_uf) return;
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

void nosig_stream_start(uint16_t width, uint16_t height, uint8_t fmt, uint32_t frame_interval_100ns) {
    uint8_t is_mjpeg = (fmt == VID_FMT_MJPEG) ? 1u : 0u;
    video_pkt_flush_end(); /* the CPU is about to own DWC3 SRAM */
    video_idle_power_down(); /* NO SIGNAL is CPU-drawn: the video pipeline is idle */
    ns_width = width;
    ns_height = height;
    ns_is_mjpeg = is_mjpeg;
    ns_aborted = 0u;
    ns_handover_req = 0u;
    nsj_wait = 0u;
    nsj_reset = 0u;
    XREG(REG_VID_PKT_CTRL) = VID_PKT_STOP;   /* the CPU owns DWC3 SRAM now */

    if (is_mjpeg) {
        /* Pace composed MJPEG frames at the committed frame interval (125 us uframes) */
        uint32_t uf = frame_interval_100ns / 1250uL;
        nsj_frame_uf = (uf < 8uL) ? 8u : (uf > 4000uL) ? 4000u : (uint16_t)uf;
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

#ifdef BOARD_MS2130S
    {
        uint8_t bpp = (fmt == VID_FMT_NV12) ? 1u : (fmt == VID_FMT_RGB24) ? 3u : 2u;
        if (bpp != ns_bpp) ns_rendered_w = 0u;
        ns_bpp = bpp;
        ns_chroma = (bpp == 1u) ? 1u : 0u;
    }
#endif
    /* Text (7 glyph rows) + 2-row gap + indicator (1 row), centred: 468/552/576/588 at 1080p */
    ns_scale   = nosig_scale(width);
    ns_text_y0 = (uint16_t)(((height - 10u * ns_scale) >> 1) - ns_scale);
    ns_text_y1 = (uint16_t)(ns_text_y0 + 7u * ns_scale);
    ns_ind_y0  = (uint16_t)(ns_text_y1 + 2u * ns_scale);
    ns_ind_y1  = (uint16_t)(ns_ind_y0 + ns_scale);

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
    nsj_reset = 0u;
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

/* A frame went out whole: next frame ID and animation step. Returns 1 if live video takes over now. */
static uint8_t frame_done(void) {
    ns_fid ^= 1u;
    if (++ns_frame_div >= 14u) {
        ns_frame_div = 0u;
        if (++ns_anim_idx >= 6u) ns_anim_idx = 0u;
    }
    if (!ns_handover_req) return 0u;
    if (ns_is_mjpeg && !nsj_reset) {
        /* MJPEG: the reset frame first, on time like the others. Its DRI 0 is patched into the
         * screen's headers, which are rendered again at the next start. */
        nsj_reset = 1u;
        ns_rendered_w = 0u;
        sram_patch_byte(NSJ_HDR_BUF + NSJ_DRI_LO, 0u);
#ifdef BOARD_MS2130S
        sram_patch_byte(NSJ_HDR_BUF + NSJ_DRI_LO - 1u, 0u);
#endif
        nsj_zeros = (nsj_zeros_t)(ns_width >> 4) * nsj_mcu_rows - 1u;
        return 0u;
    }
    nsj_reset = 0u;
    ns_active = 0u;
    ns_handover_req = 0u;
    ns_rendered_w = 0u; /* Hardware 0xF120 will overwrite DWC3 SRAM */
    return 1u;
}

uint8_t nosig_on_xfer_complete(void) {
    if (!ns_active) return 0u;

    if (ns_is_mjpeg) {
        if (nsj_row >= nsj_mcu_rows) {
            nsj_row = 0u;
            nsj_hdr_sent = 0u;
            if (frame_done()) return 1u;
            nsj_wait = 1u;          /* nosig_poll() starts the next frame on time */
        } else {
            nsj_send_next();
        }
        return 0u;
    }

    if (ns_cur_y >= ns_total_rows()) {
        ns_cur_y = 0u;
        if (frame_done()) return 1u;
    }
    nosig_send_next_chunk();
    return 0u;
}
