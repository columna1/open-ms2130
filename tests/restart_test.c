/* SPDX-License-Identifier: MIT */
/* Host test for src/restart.c: when a requested restart runs, and what it leaves for the next start */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { printf("FAILED %s:%d: %s\n", __func__, __LINE__, #c); exit(1); } } while (0)
#define MS2130_REGS_H
static uint8_t restart_note[4];
#define restart_note restart_note
#include "../src/flash_update.h"

uint8_t trial_dbg_state, flash_update_state;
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
    CHECK(restart_init() == RESTART_WATCHDOG);
    CHECK(restart_init() == RESTART_COLD);      /* the note counts once */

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

    /* It waits while the start of the image is rewritten, but not for the 3 s before that */
    for (uint8_t s = TRIAL_CHECK; s <= TRIAL_WRITE; s++) {
        trial_dbg_state = s; restart_request(1); CHECK(!ticks(50) && !stopped);
        trial_dbg_state = TRIAL_DONE; CHECK(ticks(2) == 2);
    }
    trial_dbg_state = TRIAL_WAIT; restart_request(1); CHECK(ticks(2) == 2);
    trial_dbg_state = TRIAL_FAILED; restart_request(1); CHECK(ticks(2) == 2);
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
