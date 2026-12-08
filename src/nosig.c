/* SPDX-License-Identifier: MIT */
#include "nosig.h"
#include "dwc3.h"
#include "usb_hid.h"
#include "ms2130_regs.h"

/*
 * DWC3 SRAM layout while in NO SIGNAL mode (0x0000..0xE1BF, safely below Audio 0xF000):
 *   0x0000 .. 0x3C0F : BUF_BG4    (12 B hdr + 4 solid dark-slate rows = 15,372 B @ 1080p)
 *   0x3C10 .. 0xA57F : BUF_ROW[7] (7 x (12 B hdr + 1 text row), stride 0x0F10 = 3,856 B)
 *   0xA580 .. 0xE1BF : BUF_IND[4] (4 x (12 B hdr + 1 indicator row), stride 0x0F10 = 3,856 B)
 */
#define NOSIG_BUF_BG4        0x0000u
#define NOSIG_ROW_STRIDE     0x0F10u
#define NOSIG_BUF_ROW_BASE   0x3C10u
#define NOSIG_BUF_IND_BASE   0xA580u

/* YUYV macro-pixels (2 pixels = 4 bytes LE: Y0 | U<<8 | Y1<<16 | V<<24) */
#define YUYV_BG      0x7E168216uL /* Deep charcoal-slate (Y=22, U=130, V=126) */
#define YUYV_TEXT    0x80DC80DCuL /* Crisp off-white     (Y=220, U=128, V=128) */
#define YUYV_DOT_DIM 0x7C308430uL /* Muted slate dot     (Y=48, U=132, V=124) */
#define YUYV_DOT_LIT 0x64A0A0A0uL /* Soft cyan-teal dot  (Y=160, U=160, V=100) */

/* 5x7 bitmap font for "NO SIGNAL" (indices: 0=' ', 1='N', 2='O', 3='S', 4='I', 5='G', 6='A', 7='L') */
static const __code uint8_t font5x7[8][7] = {
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }, /* 0: ' ' */
    { 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 }, /* 1: 'N' */
    { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, /* 2: 'O' */
    { 0x0E, 0x11, 0x10, 0x0E, 0x01, 0x11, 0x0E }, /* 3: 'S' */
    { 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E }, /* 4: 'I' */
    { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0E }, /* 5: 'G' */
    { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 }, /* 6: 'A' */
    { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F }, /* 7: 'L' */
};

/* "NO SIGNAL" = 9 glyph indices */
static const __code uint8_t msg_glyphs[9] = { 1, 2, 0, 3, 4, 5, 1, 6, 7 };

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

/* Frame scanout state (row cursor 0..ns_height) */
static __xdata uint16_t ns_cur_y = 0;
static __xdata uint16_t ns_text_y0 = 468u;
static __xdata uint16_t ns_text_y1 = 552u;
static __xdata uint16_t ns_ind_y0  = 576u;
static __xdata uint16_t ns_ind_y1  = 588u;
static __xdata uint8_t  ns_scale   = 12u;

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

/*
 * Pre-render all static rows into DWC3 SRAM once for the active width (1920 or 1280).
 * Calls usb_hid_poll() between rows so USB EP0/HID/Audio stay completely responsive.
 */
static void nosig_render_sram(uint16_t width) {
    uint16_t row_words = width >> 1; /* 2 pixels per 32-bit YUYV word */
    uint8_t  scale     = (width == 1920u) ? 12u : 8u;
    uint16_t text_w    = (uint16_t)(53u * scale);
    uint16_t text_x0   = (width - text_w) >> 1;
    uint16_t seg_w     = (width == 1920u) ? 48u : 32u;
    uint16_t seg_gap   = (width == 1920u) ? 24u : 16u;
    uint16_t ind_tot_w = (uint16_t)(4u * seg_w + 3u * seg_gap);
    uint16_t ind_x0    = (width - ind_tot_w) >> 1;

    /* 1. Fill BUF_BG4 (4 solid dark-slate rows) */
    write_uvc_hdr(NOSIG_BUF_BG4, 0x80u);
    for (uint8_t r = 0; r < 4u; r++) {
        uint16_t dst = (uint16_t)(NOSIG_BUF_BG4 + 12u + (uint16_t)r * (width << 1));
        fill_solid_words(dst, row_words, YUYV_BG);
        usb_hid_poll();
    }

    /* 2. Render 7 bitmap font rows for centered "NO SIGNAL" */
    for (uint8_t fr = 0; fr < 7u; fr++) {
        uint16_t buf = (uint16_t)(NOSIG_BUF_ROW_BASE + (uint16_t)fr * NOSIG_ROW_STRIDE);
        uint16_t pix = (uint16_t)(buf + 12u);
        uint16_t x   = text_x0;

        write_uvc_hdr(buf, 0x80u);
        fill_solid_words(pix, row_words, YUYV_BG);

        for (uint8_t ci = 0; ci < 9u; ci++) {
            uint8_t bits = font5x7[msg_glyphs[ci]][fr];
            for (uint8_t col = 0; col < 5u; col++) {
                if (bits & (uint8_t)(0x10u >> col)) {
                    uint16_t w_off = x >> 1;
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
        uint16_t buf = (uint16_t)(NOSIG_BUF_IND_BASE + (uint16_t)p * NOSIG_ROW_STRIDE);
        uint16_t pix = (uint16_t)(buf + 12u);
        uint16_t x   = ind_x0;

        write_uvc_hdr(buf, 0x80u);
        fill_solid_words(pix, row_words, YUYV_BG);

        for (uint8_t s = 0; s < 4u; s++) {
            uint32_t color = (s == p) ? YUYV_DOT_LIT : YUYV_DOT_DIM;
            fill_solid_words((uint16_t)(pix + ((x >> 1) << 2)), seg_w >> 1, color);
            x = (uint16_t)(x + seg_w + seg_gap);
        }
        usb_hid_poll();
    }

    ns_rendered_w = width;
}

static void nosig_send_next_chunk(void) {
    uint16_t buf_addr;
    uint16_t pkt_len;
    uint16_t rows_this;
    uint8_t  flags = (uint8_t)(0x80u | ns_fid);

    if (!ns_active) return;

    if (ns_cur_y >= ns_text_y0 && ns_cur_y < ns_text_y1) {
        uint8_t fr = (uint8_t)((ns_cur_y - ns_text_y0) / ns_scale);
        buf_addr = (uint16_t)(NOSIG_BUF_ROW_BASE + (uint16_t)fr * NOSIG_ROW_STRIDE);
        rows_this = 1u;
    } else if (ns_cur_y >= ns_ind_y0 && ns_cur_y < ns_ind_y1) {
        uint8_t phase = anim_seq[ns_anim_idx];
        buf_addr = (uint16_t)(NOSIG_BUF_IND_BASE + (uint16_t)phase * NOSIG_ROW_STRIDE);
        rows_this = 1u;
    } else {
        buf_addr = NOSIG_BUF_BG4;
        rows_this = 4u;
    }

    ns_cur_y = (uint16_t)(ns_cur_y + rows_this);
    if (ns_cur_y >= ns_height) {
        flags |= 0x02u; /* UVC EOF on final payload of frame */
    }

    pkt_len = (uint16_t)(12u + rows_this * (ns_width << 1));
    dwc3_mem_write32(buf_addr, 0x0000000CuL | ((uint32_t)flags << 8));
    dwc3_ep_bulk_in_start(DWC3_EP_BULK_IN_NUM, buf_addr, pkt_len);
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

void nosig_stream_start(uint16_t width, uint16_t height) {
    ns_width = width;
    ns_height = height;
    ns_aborted = 0u;
    ns_handover_req = 0u;

    if (width == 1920u) {
        ns_scale   = 12u;
        ns_text_y0 = 468u;
        ns_text_y1 = 552u;
        ns_ind_y0  = 576u;
        ns_ind_y1  = 588u;
    } else if (width == 1280u) {
        ns_scale   = 8u;
        ns_text_y0 = 308u;
        ns_text_y1 = 364u;
        ns_ind_y0  = 384u;
        ns_ind_y1  = 392u;
    } else if (width == 1024u) {
        ns_scale   = 6u;
        ns_text_y0 = 342u;
        ns_text_y1 = 384u;
        ns_ind_y0  = 402u;
        ns_ind_y1  = 408u;
    } else {
        ns_scale   = 4u;
        ns_text_y0 = 212u;
        ns_text_y1 = 240u;
        ns_ind_y0  = 252u;
        ns_ind_y1  = 256u;
    }

    /* Ensure hardware video packetizer is off while CPU owns DWC3 SRAM */
    xdata_write(REG_VID_PKT_CTRL, VID_PKT_STOP);

    if (ns_rendered_w != width) {
        nosig_render_sram(width);
    }

    /* Stream may have been stopped by CLEAR_FEATURE during usb_hid_poll() in render */
    if (ns_aborted) return;

    ns_active = 1u;
    ns_cur_y = 0u;
    nosig_send_next_chunk();
}

void nosig_stream_stop(void) {
    ns_active = 0u;
    ns_aborted = 1u;
    ns_handover_req = 0u;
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
