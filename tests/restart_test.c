/* SPDX-License-Identifier: MIT */
/* Host test for src/restart.c: when a requested restart runs, and what it leaves for the next start */
#include "test_common.h"

static uint8_t restart_note[5];
#define restart_note restart_note
#include "../src/flash_update.h"
#include "../src/trial_boot.h"

uint8_t flash_update_state;
#ifdef HAS_TRIAL_BOOT
uint8_t trial_dbg_state;
static int trial_starts;
void flash_trial_usb_works(void) { trial_starts++; }
#endif
static int stopped;
void audio_stream_stop(void) { stopped |= 1; }
void uvc_stream_stop(void) { stopped |= 2; }
#include "../src/restart.c"

/* Polls until the restart is due (usb_hid_poll() then runs it), 0 = not within n */
static int ticks(int n) {
    stopped = restart_due = 0;
    for (int i = 1; i <= n; i++) {
        restart_tick();
        CHECK(!restart_due || stopped == 3);    /* the streams end one poll before */
        if (restart_due) return i;
    }
    return 0;
}

int main(void) {
    static const uint8_t magic[3] = { 0x52, 0x53, 0x54 };
    memset(restart_note, 0xFF, 4); CHECK(restart_init() == RESTART_COLD);
    memset(restart_note, 0, 4); CHECK(restart_init() == RESTART_COLD);
    memcpy(restart_note, magic, 3); restart_note[3] = RESTART_WATCHDOG;
    CHECK(restart_init() == RESTART_HUNG);      /* USB has not worked since the power-up */
    CHECK(restart_init() == RESTART_COLD);      /* the note counts once */
    restart_usb_works();
    for (int i = 0; i < 3; i++) {               /* known over any number of restarts */
        memcpy(restart_note, magic, 3); restart_note[3] = i == 1 ? RESTART_REQUEST : RESTART_WATCHDOG;
        CHECK(restart_init() == (i == 1 ? RESTART_REQUEST : RESTART_WATCHDOG));
    }
    CHECK(restart_init() == RESTART_COLD);      /* a power-up or a reload: from the start again */
    memcpy(restart_note, magic, 3); restart_note[3] = RESTART_WATCHDOG; CHECK(restart_init() == RESTART_HUNG);
    memset(restart_note, 0xA7, 5); memcpy(restart_note, magic, 3); restart_note[3] = RESTART_WATCHDOG;
    CHECK(restart_init() == RESTART_HUNG);      /* only a 1 counts */

    /* USB works once a host has kept the card configured for 3 s in one go. Said once */
    restart_note[4] = 0;
    for (int i = 0; i < 100; i++) { restart_usb_tick(i % 30 != 29); CHECK(!restart_note[4]); }
    restart_usb_tick(0);
    for (int i = 0; i < 29; i++) { restart_usb_tick(1); CHECK(!restart_note[4]); }
    restart_usb_tick(1); CHECK(restart_note[4] == 1);
    for (int i = 0; i < 100; i++) restart_usb_tick(i % 40 != 0);
#ifdef HAS_TRIAL_BOOT
    CHECK(trial_starts == 1);
#endif

    CHECK(!ticks(50));                          /* nobody asked */
    restart_request(0); CHECK(!ticks(50));      /* MS2130: bit 0 is the reset */
    restart_request(1);
    CHECK(ticks(10) == 2 && restart_note[3] == RESTART_REQUEST);
    CHECK(!ticks(50));

    /* Not into the middle of an update, whichever comes first. A finished one is fine */
    flash_update_state = FLASH_UPDATE_ACTIVE; restart_request(1);
    flash_update_state = FLASH_UPDATE_IDLE; CHECK(!ticks(50) && !stopped);
    restart_request(1); flash_update_state = FLASH_UPDATE_ACTIVE; CHECK(!ticks(50) && !stopped);
    flash_update_state = FLASH_UPDATE_DONE; CHECK(!ticks(50));
    restart_request(1); CHECK(ticks(50) == 2);

#ifdef HAS_TRIAL_BOOT
    /* It waits while the start of the image is rewritten, but not for the 3 s before that */
    for (uint8_t s = TRIAL_CHECK; s <= TRIAL_WRITE; s++) {
        trial_dbg_state = s; restart_request(1); CHECK(!ticks(50) && !stopped);
        trial_dbg_state = TRIAL_DONE; CHECK(ticks(2) == 2);
    }
    trial_dbg_state = TRIAL_WAIT; restart_request(1); CHECK(ticks(2) == 2);
    trial_dbg_state = TRIAL_FAILED; restart_request(1); CHECK(ticks(2) == 2);
#endif
    /* A start of the image in flash: the same way out, but through the ROM and without a note */
    memset(restart_note, 0, 4);
    restart_reload(); CHECK(ticks(10) == 2 && restart_due == RESTART_DUE_ROM && !restart_note[3]);
    CHECK(!ticks(50) && restart_init() == RESTART_COLD);
    flash_update_state = FLASH_UPDATE_ACTIVE; restart_reload(); CHECK(!ticks(50));
    flash_update_state = FLASH_UPDATE_DONE; CHECK(!ticks(50));
    restart_reload(); restart_request(1); CHECK(ticks(10) == 2 && restart_due == RESTART_DUE_RAM);
    restart_request(1); restart_reload(); CHECK(ticks(10) == 2 && restart_due == RESTART_DUE_ROM);
    puts("Restart on request: timing, updates and the note for the next start passed");
    return 0;
}
