/* SPDX-License-Identifier: MIT */
/* Host test for src/trial_boot.c, src/flash_update.c and the waits in src/spi_flash.c, on a simulated SPI NOR. Built for
 * the MS2130S, and for the MS2130, which has the same trial boot as the MS2131, and where the host erases and writes the image itself */
#define TEST_SFRS
#include "test_common.h"

#include "../src/ms2130_regs.h"

#define FLASH_SIZE 0x80000u
#ifdef BOARD_MS2130S
#define IMAGE_LEN  0x18034u
#define SETTINGS   0x20             /* their sector */
#else
#define IMAGE_LEN  0xFC00u          /* the largest: code up to 0xFBCC */
#define SETTINGS   0x10
#endif
#define PAGES      ((IMAGE_LEN + 255u) / 256u)
static uint8_t flash[FLASH_SIZE];
static uint8_t cs = 1, dat, spif, sent, wren, cmd[5 + 256];
static unsigned pos, busy, erases[FLASH_SIZE / 4096], writes;
/* dead: SPIF never sets. ff: everything answers 0xFF. stuck: always busy. Each once writes >= fail_at */
static enum { OK, DEAD, FF, STUCK } fault;
static unsigned fail_at;
static unsigned long xfers;

static int failing(int kind) { return fault == (unsigned)kind && writes >= fail_at; }
static uint32_t cmd_addr(void) { return ((uint32_t)cmd[1] << 16 | cmd[2] << 8 | cmd[3]) % FLASH_SIZE; }
static uint8_t *cs_pin(void) { /* called for each assignment: ends a transaction in progress */
    if (!cs && pos && !failing(FF) && !failing(DEAD)) {
        if (cmd[0] == 0x06) wren = 1;
        if (cmd[0] == 0x20 && pos == 4) {
            CHECK(wren); wren = 0; writes++; busy = 50;
            memset(&flash[cmd_addr() & ~0xFFFu], 0xFF, 4096);
            erases[cmd_addr() >> 12]++;
        }
        if (cmd[0] == 0xD8 && pos == 4) {
            CHECK(wren); wren = 0; writes++; busy = 500;
            memset(&flash[cmd_addr() & ~0xFFFFu], 0xFF, 0x10000);
        }
        if (cmd[0] == 0x02) {
            CHECK(wren); CHECK((cmd_addr() & 0xFF) + pos - 4 <= 256); wren = 0; writes++; busy = 5;
            for (unsigned i = 4; i < pos; i++) flash[cmd_addr() + i - 4] &= cmd[i];
        }
    }
    pos = 0;
    return &cs;
}
static uint8_t queue[4];
static unsigned queued, answers;
static int fast;
/* Queue mode: four writes, then for a read command four reads. The hook sees no difference
 * between them, so it goes by the command. */
static uint8_t *data_reg(void) {
    if (SPICFG & 0xC0) {
        CHECK((SPICFG & 0xC0) == 0xC0 && (SPI_CTRL2 & 0xD0) == 0xD0 && pos >= 4);
        if (answers) return &queue[4 - answers--];
        CHECK(queued < 4);
        return &queue[queued++];
    }
    CHECK(!queued && !answers);
    sent = 1;
    return &dat;
}
static void shift(void);
static uint8_t *spif_bit(void) {
    if (queued) {
        CHECK(queued == 4);
        CHECK(SPICON == 0xC0);     /* the last completion was cleared */
        for (int i = 0; i < 4; i++) { dat = queue[i]; sent = 1; shift(); queue[i] = dat; }
        queued = 0;
        answers = cmd[0] == 0x03 ? 4 : 0;
        SPICON = 0x40;
    }
    shift();
    return &spif;
}
static void shift(void) {
    if (sent) {
        uint8_t in = dat;
        sent = 0; xfers++;
        CHECK(!cs);
        dat = 0xFF;
        if (pos < sizeof cmd) cmd[pos] = in;
        if (cmd[0] == 0x05 && pos == 1) dat = (failing(STUCK) || busy) ? 3 : 0;
        if (cmd[0] == 0x05 && pos == 1 && busy) busy--;
        if (cmd[0] == 0x9F && pos >= 1 && pos <= 3) dat = "\x5E\x60\x13"[pos - 1];
        if (cmd[0] == 0x03 && pos >= 4) dat = flash[(cmd_addr() + pos - 4) % FLASH_SIZE];
        if (cmd[0] == 0x03 || cmd[0] == 0x02 || cmd[0] == 0x20) CHECK(!busy || fault);
        if (failing(FF)) dat = 0xFF;
        pos++;
        spif = !failing(DEAD);
    }
}
#define SPI_CS (*cs_pin())
#define SPIDAT (*data_reg())
#define SPIF   (*spif_bit())

static uint8_t code[0x1000];        /* the running program */
#define CODE_BYTE(a) (*code_at(a))
static unsigned undrained;          /* bytes of it read since USB events were let through */
static const uint8_t *code_at(unsigned a) { CHECK(a < 0x1000 - 0x30 && ++undrained <= 256); return &code[a]; }

static unsigned drains;
void usb_hid_drain_long(void) { drains++; undrained = 0; }
#ifdef BOARD_MS2130S
static int usb_works;
void restart_usb_works(void) { usb_works = 1; }
#endif
#include "../src/spi_flash.c"
#include "../src/flash_image.c"
#include "../src/trial_boot.c"
#ifdef BOARD_MS2130S
#include "../src/flash_update.c"
#else
#include "../src/flash_update.h"
#endif
#include "../src/settings.c"
static uint8_t hpd;
void hdmirx_set_hpd_policy(uint8_t p) { hpd = p; }
#ifndef BOARD_MS2130S
void video_set_latency(uint8_t v) { (void)v; }
void video_set_fit(uint8_t v) { (void)v; }
void video_set_first_copy(uint8_t v) { (void)v; }
void video_set_fast_usb(uint8_t v) { (void)v; }
#endif
static int pillarbox = -1;
void uvc_set_pillarbox(uint8_t enabled) { pillarbox = enabled; }

static uint8_t image[(IMAGE_LEN + 255) & ~255u];
static void reset(void) {
    memset(erases, 0, sizeof erases);
    writes = 0; fault = OK; fail_at = 0; busy = 0; wren = 0; xfers = 0;
    queued = answers = 0; SPICFG = 0; SPICON = 0xC0; SPI_CTRL2 = 0xD0; pos = 0; cs = 1;
}
#ifdef BOARD_MS2130S
static void put_page(unsigned page) {
    uint8_t buf[256];
    memcpy(buf, &image[page * 256], 256);
    flash_update_page(page * 256u, buf, 256, fast);
}
#else   /* flash_erase_image() in hid_cmd.c, then plain writes of pages, the first one last */
uint8_t flash_update_state;
void flash_update_abort(void) { flash_update_state = FLASH_UPDATE_IDLE; }
void flash_update_begin(void) {
    flash_trial_stop();
    spi_flash_block_erase(0);
}
static void put_page(unsigned page) {
    if (page) spi_flash_write_page(page * 256u, &image[page * 256], 256);
    if (page < PAGES - 1) return;
    spi_flash_write_page(0, image, 256);
    flash_update_state = FLASH_UPDATE_DONE;
}
#endif
static void update(unsigned from, unsigned to) { for (unsigned p = from; p < to; p++) put_page(p); }
/* What the flash holds after the trial: the image with the mark */
static int marked(void) {
    return flash[0x0C] == FLASH_MARK0 && flash[0x0D] == FLASH_MARK1
        && !memcmp(flash, image, 0x0C) && !memcmp(flash + 0x0E, image + 0x0E, IMAGE_LEN - 0x0E);
}
static int bootable(void) { return flash[0] == 0x3C && flash[1] == 0xC3; }

static void test_trial(void) {
    static const struct { int fault; unsigned at; } bad[] = { {DEAD, 0}, {DEAD, 1}, {FF, 0}, {FF, 1}, {STUCK, 0} };
    reset(); memcpy(flash, image, IMAGE_LEN); trial_dbg_cleared = 0;
    flash_trial_clear_header(0);
    CHECK(trial_dbg_cleared && !flash[0] && !flash[1] && writes == 1);
    CHECK(!memcmp(flash + 2, image + 2, IMAGE_LEN - 2));
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++) {
        reset(); memcpy(flash, image, IMAGE_LEN); trial_dbg_cleared = 0;
        fault = bad[i].fault; fail_at = bad[i].at;
        flash_trial_clear_header(0);          /* must return */
        CHECK(trial_dbg_cleared == (bad[i].fault == STUCK));
        CHECK(xfers < 3000000);
    }
    reset(); memset(flash, 0, 16); trial_dbg_cleared = 0;
    flash_trial_clear_header(0);              /* never saw a magic: claim and write nothing */
    CHECK(!trial_dbg_cleared && !writes);
}

/* A restart without a power cycle: the program in RAM may not be the image in flash any more */
static void test_trial_restart(void) {
    reset(); memcpy(flash, image, IMAGE_LEN); trial_dbg_cleared = 0; trial_dbg_state = TRIAL_OFF;
    flash_trial_clear_header(1);
    CHECK(!writes && flash[0] == 0x3C && flash[1] == 0xC3 && trial_dbg_state == TRIAL_OFF);
    flash_trial_clear_header(0);             /* power-up, then a restart before the 3 s are over */
    CHECK(trial_dbg_state == TRIAL_WAIT && writes == 1);
    trial_dbg_state = TRIAL_OFF;
    flash_trial_clear_header(1);
    CHECK(trial_dbg_state == TRIAL_WAIT && writes == 1);   /* goes on waiting to put it back */
    memset(flash, 0xFF, 16); trial_dbg_state = TRIAL_OFF;  /* no image: nothing to put back */
    flash_trial_clear_header(1);
    CHECK(trial_dbg_state == TRIAL_OFF && writes == 1);
}

/* A valid magic always stands on a whole image, whenever the power goes */
static int steps(int n) {
    int i = 0;
    for (; i < n && trial_dbg_state != TRIAL_DONE && trial_dbg_state != TRIAL_FAILED; i++) {
        unsigned w = writes;
        flash_trial_poll();
        CHECK(!undrained || trial_dbg_state == TRIAL_FAILED);
        CHECK(writes - w <= 2);              /* one page per main loop pass, the magic with the last */
        CHECK(!bootable() || (flash_update_state == FLASH_UPDATE_DONE ? !memcmp(flash, image, IMAGE_LEN) : marked()));
    }
    return i;
}
static void boot(void) {
    reset(); memcpy(flash, image, IMAGE_LEN); flash_update_abort();
    trial_dbg_cleared = 0; trial_dbg_state = TRIAL_OFF; trial_waits = 0; spi_erasing = 0;
    flash_trial_clear_header(0);
    CHECK(trial_dbg_state == TRIAL_WAIT && !bootable());
}
static void configured(void) { flash_trial_usb_works(); CHECK(trial_dbg_state == TRIAL_CHECK); }    /* restart_usb_tick() */

static void test_restore(void) {
    unsigned total, ops;
    boot(); steps(100); CHECK(writes == 1);              /* no host, no write */
    configured();
    total = steps(1000); ops = writes;
    CHECK(trial_dbg_state == TRIAL_DONE && bootable() && marked());
    CHECK(erases[0] == 1 && ops == 1 + 1 + 16 + 1);
    for (unsigned s = 1; s < FLASH_SIZE / 4096; s++) CHECK(!erases[s]);
    flash_trial_usb_works(); flash_trial_poll(); CHECK(writes == ops);

    /* flash holds something else than the running program: nothing is erased */
    static const unsigned at[] = { 0x08, 0x30, 0x123, 0xFFF, IMAGE_LEN - 4, IMAGE_LEN - 3 };
    for (unsigned i = 0; i < sizeof at / sizeof *at; i++) {
        boot(); flash[at[i]] ^= 1; configured(); steps(1000);
        CHECK(trial_dbg_state == TRIAL_FAILED && writes == 1 && !bootable());
    }
    /* another flash operation during the erase waits for it */
    boot(); configured();
    while (trial_dbg_state != TRIAL_ERASE) flash_trial_poll();
    CHECK(busy);
    uint8_t b[4]; spi_flash_read(0x5000, b, 4);
    CHECK(!busy && !memcmp(b, image + 0x5000, 4));
    steps(1000); CHECK(trial_dbg_state == TRIAL_DONE && marked());
    /* an update at any point wins */
    for (unsigned n = 0; n <= total; n++) {
        boot(); configured(); steps(n);
        flash_update_begin(); steps(5); update(0, 0x80); steps(5); CHECK(!bootable());
        update(0x80, PAGES); steps(100);
        CHECK(flash_update_state == FLASH_UPDATE_DONE && !memcmp(flash, image, IMAGE_LEN));
    }
    /* the flash fails somewhere */
    for (unsigned k = DEAD; k <= STUCK; k++) for (unsigned w = 1; w < ops; w++) {
        boot(); configured(); fault = k; fail_at = w; steps(300);
        CHECK(!bootable() && trial_dbg_state != TRIAL_DONE);
    }
    /* an erase that never ends is given up, or the card would refuse every restart until a replug. The operation
       after that still waits for it, but not forever, and works when the flash is done after all */
    for (int k = FF; k <= STUCK; k++) for (int late = 0; late < 2; late++) {
        boot(); configured();
        while (trial_dbg_state != TRIAL_ERASE) flash_trial_poll();
        fault = k; fail_at = 0;
        long n = 0; while (flash_trial_writing() && n < 100000) { flash_trial_poll(); n++; }
        CHECK(trial_dbg_state == TRIAL_FAILED && n == 65536 && !flash_trial_pending() && !bootable());
        if (late) { fault = OK; busy = 50; }
        xfers = 0; spi_flash_read(0x5000, b, 4);
        CHECK(!busy && (late ? !memcmp(b, image + 0x5000, 4) : xfers > 200) && xfers < 3000000);
        steps(10); CHECK(trial_dbg_state == TRIAL_FAILED);
    }
}

static void start(uint8_t why) {                         /* what the startup code clears, then main() */
    trial_dbg_cleared = 0; trial_dbg_state = TRIAL_OFF; trial_waits = 0; spi_erasing = 0;
    flash_trial_clear_header(why);
}

/* One trial per image, not one per boot */
static void test_mark(void) {
    boot(); configured(); steps(1000); CHECK(marked() && bootable());
    reset();
    for (int i = 0; i < 50; i++) {
        start(RESTART_COLD); CHECK(trial_dbg_state == TRIAL_OFF && !trial_dbg_cleared);
        if (i & 1) {
            flash_trial_usb_works();
            steps(20);
        }
    }
    CHECK(!writes && bootable());
    /* Restarts leave it alone */
    start(RESTART_REQUEST); CHECK(!writes && trial_dbg_state == TRIAL_OFF);
#ifdef BOARD_MS2130S
    /* Its watchdog's, too, when USB is known to work. A hang before that takes it out of the ROM's hands... */
    start(RESTART_WATCHDOG); CHECK(!writes && trial_dbg_state == TRIAL_OFF);
    start(RESTART_HUNG); CHECK(writes == 1 && !bootable() && trial_dbg_state == TRIAL_WAIT);
    start(RESTART_HUNG); CHECK(writes == 1 && trial_dbg_state == TRIAL_WAIT);
    /* ...until a host has used the card after all, also across one more restart */
    start(RESTART_REQUEST);
    flash_trial_usb_works();
    steps(1000); CHECK(trial_dbg_state == TRIAL_DONE && bootable() && marked());
    /* A backup with the mark is written without it, one with the stock date as it is */
    for (int stock = 0; stock < 2; stock++) {
        uint8_t was[2] = { image[0x0C], image[0x0D] };
        image[0x0C] = stock ? 0x14 : FLASH_MARK0; image[0x0D] = stock ? 0x19 : FLASH_MARK1;
        usb_works = 0; flash_update_begin(); CHECK(usb_works);
        update(0, 0x181); CHECK(bootable() && flash_update_state == FLASH_UPDATE_DONE);
        CHECK(flash[0x0C] == (stock ? 0x14 : 0xFF) && flash[0x0D] == (stock ? 0x19 : 0xFF));
        start(RESTART_COLD); CHECK(!bootable() && trial_dbg_state == TRIAL_WAIT);
        image[0x0C] = was[0]; image[0x0D] = was[1];
    }
#endif
    /* Half a mark is none */
    for (int i = 0; i < 2; i++) {
        reset(); memcpy(flash, image, IMAGE_LEN);
        flash[0x0C] = FLASH_MARK0; flash[0x0D] = FLASH_MARK1; flash[0x0C + i] ^= 1;
        start(RESTART_COLD); CHECK(!bootable());
    }
}

#ifdef BOARD_MS2130S
static void test_update(void) {
    memset(flash, 0x55, sizeof flash);
    reset(); flash_update_begin(); update(0, 0x180);
    CHECK(!bootable() && flash[0] == 0xFF);
    CHECK(flash_update_state == FLASH_UPDATE_ACTIVE && flash_update_next == 0x180);
    put_page(0x180);
    CHECK(flash_update_state == FLASH_UPDATE_DONE && flash_update_next == 0xFFFF);
    CHECK(!memcmp(flash, image, IMAGE_LEN));
    for (unsigned p = 0; p < 0x181; p++) {
        uint8_t b[256];
        spi_flash_read_page_fast(p * 256u, b);
        CHECK(!spi_flash_error && !memcmp(b, flash + p * 256, 256) && cs == 1 && !(SPICFG & 0xC0));
    }
    for (unsigned s = 0; s < FLASH_SIZE / 4096; s++) CHECK(erases[s] == (s < 0x19));
    CHECK(flash[0x19000] == 0x55);
    put_page(0);                             /* finished: the image area is closed again */
    CHECK(writes == 0x19 + 0x181 + 1);
}

static void test_refused(void) {
    uint8_t buf[256];
    reset(); flash_update_begin(); put_page(0); put_page(0x180); CHECK(!bootable());
    update(1, 0x181); CHECK(!bootable());    /* no way back in without a new erase */
    flash_update_begin(); update(0, 7); update(8, 0x181); CHECK(!bootable());
    flash_update_begin(); update(0, 8); update(7, 0x181); CHECK(!bootable());
    flash_update_begin(); update(1, 0x181); CHECK(!bootable());
    flash_update_begin(); update(0, 0x180);
    memcpy(buf, image + 0x18000, 256); flash_update_page(0x18000, buf, 4, fast); CHECK(!bootable());
    put_page(0x180); CHECK(!bootable());
    flash_update_begin(); update(0, 0x100); flash_update_abort(); update(0x100, 0x181); CHECK(!bootable());
    for (unsigned i = 0; i < 4; i++) {       /* magic, header, code, trailer */
        static const unsigned at[] = { 1, 8, 0x12345, 0x18033 };
        image[at[i]] ^= 1;
        flash_update_begin(); update(0, 0x181);
        CHECK(flash[0] == 0xFF && flash[1] == 0xFF);
        image[at[i]] ^= 1;
    }
    flash_update_begin(); update(0, 0x181); CHECK(bootable());
}

static void test_faults(void) {
    static const unsigned at[] = { 0, 1, 2, 18, 0x100, 0x19 + 0x180 };
    for (unsigned k = DEAD; k <= STUCK; k++) for (unsigned i = 0; i < sizeof at / sizeof *at; i++) {
        memset(flash, 0x55, sizeof flash);
        reset(); fault = k; fail_at = at[i];
        flash_update_begin(); update(0, 0x181);
        CHECK(!bootable() && flash_update_state == FLASH_UPDATE_FAILED);
        reset(); flash_update_begin(); update(0, 0x181);   /* the flash answers again: retry works */
        CHECK(!memcmp(flash, image, IMAGE_LEN));
    }
}
#endif

/* A replug: the start-up code clears the RAM, then settings_init() reads the flash */
static void replug(void) {
    settings_dbg_state = SETTINGS_ST_DISABLED;
    settings_dbg_next_slot = 0;
    settings_dbg_erases = settings_dbg_write_errs = unsaved = 0;
    settings_init();
}

/* Saved settings: kept over a restart, never outside their sector, also during the header rewrite */
static void test_settings(void) {
    boot(); memset(flash + IMAGE_LEN, 0xFF, FLASH_SIZE - IMAGE_LEN);
    replug(); settings_apply();
    CHECK(settings_state() == SETTINGS_ST_EMPTY && hpd == HDMI_HPD_ALWAYS);
    CHECK(settings_set(SETTING_HPD_ON_STREAM, 1) == SETTINGS_OK && settings_set(SETTING_FORCE_USB2, 0) == SETTINGS_OK);
    replug(); settings_apply();
    CHECK(settings_state() == SETTINGS_ST_LOADED && settings_slots_used() == 2 && hpd == HDMI_HPD_ON_STREAM);
    CHECK(settings_get(SETTING_HPD_ON_STREAM) == 1 && settings_get(SETTING_FORCE_USB2) == 0);
    for (int i = 0; i < 600; i++) CHECK(settings_set(SETTING_FORCE_USB2, (uint8_t)(i & 1)) == SETTINGS_OK);   /* wraps */
    CHECK(erases[SETTINGS] >= 2); replug();
    CHECK(settings_get(SETTING_FORCE_USB2) == 1 && settings_get(SETTING_HPD_ON_STREAM) == 1);
    /* A save at any point of the header rewrite disturbs neither */
    for (int at = 0; at < 60; at++) {
        boot(); configured(); replug();
        for (int i = 0; i < 200 && trial_dbg_state != TRIAL_DONE; i++) {
            if (i == at) CHECK(settings_set(SETTING_FORCE_USB2, (uint8_t)(at & 1)) == SETTINGS_OK);
            flash_trial_poll();
            CHECK(!bootable() || marked());
        }
        CHECK(trial_dbg_state == TRIAL_DONE && bootable() && marked());
        replug(); CHECK(settings_get(SETTING_FORCE_USB2) == (at & 1));
    }
    /* An update leaves them alone, and a dead flash is reported */
    flash_update_begin(); update(0, PAGES); CHECK(flash_update_state == FLASH_UPDATE_DONE);
    replug(); CHECK(settings_get(SETTING_HPD_ON_STREAM) == 1);
    CHECK(settings_reset() == SETTINGS_OK); replug(); CHECK(settings_get(SETTING_HPD_ON_STREAM) == SETTINGS_UNSET);
    for (unsigned a = PAGES * 256; a < FLASH_SIZE; a++) CHECK(a >> 12 == SETTINGS || flash[a] == 0xFF);
    fault = DEAD; fail_at = 0;
    CHECK(settings_set(SETTING_FORCE_USB2, 1) == SETTINGS_ERR_WRITE); CHECK(xfers < 30000000);
    replug(); CHECK(settings_state() == SETTINGS_ST_DISABLED && settings_set(SETTING_FORCE_USB2, 1) == SETTINGS_ERR_DISABLED);
}

int main(void) {
    /* The wait for an erase has to let USB events through all the time */
    drains = 0;
    spi_flash_sector_erase(0x21000uL);
    CHECK(!busy && !spi_flash_error && drains >= 50);
    memset(erases, 0, sizeof erases);
    writes = 0;

    unsigned h = 0, c = 0;
    memset(image, 0xFF, sizeof image);
    for (unsigned i = 0; i < IMAGE_LEN - 4; i++) image[i] = (uint8_t)(i * 7 + (i >> 8));
    image[0] = 0x3C; image[1] = 0xC3;
#ifndef BOARD_MS2130S
    image[2] = (IMAGE_LEN - 0x34) >> 8; image[3] = (IMAGE_LEN - 0x34) & 0xFF;
#endif
    for (unsigned i = 2; i < 0x30; i++) if (i < 0xC || i > 0xF) h += image[i];
    for (unsigned i = 0x30; i < IMAGE_LEN - 4; i++) c += image[i];
    image[IMAGE_LEN - 4] = h >> 8; image[IMAGE_LEN - 3] = h; image[IMAGE_LEN - 2] = c >> 8; image[IMAGE_LEN - 1] = c;
    memcpy(code, image + 0x30, sizeof code);
    test_trial(); test_trial_restart();
    test_restore();
    for (fast = 0; fast < 2; fast++) {
#ifdef BOARD_MS2130S
        test_update();
        test_refused();
        test_faults();
#endif
        test_mark();
        test_settings();
    }
    puts("flash_update_test passed");
    return 0;
}
