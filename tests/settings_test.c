/* SPDX-License-Identifier: MIT */
/* Host test for src/settings.c: a simulated SPI flash that can refuse to program or erase,
   or read back wrong, and lose its power in the middle of either */
#include <setjmp.h>
#include "test_common.h"


#include "../src/settings.h"

/* --- the simulated flash --- */
static uint8_t flash[0x20000], capacity = 0x14;
static uint8_t no_program, no_erase, bad_readback;
static int programs, erases;
static int power_left = -1;     /* bytes to program (an erase counts as one) until the power goes; -1 = it stays */
static jmp_buf power_cut;

void spi_flash_read(uint32_t addr, uint8_t *buf, uint16_t len) {
    memcpy(buf, flash + addr, len);
    if (bad_readback && buf[0] != 0xFF) buf[len - 1] ^= 1; /* a programmed record reads back wrong */
}
void spi_flash_write_page(uint32_t addr, const uint8_t *buf, uint16_t len) {
    programs++;
    if (no_program) return;
    while (len--) {
        if (power_left >= 0 && power_left-- == 0) longjmp(power_cut, 1);
        flash[addr++] &= *buf++;
    }
}
void spi_flash_sector_erase(uint32_t addr) {
    erases++;
    if (!no_erase) memset(flash + (addr & ~0xFFFuL), 0xFF, 4096);
    if (power_left >= 0 && power_left-- == 0) longjmp(power_cut, 1);   /* the erase itself was done */
}
void spi_flash_read_jedec(uint8_t *id) { id[0] = 0x5E; id[1] = 0x60; id[2] = capacity; }
uint8_t spi_flash_is_filled(const uint8_t *buf, uint8_t len, uint8_t v) {
    while (len--) if (*buf++ != v) return 0u;
    return 1u;
}

/* --- stand-ins for the setters settings_apply() calls: the value each one got, NOT_SET = not called --- */
#define NOT_SET 0xEEu
static uint8_t set_latency, set_fit, set_first_copy, set_fast_usb, set_pillarbox, set_hpd, set_hdr, set_level;
void video_set_latency(uint8_t v) { set_latency = v; }
void video_set_fit(uint8_t v) { set_fit = v; }
void video_set_first_copy(uint8_t v) { set_first_copy = v; }
void video_set_fast_usb(uint8_t v) { set_fast_usb = v; }
void uvc_set_pillarbox(uint8_t v) { set_pillarbox = v; }
void hdmirx_set_hpd_policy(uint8_t v) { set_hpd = v; }
void hdmitx_set_hdr(uint8_t v) { set_hdr = v; }
void codec_set_out_level(uint8_t v) { set_level = v; }

#include "../src/settings.c"

/* The output level keeps its full range only where there is a codec */
#ifdef BOARD_MS2131
#define LEVEL_60 0x60
#else
#define LEVEL_60 1
#endif

/* A replug: the start-up code clears the RAM, then settings_init() reads the flash */
static void replug(void) {
    settings_dbg_state = SETTINGS_ST_DISABLED;
    settings_dbg_next_slot = 0;
    settings_dbg_erases = settings_dbg_write_errs = unsaved = 0;
    settings_init();
}

/* A new, blank card */
static void blank(void) {
    memset(flash, 0xFF, sizeof flash);
    no_program = no_erase = bad_readback = 0;
    capacity = 0x14;
    replug();
    programs = erases = 0;
}

/* What settings_get() says now must be what a replug would load */
static void check_ram_is_flash(void) {
    uint8_t now[SETTINGS_NUM_FIELDS];
    for (uint8_t i = 0; i < SETTINGS_NUM_FIELDS; i++) now[i] = settings_get(i);
    replug();
    for (uint8_t i = 0; i < SETTINGS_NUM_FIELDS; i++) CHECK(settings_get(i) == now[i]);
}

static void test_save_and_load(void) {
    blank();
    CHECK(settings_state() == SETTINGS_ST_EMPTY && settings_slots_used() == 0);
    CHECK(settings_set(SETTING_PILLARBOX, 0) == SETTINGS_OK && programs == 1);
    CHECK(settings_set(SETTING_PILLARBOX, 0) == SETTINGS_OK && programs == 1); /* already saved */
    CHECK(settings_set(SETTING_OUT_LEVEL, 0x60) == SETTINGS_OK);
    replug();
    CHECK(settings_state() == SETTINGS_ST_LOADED && settings_slots_used() == 2);
    CHECK(settings_get(SETTING_PILLARBOX) == 0 && settings_get(SETTING_OUT_LEVEL) == LEVEL_60);
    CHECK(settings_get(SETTING_FIT) == SETTINGS_UNSET);
    CHECK(settings_reset() == SETTINGS_OK);
    replug();
    CHECK(settings_get(SETTING_PILLARBOX) == SETTINGS_UNSET && settings_slots_used() == 3);
}

/* Write-protected flash: every try fails, the old value stays, and a later try really writes */
static void test_failed_set(void) {
    blank();
    CHECK(settings_set(SETTING_PILLARBOX, 1) == SETTINGS_OK);
    no_program = no_erase = 1;
    CHECK(settings_set(SETTING_PILLARBOX, 0) == SETTINGS_ERR_WRITE);
    CHECK(settings_get(SETTING_PILLARBOX) == 1);
    CHECK(settings_set(SETTING_PILLARBOX, 0) == SETTINGS_ERR_WRITE);
    CHECK(settings_state() == SETTINGS_ST_LOADED);
    check_ram_is_flash();
    no_program = no_erase = 0;
    programs = 0;
    CHECK(settings_set(SETTING_PILLARBOX, 0) == SETTINGS_OK && programs == 1);
    replug();
    CHECK(settings_get(SETTING_PILLARBOX) == 0);
}

static void test_failed_reset(void) {
    blank();
    CHECK(settings_set(SETTING_FORCE_USB2, 1) == SETTINGS_OK);
    no_program = no_erase = 1;
    CHECK(settings_reset() == SETTINGS_ERR_WRITE);
    CHECK(settings_get(SETTING_FORCE_USB2) == 1);
    CHECK(settings_reset() == SETTINGS_ERR_WRITE);
    CHECK(settings_get(SETTING_FORCE_USB2) == 1);
    check_ram_is_flash();
    no_program = no_erase = 0;
    programs = 0;
    CHECK(settings_reset() == SETTINGS_OK && programs == 1);
    replug();
    CHECK(settings_get(SETTING_FORCE_USB2) == SETTINGS_UNSET);
}

/* Programming fails but the erase of the last try works: the flash is empty now, the card
   still has every field, and the next save that works puts them all back */
static void test_failed_set_after_erase(void) {
    blank();
    CHECK(settings_set(SETTING_FORCE_USB2, 1) == SETTINGS_OK);
    CHECK(settings_set(SETTING_OUT_LEVEL, 0x60) == SETTINGS_OK);
    no_program = 1;
    CHECK(settings_set(SETTING_PILLARBOX, 0) == SETTINGS_ERR_WRITE && erases == 1);
    CHECK(settings_get(SETTING_FORCE_USB2) == 1 && settings_get(SETTING_OUT_LEVEL) == LEVEL_60);
    CHECK(settings_get(SETTING_PILLARBOX) == SETTINGS_UNSET);
    no_program = 0;
    CHECK(settings_set(SETTING_PILLARBOX, 0) == SETTINGS_OK);
    replug();
    CHECK(settings_get(SETTING_PILLARBOX) == 0);
    CHECK(settings_get(SETTING_FORCE_USB2) == 1 && settings_get(SETTING_OUT_LEVEL) == LEVEL_60);
}

/* After such a failure a save of a value the card already has is no shortcut: it writes */
static void test_same_value_after_erase(void) {
    blank();
    CHECK(settings_set(SETTING_FORCE_USB2, 1) == SETTINGS_OK);
    no_program = 1;
    CHECK(settings_set(SETTING_PILLARBOX, 0) == SETTINGS_ERR_WRITE && erases == 1);
    no_program = 0;
    programs = 0;
    CHECK(settings_set(SETTING_FORCE_USB2, 1) == SETTINGS_OK && programs == 1);
    CHECK(settings_set(SETTING_FORCE_USB2, 1) == SETTINGS_OK && programs == 1); /* saved now */
    replug();
    CHECK(settings_get(SETTING_FORCE_USB2) == 1 && settings_get(SETTING_PILLARBOX) == SETTINGS_UNSET);
}

static void test_failed_reset_after_erase(void) {
    blank();
    CHECK(settings_set(SETTING_FORCE_USB2, 1) == SETTINGS_OK);
    no_program = 1;
    CHECK(settings_reset() == SETTINGS_ERR_WRITE && erases == 1);
    CHECK(settings_get(SETTING_FORCE_USB2) == 1);
    no_program = 0;
    CHECK(settings_set(SETTING_PILLARBOX, 0) == SETTINGS_OK);
    replug();
    CHECK(settings_get(SETTING_FORCE_USB2) == 1 && settings_get(SETTING_PILLARBOX) == 0);
}

/* The records are programmed but read back wrong, so the save is reported as failed while the
   flash has the new value: a reset must still write, although the card has nothing set */
static void test_reset_after_bad_readback(void) {
    blank();
    bad_readback = 1;
    CHECK(settings_set(SETTING_FORCE_USB2, 1) == SETTINGS_ERR_WRITE);
    CHECK(settings_get(SETTING_FORCE_USB2) == SETTINGS_UNSET);
    bad_readback = 0;
    programs = 0;
    CHECK(settings_reset() == SETTINGS_OK && programs == 1);
    CHECK(settings_reset() == SETTINGS_OK && programs == 1);
    replug();
    CHECK(settings_get(SETTING_FORCE_USB2) == SETTINGS_UNSET);
}

/* The sector is erased once it is full, and the newest values are in the first record after it */
static void test_full_sector(void) {
    blank();
    CHECK(settings_set(SETTING_FORCE_USB2, 1) == SETTINGS_OK);
    for (int i = 0; i < 255; i++) CHECK(settings_set(SETTING_PILLARBOX, (uint8_t)(i & 1)) == SETTINGS_OK);
    CHECK(settings_slots_used() == 256 && erases == 0);
    CHECK(settings_set(SETTING_FIT, 0) == SETTINGS_OK && erases == 1);
    replug();
    CHECK(settings_slots_used() == 1 && settings_get(SETTING_FORCE_USB2) == 1 && settings_get(SETTING_FIT) == 0);
}

/* settings_set() with the power lost after `bytes` bytes (0: before the first). Returns 1 if it was lost */
static int set_until_cut(uint8_t field, uint8_t val, int bytes) {
    power_left = bytes;
    if (setjmp(power_cut)) {
        power_left = -1;
        replug();                    /* the replug */
        return 1;
    }
    CHECK(settings_set(field, val) == SETTINGS_OK);
    power_left = -1;
    replug();
    return 0;
}

/* Unplugged during a save: the card comes back with the old values or the new ones, the torn record is
   skipped, and the next save works */
static void test_power_cut(void) {
    for (int bytes = 0; bytes <= 16; bytes++) {
        blank();
        CHECK(settings_set(SETTING_FORCE_USB2, 1) == SETTINGS_OK && settings_set(SETTING_PILLARBOX, 1) == SETTINGS_OK);
        CHECK(set_until_cut(SETTING_PILLARBOX, 0, bytes) == (bytes < 16));
        CHECK(settings_state() == SETTINGS_ST_LOADED && settings_get(SETTING_FORCE_USB2) == 1);
        CHECK(settings_get(SETTING_PILLARBOX) == (bytes < 16 ? 1 : 0));
        CHECK(settings_set(SETTING_FIT, 0) == SETTINGS_OK);
        replug();
        CHECK(settings_get(SETTING_FORCE_USB2) == 1 && settings_get(SETTING_FIT) == 0);
        CHECK(settings_get(SETTING_PILLARBOX) == (bytes < 16 ? 1 : 0));
    }
}

/* The one save that is not safe, known and documented (settings.c): with all 256 records used the sector
   is erased first, and until the new record is whole the flash holds none. Unplugged then, the card
   starts with the built-in defaults. Before the erase the old values are still there */
static void test_power_cut_full_sector(void) {
    for (int bytes = -1; bytes <= 17; bytes++) {   /* -1: before the erase; 0..16: erased + 0, 0..15 record bytes; 17: whole */
        blank();
        CHECK(settings_set(SETTING_FORCE_USB2, 1) == SETTINGS_OK);
        for (int i = 0; i < 255; i++) CHECK(settings_set(SETTING_PILLARBOX, (uint8_t)(i & 1)) == SETTINGS_OK);
        CHECK(settings_slots_used() == 256 && settings_get(SETTING_PILLARBOX) == 0);
        if (bytes < 0) {
            replug();
            CHECK(settings_get(SETTING_FORCE_USB2) == 1 && settings_get(SETTING_PILLARBOX) == 0);
            continue;
        }
        if (set_until_cut(SETTING_FIT, 0, bytes)) {
            CHECK(bytes <= 16 && settings_state() == SETTINGS_ST_EMPTY);
            for (uint8_t i = 0; i < SETTINGS_NUM_FIELDS; i++) CHECK(settings_get(i) == SETTINGS_UNSET);
        } else {
            CHECK(bytes == 17 && settings_state() == SETTINGS_ST_LOADED);
            CHECK(settings_get(SETTING_FORCE_USB2) == 1 && settings_get(SETTING_PILLARBOX) == 0 && settings_get(SETTING_FIT) == 0);
        }
    }
}

/* A 64 KB flash has no room for the store: nothing is read, programmed or erased */
static void test_disabled(void) {
    blank();
    capacity = 0x10;
    replug();
    CHECK(settings_state() == SETTINGS_ST_DISABLED);
    CHECK(settings_set(SETTING_PILLARBOX, 0) == SETTINGS_ERR_DISABLED);
    CHECK(settings_reset() == SETTINGS_ERR_DISABLED);
    CHECK(settings_get(SETTING_PILLARBOX) == SETTINGS_UNSET && programs == 0 && erases == 0);
}

/* Extreme survives a reload, boolean clock settings still clamp to 1 */
static void test_latency_values(void) {
    blank();
    CHECK(settings_set(SETTING_LOW_LATENCY, 2) == SETTINGS_OK && settings_set(SETTING_FAST_USB, 2) == SETTINGS_OK);
    replug();
    CHECK(settings_get(SETTING_LOW_LATENCY) == 2 && settings_get(SETTING_FAST_USB) == 1);
    CHECK(settings_set(SETTING_LOW_LATENCY, 7) == SETTINGS_OK && settings_get(SETTING_LOW_LATENCY) == 1);
    CHECK(settings_set(SETTING_LOW_LATENCY, 0) == SETTINGS_OK && settings_get(SETTING_LOW_LATENCY) == 0);
}

/* settings_apply() at boot: every saved field reaches its setter with the saved value, and one that isn't
   saved leaves the firmware's default alone. fast-sdram has no setter: video_init() reads it for the boot test */
static void apply(void) {
    set_latency = set_fit = set_first_copy = set_fast_usb = set_pillarbox = set_hpd = set_hdr = set_level = NOT_SET;
    replug();
    settings_apply();
}
static void test_apply(void) {
    blank();
    apply();
    CHECK(set_latency == NOT_SET && set_fit == NOT_SET && set_first_copy == NOT_SET && set_fast_usb == NOT_SET);
    CHECK(set_pillarbox == NOT_SET && set_hdr == NOT_SET && set_level == NOT_SET);
    CHECK(set_hpd == HDMI_HPD_ALWAYS);                      /* always set: unset means always high */

    CHECK(settings_set(SETTING_PILLARBOX, VID_ASPECT_NATIVE) == SETTINGS_OK);
    apply();
    CHECK(settings_get(SETTING_PILLARBOX) == VID_ASPECT_NATIVE && set_pillarbox == VID_ASPECT_NATIVE);
    CHECK(settings_set(SETTING_PILLARBOX, 3) == SETTINGS_OK);
    apply();
    CHECK(set_pillarbox == VID_ASPECT_FIT);

    CHECK(settings_set(SETTING_FAST_USB, 1) == SETTINGS_OK);
    apply();
    CHECK(set_fast_usb == 1 && set_latency == NOT_SET && set_first_copy == NOT_SET && set_fit == NOT_SET);
    CHECK(settings_set(SETTING_FAST_USB, 0) == SETTINGS_OK && settings_set(SETTING_LOW_LATENCY, 2) == SETTINGS_OK);
    apply();
    CHECK(set_fast_usb == 0 && set_latency == 2);           /* extreme arrives as 2, not as "on" */
    CHECK(settings_set(SETTING_LOW_LATENCY, 0) == SETTINGS_OK && settings_set(SETTING_FIRST_COPY, 0) == SETTINGS_OK);
    CHECK(settings_set(SETTING_FIT, 0) == SETTINGS_OK && settings_set(SETTING_PILLARBOX, 1) == SETTINGS_OK);
    CHECK(settings_set(SETTING_HPD_ON_STREAM, 1) == SETTINGS_OK && settings_set(SETTING_FAST_SDRAM, 1) == SETTINGS_OK);
    CHECK(settings_set(SETTING_HDR, 1) == SETTINGS_OK && settings_set(SETTING_OUT_LEVEL, 0x60) == SETTINGS_OK);
    apply();
    CHECK(set_latency == 0 && set_first_copy == 0 && set_fit == 0 && set_pillarbox == 1 && set_fast_usb == 0);
    CHECK(set_hpd == HDMI_HPD_ON_STREAM);
#ifdef BOARD_MS2131
    CHECK(set_hdr == 1 && set_level == 0x60);
#else   /* no HDMI OUT and no codec */
    CHECK(set_hdr == NOT_SET && set_level == NOT_SET);
#endif
}

int main(void) {
    test_latency_values();
    test_apply();
    test_save_and_load();
    test_failed_set();
    test_failed_reset();
    test_failed_set_after_erase();
    test_same_value_after_erase();
    test_failed_reset_after_erase();
    test_reset_after_bad_readback();
    test_full_sector();
    test_power_cut();
    test_power_cut_full_sector();
    test_disabled();
    printf("settings: all tests passed\n");
    return 0;
}
