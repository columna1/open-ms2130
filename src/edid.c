/* SPDX-License-Identifier: MIT */
#include <stddef.h>
#include "edid.h"
#include "usb_hid.h"
#include "hdmirx.h"
#include "settings.h"
#include "spi_flash.h"
#include "ms2130_regs.h"

/*
 * Saved EDID layout, in its own 4 KB sector so the settings log never erases it:
 *   EDID_FLASH_ADDR + 0x000  256 bytes EDID (checksums already fixed)
 *   EDID_FLASH_ADDR + 0x100  header: 'E' 'D' 'I' 'D', version 1, 0, CRC-16 of the 256 bytes (LE)
 * The header is programmed after the data, so a torn save leaves no valid header and the
 * built-in EDID is used. Clearing erases the sector.
 */
#define HDR_ADDR     (EDID_FLASH_ADDR + 0x100uL)
#define HDR_LEN      8u
#define HDR_VERSION  1u
#define CHUNK        16u

static __xdata uint8_t edid_buf[EDID_LEN];
static __xdata uint8_t hdr[HDR_LEN];
static __xdata uint8_t chunk[CHUNK];

/* Debug state for ms2130_reg vidstat (see docs/DEVELOPMENT.md) */
__xdata uint8_t edid_dbg_src;         /* EDID_SRC_* of the EDID in the DDC RAM */
__xdata uint8_t edid_dbg_saved;       /* 1 = a valid saved EDID is in flash */
__xdata uint8_t edid_dbg_last_result; /* EDID_* result of the last apply / clear */
__xdata uint8_t edid_dbg_applies;     /* applies since boot */

static uint8_t store_ok(void) {
    return settings_state() != SETTINGS_ST_DISABLED;
}

static uint16_t buf_crc(void) {
    uint16_t crc = 0xFFFFu;
    for (uint16_t off = 0; off < EDID_LEN; off += CHUNK) {
        crc = settings_crc16(crc, &edid_buf[off], CHUNK);
        usb_hid_drain_long();   /* the whole buffer in one go is too long for a video stream's events */
    }
    return crc;
}

/* CRC of the 256 saved bytes, read back from flash in small chunks */
static uint16_t flash_crc(void) {
    uint16_t crc = 0xFFFFu;
    for (uint16_t off = 0; off < EDID_LEN; off += CHUNK) {
        spi_flash_read(EDID_FLASH_ADDR + off, chunk, CHUNK);
        crc = settings_crc16(crc, chunk, CHUNK);
        usb_hid_drain_long();
    }
    return crc;
}

static uint8_t hdr_valid(void) {
    spi_flash_read(HDR_ADDR, hdr, HDR_LEN);
    return hdr[0] == 'E' && hdr[1] == 'D' && hdr[2] == 'I' && hdr[3] == 'D' && hdr[4] == HDR_VERSION;
}

static uint8_t hdr_erased(void) {
    spi_flash_read(HDR_ADDR, hdr, HDR_LEN);
    return spi_flash_is_filled(hdr, HDR_LEN, 0xFFu);
}

/* EDID 1.x header and at most one extension block (all the 256-byte RAM can serve) */
static uint8_t buf_valid(void) {
    if (edid_buf[0] != 0x00u || edid_buf[7] != 0x00u) return 0u;
    return spi_flash_is_filled(&edid_buf[1], 6u, 0xFFu) && edid_buf[126] <= 1u;
}

static void fix_checksums(void) {
    uint8_t s0 = 0u, s1 = 0u;
    for (uint8_t i = 0; i < 127u; i++) {
        s0 = (uint8_t)(s0 + edid_buf[i]);
        s1 = (uint8_t)(s1 + edid_buf[128u + i]);
    }
    edid_buf[127] = (uint8_t)(0u - s0);
    edid_buf[255] = (uint8_t)(0u - s1);
}

const __xdata uint8_t *edid_init(void) {
    edid_dbg_src = EDID_SRC_BUILTIN;
    edid_dbg_saved = 0u;
    edid_dbg_last_result = EDID_OK;
    edid_dbg_applies = 0u;

    if (!store_ok() || !hdr_valid()) return NULL;
    spi_flash_read(EDID_FLASH_ADDR, edid_buf, EDID_LEN);
    if (buf_crc() != LE16(&hdr[6]) || !buf_valid()) return NULL;
    edid_dbg_saved = 1u;
    edid_dbg_src = EDID_SRC_SAVED;
    return edid_buf;
}

void edid_stage(uint8_t off, const __xdata uint8_t *src, uint8_t n) {
    while (n--) {
        edid_buf[off] = *src++;
        if (++off == 0u) break; /* clamp at the end of the 256-byte buffer */
    }
}

uint8_t edid_staged_byte(uint8_t off) {
    return edid_buf[off];
}

uint8_t edid_clear_saved(void) {
    if (!store_ok()) return EDID_ERR_DISABLED;
    if (!hdr_erased()) {
        spi_flash_sector_erase(EDID_FLASH_ADDR);
        if (!hdr_erased()) return EDID_ERR_WRITE;
    }
    edid_dbg_saved = 0u;
    return EDID_OK;
}

static uint8_t save(void) {
    uint16_t crc = buf_crc();

    if (!store_ok()) return EDID_ERR_DISABLED;
    for (uint8_t tries = 0; tries < 2u; tries++) {
        spi_flash_sector_erase(EDID_FLASH_ADDR);
        edid_dbg_saved = 0u;
        spi_flash_write_page(EDID_FLASH_ADDR, edid_buf, EDID_LEN);
        if (flash_crc() != crc) continue;
        hdr[0] = 'E'; hdr[1] = 'D'; hdr[2] = 'I'; hdr[3] = 'D';
        hdr[4] = HDR_VERSION;
        hdr[5] = 0u;
        LE16(&hdr[6]) = crc;
        spi_flash_write_page(HDR_ADDR, hdr, HDR_LEN);
        if (hdr_valid() && LE16(&hdr[6]) == crc) {
            edid_dbg_saved = 1u;
            return EDID_OK;
        }
    }
    return EDID_ERR_WRITE;
}

uint8_t edid_apply(uint8_t flags) {
    uint8_t res = EDID_OK;

    if (flags & EDID_APPLY_DEFAULT) {
        hdmirx_set_edid(NULL);
        edid_dbg_src = EDID_SRC_BUILTIN;
        if (flags & EDID_APPLY_SAVE) res = edid_clear_saved();
    } else if (!buf_valid()) {
        res = EDID_ERR_INVALID;
    } else {
        fix_checksums();
        hdmirx_set_edid(edid_buf);
        edid_dbg_src = EDID_SRC_UPLOADED;
        if (flags & EDID_APPLY_SAVE) res = save();
    }
    edid_dbg_applies++;
    edid_dbg_last_result = res;
    return res;
}

#ifdef BOARD_MS2131
void edid_apply_monitor(const __xdata uint8_t *src) {
    if (edid_dbg_src == EDID_SRC_UPLOADED || edid_dbg_src == EDID_SRC_SAVED) return;
    hdmirx_set_edid(src);
    edid_dbg_src = EDID_SRC_MONITOR;
}
#endif

uint8_t edid_live_source(void) {
    return edid_dbg_src;
}

uint8_t edid_has_saved(void) {
    return edid_dbg_saved;
}

uint8_t edid_last_result(void) {
    return edid_dbg_last_result;
}
