/* SPDX-License-Identifier: MIT */
#include "settings.h"
#include "spi_flash.h"
#include "ms2130_regs.h"
#include "video.h"
#include "uvc.h"
#include "hdmirx.h"
#ifdef HAS_HDMI_OUT
#include "hdmitx.h"
#endif
#ifdef HAS_CODEC
#include "codec.h"
#endif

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
 * a bad-CRC slot that is skipped. Not safe against a power cut is the save that finds the
 * sector full: it erases the only copy first, and until the new record is in (tens of ms, up
 * to ~300) the flash holds no record, so a card unplugged then starts with the built-in defaults.
 * Unset fields keep the compiled-in default, so a newer firmware that adds fields still reads
 * older records, and "reset" is just an all-unset record (no erase needed).
 *
 * Reject parts too small for both data sectors to avoid wrapping onto code.
 * See settings.h for the per-board image reservation and JEDEC capacity.
 */

#define REC_LEN        16u
#define REC_SLOTS      (4096u / REC_LEN)
#define REC_MAGIC      0x53u
#define REC_VERSION    1u
#define REC_CRC_OFF    (2u + SETTINGS_NUM_FIELDS)

static __xdata uint8_t rec_buf[REC_LEN];
static __xdata uint8_t cur[SETTINGS_NUM_FIELDS];
static __xdata uint8_t want[SETTINGS_NUM_FIELDS]; /* what write_record() saves */
static __xdata uint8_t unsaved; /* a save failed: the flash may not hold cur[] */
static __xdata uint32_t rec_addr;

/* Debug state for ms2130_reg vidstat (see docs/DEVELOPMENT.md) */
__xdata uint8_t  settings_dbg_state;     /* SETTINGS_ST_* */
__xdata uint16_t settings_dbg_next_slot; /* first slot after the last programmed one (0..256) */
__xdata uint8_t  settings_dbg_erases;    /* sector erases since boot */
__xdata uint8_t  settings_dbg_write_errs;/* slots that failed read-back verify since boot */
__xdata uint8_t  settings_dbg_jedec[3];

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
    if (rec_buf[0] != REC_MAGIC || rec_buf[1] != REC_VERSION) return 0u;
    return LE16(&rec_buf[REC_CRC_OFF]) == settings_crc16(0xFFFFu, rec_buf, REC_CRC_OFF) ? 1u : 0u;
}

static uint8_t rec_is_erased(void) {
    return spi_flash_is_filled(rec_buf, REC_LEN, 0xFFu);
}

static void read_slot(uint16_t slot) {
    rec_addr = SETTINGS_FLASH_ADDR + (uint32_t)slot * REC_LEN;
    spi_flash_read(rec_addr, rec_buf, REC_LEN);
}

void settings_apply(void) {
#ifndef BOARD_MS2130S   /* its video driver doesn't have it */
    if (cur[SETTING_LOW_LATENCY] != SETTINGS_UNSET) video_set_latency(cur[SETTING_LOW_LATENCY]);
#endif
    if (cur[SETTING_PILLARBOX] != SETTINGS_UNSET) uvc_set_pillarbox(cur[SETTING_PILLARBOX]);
    /* Always set: the policy variable isn't otherwise initialised (unset = HPD always high) */
    hdmirx_set_hpd_policy(cur[SETTING_HPD_ON_STREAM] == 1u ? HDMI_HPD_ON_STREAM : HDMI_HPD_ALWAYS);
#ifndef BOARD_MS2130S
    if (cur[SETTING_FIT] != SETTINGS_UNSET) video_set_fit(cur[SETTING_FIT]);
    if (cur[SETTING_FIRST_COPY] != SETTINGS_UNSET) video_set_first_copy(cur[SETTING_FIRST_COPY]);
    /* SETTING_FAST_SDRAM: video_init() has read it, the boot test needs it */
    if (cur[SETTING_FAST_USB] != SETTINGS_UNSET) video_set_fast_usb(cur[SETTING_FAST_USB]);
#endif
#ifdef HAS_HDMI_OUT
    if (cur[SETTING_HDR] != SETTINGS_UNSET) hdmitx_set_hdr(cur[SETTING_HDR]);
#endif
#ifdef HAS_CODEC
    if (cur[SETTING_OUT_LEVEL] != SETTINGS_UNSET) codec_set_out_level(cur[SETTING_OUT_LEVEL]);
#endif
#ifdef BOARD_MS2131S
    if (cur[SETTING_LINE_IN] != SETTINGS_UNSET) codec_set_line_in(cur[SETTING_LINE_IN]);
#endif
}

void settings_init(void) {
    uint16_t slot;
    uint8_t i;

    for (i = 0; i < SETTINGS_NUM_FIELDS; i++) cur[i] = SETTINGS_UNSET;
    settings_dbg_next_slot = 0u;
    settings_dbg_erases = 0u;
    settings_dbg_write_errs = 0u;
    unsaved = 0u;
    settings_dbg_state = SETTINGS_ST_DISABLED;

    spi_flash_read_jedec(settings_dbg_jedec);
    /* Reject absent/odd answers (00/FF manufacturer, capacity > 2^31) */
    if (settings_dbg_jedec[0] == 0x00u || settings_dbg_jedec[0] == 0xFFu
        || settings_dbg_jedec[2] < SETTINGS_MIN_CAPACITY || settings_dbg_jedec[2] > 0x1Fu) {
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

/* Program want[] into the next free slot (erasing the sector when full) and verify it.
   cur[] only takes it over once it is in the flash. After a failure cur[] keeps every
   field (the last try may have erased the sector), and the next request writes for sure. */
static uint8_t write_record(void) {
    uint8_t tries, i;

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
        for (i = 0; i < SETTINGS_NUM_FIELDS; i++) rec_buf[2u + i] = want[i];
        LE16(&rec_buf[REC_CRC_OFF]) = settings_crc16(0xFFFFu, rec_buf, REC_CRC_OFF);
        spi_flash_write_page(rec_addr, rec_buf, REC_LEN);
        settings_dbg_next_slot++;

        read_slot((uint16_t)(settings_dbg_next_slot - 1u));
        if (rec_is_valid()) {
            for (i = 0; i < SETTINGS_NUM_FIELDS; i++) {
                if (rec_buf[2u + i] != want[i]) break;
            }
            if (i == SETTINGS_NUM_FIELDS) {
                for (i = 0; i < SETTINGS_NUM_FIELDS; i++) cur[i] = want[i];
                unsaved = 0u;
                settings_dbg_state = SETTINGS_ST_LOADED;
                return SETTINGS_OK;
            }
        }
        settings_dbg_write_errs++;
        /* Force an erase on the last try so a run of bad slots can't block saving */
        if (tries == 1u) settings_dbg_next_slot = REC_SLOTS;
    }
    unsaved = 1u;
    return SETTINGS_ERR_WRITE;
}

uint8_t settings_get(uint8_t field) {
    return field < SETTINGS_NUM_FIELDS ? cur[field] : SETTINGS_UNSET;
}

uint8_t settings_set(uint8_t field, uint8_t val) {
    uint8_t i;
    if (settings_dbg_state == SETTINGS_ST_DISABLED) return SETTINGS_ERR_DISABLED;
    if (field >= SETTINGS_NUM_FIELDS) return SETTINGS_ERR_FIELD;
#ifdef HAS_CODEC
    if (field != SETTING_OUT_LEVEL)
#endif
    if (val != SETTINGS_UNSET && !(field == SETTING_LOW_LATENCY && val == VID_LAT_EXTREME)
        && !(field == SETTING_PILLARBOX && val <= VID_ASPECT_MAX))
        val = val ? 1u : 0u;
    if (cur[field] == val && !unsaved) return SETTINGS_OK; /* already saved: don't burn a slot */
    for (i = 0; i < SETTINGS_NUM_FIELDS; i++) want[i] = cur[i];
    want[field] = val;
    return write_record();
}

uint8_t settings_reset(void) {
    uint8_t i, any = unsaved;
    if (settings_dbg_state == SETTINGS_ST_DISABLED) return SETTINGS_ERR_DISABLED;
    for (i = 0; i < SETTINGS_NUM_FIELDS; i++) {
        if (cur[i] != SETTINGS_UNSET) any = 1u;
        want[i] = SETTINGS_UNSET;
    }
    if (!any) return SETTINGS_OK; /* nothing saved: don't burn a slot */
    return write_record();
}

uint8_t settings_state(void) {
    return settings_dbg_state;
}

uint16_t settings_slots_used(void) {
    return settings_dbg_next_slot;
}

uint8_t settings_flash_capacity(void) {
    return settings_dbg_jedec[2];
}
