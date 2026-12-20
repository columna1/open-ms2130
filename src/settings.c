/* SPDX-License-Identifier: MIT */
/* The guarded build compiles this file twice. The SDCC boot path uses
 * only the reader, with its own copy of the settings and flash geometry. */
#ifdef RESCUE_SETTINGS
#define settings_init rescue_settings_init
#define settings_get rescue_settings_get
#define settings_state rescue_settings_state
#define settings_slots_used rescue_settings_slots_used
#define settings_flash_capacity rescue_settings_flash_capacity
#define settings_crc16 rescue_settings_crc16
#define SETTINGS_STORAGE static
#else
#define SETTINGS_STORAGE
#endif
#include "settings.h"
#include "spi_flash.h"
#include "video.h"
#include "uvc.h"
#include "hdmirx.h"

/*
 * Persistent settings store: an append-only log of 16-byte records in one 4 KB sector.
 *
 *   [0]      magic 0x53 ('S')
 *   [1]      record format version (1)
 *   [2..13]  SETTINGS_NUM_FIELDS payload bytes, one per field, 0xFF = unset
 *   [14..15] CRC-16/CCITT-FALSE over bytes 0..13, little-endian
 *
 * The newest (highest slot) record with a good CRC wins. Each save programs the next
 * erased slot, so the sector is only erased once every 256 saves; a torn write just leaves
 * a bad-CRC slot that is skipped. Unset fields keep the compiled-in default, so a newer
 * firmware that adds fields still reads older records, and "reset" is just an all-unset
 * record (no erase needed).
 *
 * The sector sits at 0x10000, right above the largest image the 64 KB 8051 code space
 * allows (header + 0xFFCC + checksums = 0x10000). It is only used on flash parts of at
 * least 128 KB (JEDEC capacity byte >= 0x11): on a 64 KB part the address would wrap onto
 * the firmware image. HID op 0xFE (ms213x_flash -w) erases only the image block, so
 * settings survive reflashing; the mask ROM recovery loader still chip-erases.
 */

#define REC_LEN        16u
#define REC_SLOTS      (4096u / REC_LEN)
#define REC_MAGIC      0x53u
#define REC_VERSION    1u
#define REC_CRC_OFF    (2u + SETTINGS_NUM_FIELDS)

static __xdata uint8_t rec_buf[REC_LEN];
static __xdata uint8_t cur[SETTINGS_NUM_FIELDS];
static __xdata uint32_t rec_addr;

/* Debug state for ms2130_reg vidstat (see docs/DEVELOPMENT.md) */
SETTINGS_STORAGE __xdata uint8_t  settings_dbg_state;     /* SETTINGS_ST_* */
SETTINGS_STORAGE __xdata uint16_t settings_dbg_next_slot; /* first slot after the last programmed one (0..256) */
SETTINGS_STORAGE __xdata uint8_t  settings_dbg_erases;    /* sector erases since boot */
SETTINGS_STORAGE __xdata uint8_t  settings_dbg_write_errs;/* slots that failed read-back verify since boot */
SETTINGS_STORAGE __xdata uint8_t  settings_dbg_jedec[3];

uint16_t settings_crc16(uint16_t crc, const __xdata uint8_t *p, uint8_t n) {
    while (n--) {
        crc ^= (uint16_t)(*p++) << 8;
        for (uint8_t b = 0; b < 8u; b++) {
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static uint8_t rec_is_valid(void) {
    uint16_t crc;
    if (rec_buf[0] != REC_MAGIC || rec_buf[1] != REC_VERSION) return 0u;
    crc = settings_crc16(0xFFFFu, rec_buf, REC_CRC_OFF);
    return (rec_buf[REC_CRC_OFF] == (uint8_t)(crc & 0xFFu)
            && rec_buf[REC_CRC_OFF + 1u] == (uint8_t)(crc >> 8)) ? 1u : 0u;
}

static uint8_t rec_is_erased(void) {
    for (uint8_t i = 0; i < REC_LEN; i++) {
        if (rec_buf[i] != 0xFFu) return 0u;
    }
    return 1u;
}

static void read_slot(uint16_t slot) {
    rec_addr = SETTINGS_FLASH_ADDR + (uint32_t)slot * REC_LEN;
    spi_flash_read(rec_addr, rec_buf, REC_LEN);
}

#ifndef RESCUE_SETTINGS
void settings_apply(void) {
    if (cur[SETTING_LOW_LATENCY] != SETTINGS_UNSET) video_set_low_latency(cur[SETTING_LOW_LATENCY]);
    if (cur[SETTING_PILLARBOX] != SETTINGS_UNSET) uvc_set_pillarbox(cur[SETTING_PILLARBOX]);
    /* Always set: the policy variable isn't otherwise initialised (unset = HPD always high) */
    hdmirx_set_hpd_policy(cur[SETTING_HPD_ON_STREAM] == 1u ? HDMI_HPD_ON_STREAM : HDMI_HPD_ALWAYS);
    if (cur[SETTING_FIT] != SETTINGS_UNSET) video_set_fit(cur[SETTING_FIT]);
    if (cur[SETTING_FIRST_COPY] != SETTINGS_UNSET) video_set_first_copy(cur[SETTING_FIRST_COPY]);
}
#endif

void settings_init(void) {
    uint16_t slot;
    uint8_t i;

    for (i = 0; i < SETTINGS_NUM_FIELDS; i++) cur[i] = SETTINGS_UNSET;
    settings_dbg_next_slot = 0u;
    settings_dbg_erases = 0u;
    settings_dbg_write_errs = 0u;
    settings_dbg_state = SETTINGS_ST_DISABLED;

    spi_flash_read_jedec(settings_dbg_jedec);
    /* Need >= 128 KB (2^17); reject absent/odd answers (00/FF manufacturer, capacity > 2^31) */
    if (settings_dbg_jedec[0] == 0x00u || settings_dbg_jedec[0] == 0xFFu
        || settings_dbg_jedec[2] < 0x11u || settings_dbg_jedec[2] > 0x1Fu) {
        return;
    }

    settings_dbg_state = SETTINGS_ST_EMPTY;
    for (slot = 0; slot < REC_SLOTS; slot++) {
        read_slot(slot);
        if (rec_is_erased()) continue;
        settings_dbg_next_slot = (uint16_t)(slot + 1u);
        if (rec_is_valid()) {
            for (i = 0; i < SETTINGS_NUM_FIELDS; i++) cur[i] = rec_buf[2u + i];
            settings_dbg_state = SETTINGS_ST_LOADED;
        }
    }
}

#ifndef RESCUE_SETTINGS
/* Program cur[] into the next free slot (erasing the sector when full) and verify it. */
static uint8_t write_record(void) {
    uint8_t tries, i;
    uint16_t crc;

    for (tries = 0; tries < 3u; tries++) {
        if (settings_dbg_next_slot >= REC_SLOTS) {
            spi_flash_sector_erase(SETTINGS_FLASH_ADDR);
            settings_dbg_erases++;
            settings_dbg_next_slot = 0u;
        }
        /* Only program a slot that reads back fully erased (a torn earlier write or a
           failed verify may have left bits behind) */
        read_slot(settings_dbg_next_slot);
        if (!rec_is_erased()) {
            settings_dbg_next_slot++;
            continue;
        }
        rec_buf[0] = REC_MAGIC;
        rec_buf[1] = REC_VERSION;
        for (i = 0; i < SETTINGS_NUM_FIELDS; i++) rec_buf[2u + i] = cur[i];
        crc = settings_crc16(0xFFFFu, rec_buf, REC_CRC_OFF);
        rec_buf[REC_CRC_OFF] = (uint8_t)(crc & 0xFFu);
        rec_buf[REC_CRC_OFF + 1u] = (uint8_t)(crc >> 8);
        spi_flash_write_page(rec_addr, rec_buf, REC_LEN);
        settings_dbg_next_slot++;

        read_slot((uint16_t)(settings_dbg_next_slot - 1u));
        if (rec_is_valid()) {
            for (i = 0; i < SETTINGS_NUM_FIELDS; i++) {
                if (rec_buf[2u + i] != cur[i]) break;
            }
            if (i == SETTINGS_NUM_FIELDS) {
                settings_dbg_state = SETTINGS_ST_LOADED;
                return SETTINGS_OK;
            }
        }
        settings_dbg_write_errs++;
        /* Force an erase on the last try so a run of bad slots can't block saving */
        if (tries == 1u) settings_dbg_next_slot = REC_SLOTS;
    }
    return SETTINGS_ERR_WRITE;
}
#endif

uint8_t settings_get(uint8_t field) {
    return field < SETTINGS_NUM_FIELDS ? cur[field] : SETTINGS_UNSET;
}

#ifndef RESCUE_SETTINGS
uint8_t settings_set(uint8_t field, uint8_t val) {
    if (settings_dbg_state == SETTINGS_ST_DISABLED) return SETTINGS_ERR_DISABLED;
    if (field >= SETTINGS_NUM_FIELDS) return SETTINGS_ERR_FIELD;
    if (val != SETTINGS_UNSET) val = val ? 1u : 0u; /* every field so far is a boolean */
    if (cur[field] == val) return SETTINGS_OK; /* already saved: don't burn a slot */
    cur[field] = val;
    return write_record();
}

uint8_t settings_reset(void) {
    uint8_t i, any = 0u;
    if (settings_dbg_state == SETTINGS_ST_DISABLED) return SETTINGS_ERR_DISABLED;
    for (i = 0; i < SETTINGS_NUM_FIELDS; i++) {
        if (cur[i] != SETTINGS_UNSET) any = 1u;
        cur[i] = SETTINGS_UNSET;
    }
    if (!any) return SETTINGS_OK; /* nothing saved: don't burn a slot */
    return write_record();
}
#endif

uint8_t settings_state(void) {
    return settings_dbg_state;
}

uint16_t settings_slots_used(void) {
    return settings_dbg_next_slot;
}

uint8_t settings_flash_capacity(void) {
    return settings_dbg_jedec[2];
}
