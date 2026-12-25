/* SPDX-License-Identifier: MIT */
/* Host test for src/settings.c: a simulated SPI flash that can refuse to program or erase,
   or read back wrong */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { printf("FAILED %s:%d: %s\n", __func__, __LINE__, #c); exit(1); } } while (0)
#define MS2130_REGS_H /* SFR declarations only SDCC understands */
struct __attribute__((packed)) le16 { uint16_t v; };
#define LE16(p) (((struct le16 *)(p))->v)

#include "../src/settings.h"

/* --- the simulated flash --- */
static uint8_t flash[0x20000], capacity = 0x14;
static uint8_t no_program, no_erase, bad_readback;
static int programs, erases;

void spi_flash_read(uint32_t addr, uint8_t *buf, uint16_t len) {
    memcpy(buf, flash + addr, len);
    if (bad_readback && buf[0] != 0xFF) buf[len - 1] ^= 1; /* a programmed record reads back wrong */
}
void spi_flash_write_page(uint32_t addr, const uint8_t *buf, uint16_t len) {
    programs++;
    if (!no_program) while (len--) flash[addr++] &= *buf++;
}
void spi_flash_sector_erase(uint32_t addr) {
    erases++;
    if (!no_erase) memset(flash + (addr & ~0xFFFuL), 0xFF, 4096);
}
void spi_flash_read_jedec(uint8_t *id) { id[0] = 0x5E; id[1] = 0x60; id[2] = capacity; }
uint8_t spi_flash_is_filled(const uint8_t *buf, uint8_t len, uint8_t v) {
    while (len--) if (*buf++ != v) return 0u;
    return 1u;
}

/* --- stand-ins for the setters settings_apply() calls (not tested here) --- */
void video_set_low_latency(uint8_t v) { (void)v; }
void video_set_fit(uint8_t v) { (void)v; }
void video_set_first_copy(uint8_t v) { (void)v; }
void uvc_set_pillarbox(uint8_t v) { (void)v; }
void hdmirx_set_hpd_policy(uint8_t v) { (void)v; }
void hdmitx_set_hdr(uint8_t v) { (void)v; }
void codec_set_out_level(uint8_t v) { (void)v; }

#include "../src/settings.c"

/* A new, blank card */
static void blank(void) {
    memset(flash, 0xFF, sizeof flash);
    no_program = no_erase = bad_readback = 0;
    capacity = 0x14;
    settings_init();
    programs = erases = 0;
}

/* What settings_get() says now must be what a replug would load */
static void check_ram_is_flash(void) {
    uint8_t now[SETTINGS_NUM_FIELDS];
    for (uint8_t i = 0; i < SETTINGS_NUM_FIELDS; i++) now[i] = settings_get(i);
    settings_init();
    for (uint8_t i = 0; i < SETTINGS_NUM_FIELDS; i++) CHECK(settings_get(i) == now[i]);
}

static void test_save_and_load(void) {
    blank();
    CHECK(settings_state() == SETTINGS_ST_EMPTY && settings_slots_used() == 0);
    CHECK(settings_set(SETTING_PILLARBOX, 0) == SETTINGS_OK && programs == 1);
    CHECK(settings_set(SETTING_PILLARBOX, 0) == SETTINGS_OK && programs == 1); /* already saved */
    CHECK(settings_set(SETTING_OUT_LEVEL, 0x60) == SETTINGS_OK);
    settings_init();
    CHECK(settings_state() == SETTINGS_ST_LOADED && settings_slots_used() == 2);
    CHECK(settings_get(SETTING_PILLARBOX) == 0 && settings_get(SETTING_OUT_LEVEL) == 0x60);
    CHECK(settings_get(SETTING_FIT) == SETTINGS_UNSET);
    CHECK(settings_reset() == SETTINGS_OK);
    settings_init();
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
    settings_init();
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
    settings_init();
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
    CHECK(settings_get(SETTING_FORCE_USB2) == 1 && settings_get(SETTING_OUT_LEVEL) == 0x60);
    CHECK(settings_get(SETTING_PILLARBOX) == SETTINGS_UNSET);
    no_program = 0;
    CHECK(settings_set(SETTING_PILLARBOX, 0) == SETTINGS_OK);
    settings_init();
    CHECK(settings_get(SETTING_PILLARBOX) == 0);
    CHECK(settings_get(SETTING_FORCE_USB2) == 1 && settings_get(SETTING_OUT_LEVEL) == 0x60);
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
    settings_init();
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
    settings_init();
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
    settings_init();
    CHECK(settings_get(SETTING_FORCE_USB2) == SETTINGS_UNSET);
}

/* The sector is erased once it is full, and the newest values are in the first record after it */
static void test_full_sector(void) {
    blank();
    CHECK(settings_set(SETTING_FORCE_USB2, 1) == SETTINGS_OK);
    for (int i = 0; i < 255; i++) CHECK(settings_set(SETTING_PILLARBOX, (uint8_t)(i & 1)) == SETTINGS_OK);
    CHECK(settings_slots_used() == 256 && erases == 0);
    CHECK(settings_set(SETTING_FIT, 0) == SETTINGS_OK && erases == 1);
    settings_init();
    CHECK(settings_slots_used() == 1 && settings_get(SETTING_FORCE_USB2) == 1 && settings_get(SETTING_FIT) == 0);
}

/* A 64 KB flash has no room for the store: nothing is read, programmed or erased */
static void test_disabled(void) {
    blank();
    capacity = 0x10;
    settings_init();
    CHECK(settings_state() == SETTINGS_ST_DISABLED);
    CHECK(settings_set(SETTING_PILLARBOX, 0) == SETTINGS_ERR_DISABLED);
    CHECK(settings_reset() == SETTINGS_ERR_DISABLED);
    CHECK(settings_get(SETTING_PILLARBOX) == SETTINGS_UNSET && programs == 0 && erases == 0);
}

int main(void) {
    test_save_and_load();
    test_failed_set();
    test_failed_reset();
    test_failed_set_after_erase();
    test_same_value_after_erase();
    test_failed_reset_after_erase();
    test_reset_after_bad_readback();
    test_full_sector();
    test_disabled();
    printf("settings: all tests passed\n");
    return 0;
}
