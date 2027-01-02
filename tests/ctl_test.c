/* SPDX-License-Identifier: MIT */
/*
 * The command line of tools/open_ms2130_ctl.c against simulated sticks: libusb is replaced by the
 * functions below, which log every SET_REPORT with the stick it went to. Checks which stick a
 * command reaches when several are connected or cannot be listed, and that wrong arguments send
 * nothing.
 */
#include <libusb.h>
#define TEST_TOOL
#define TEST_GOES_ON
#include "test_common.h"
#include <time.h>
#include <unistd.h>

/* --- the simulated sticks (the subset of usb_hid.c the commands below need) --- */
#define LOG_MAX 256
#define SENT_MAX 0x40000                /* above the longest flashread; the stick leaves USB there */
static int sim_n = 1, sim_lists, sim_list_errors, n_sent;   /* errors: the next lists that fail */
static int sim_duplicate_serial;
static unsigned sim_no_serial;          /* bit n: stick n's serial number cannot be read */
static int sim_ms2130s;                 /* stick 1 is 1: an MS2130S, 2: an MS2131S */
static int sim_ms2131;                  /* one-based device number, 0 for none */
static const char *sim_maker;            /* NULL simulates a failed manufacturer read */
static unsigned sim_locked;             /* bit n: stick n cannot be opened */
static struct { int dev; uint8_t c[8]; } sent[LOG_MAX];
static uint8_t reply[8], staged[256], live_edid[256], page_buf[256], cfg[2][16];
/* restart --reload: what status page 4 says, the firmware's answer to A4, and what the stick does
   after an agreed reload once that answer was read: stay silent for some requests, leave USB, and
   be listed again some listings later as itself, as the ROM loader, or never */
enum { BACK_FW, BACK_ROM, BACK_NEVER, BACK_STAYS };
static uint8_t sim_proto = 17, sim_build, sim_reload_result;
static uint8_t sim_usb_fast;            /* status page 9: the USB bus clock now, 0 = 250 MHz, 1 = 320, 2 = 309 */
static int sim_back, sim_armed, sim_away, sim_silent, sim_away_lists, sim_roms;

static unsigned sim_unknown;                /* settings the firmware answers as unknown, bit = key */
static uint8_t sim_sdram;                   /* status page 9 d3: the SDRAM clock, with the two bits of the boot test */
static int sim_transfer(libusb_device_handle *h, uint8_t type, uint8_t req, uint16_t value, uint16_t index,
                        unsigned char *d, uint16_t len, unsigned timeout) {
    const uint8_t *c = d;
    (void)req; (void)value; (void)timeout;
    if (index != 4 || len != 8) return LIBUSB_ERROR_PIPE;
    if (sim_away == (int)(intptr_t)h) {
        if (sim_silent > 0) { sim_silent--; return LIBUSB_ERROR_TIMEOUT; }
        return LIBUSB_ERROR_NO_DEVICE;
    }
    if (type & 0x80) {
        memcpy(d, reply, 8);
        if (sim_armed && sim_back != BACK_STAYS) { sim_away = (int)(intptr_t)h; sim_away_lists = 0; }
        sim_armed = 0;
        return 8;
    }
    sim_armed = 0;                                          /* any request calls a reload off */
    if (n_sent >= SENT_MAX) return LIBUSB_ERROR_NO_DEVICE;
    if (n_sent < LOG_MAX) { sent[n_sent].dev = (int)(intptr_t)h - 1; memcpy(sent[n_sent].c, c, 8); }
    n_sent++;
    memset(reply, 0, 8);
    reply[0] = c[0];
    reply[1] = c[1];
    switch (c[0]) {
    case 0xA1:                                              /* everything else 0 */
        if (c[1] == 0 && cfg[0][2]) reply[2] = 0x80;
        if (c[1] == 18 && !sim_ms2130s) reply[7] = cfg[0][2];
        /* d3: bit 0 = low latency, bit 1 = extreme, which is low as well */
        if (c[1] == 4) { reply[2] = sim_proto; reply[5] = cfg[0][1] == 2 ? 3 : cfg[0][1] == 1; reply[6] = sim_build; }
        if (c[1] == 9) { reply[5] = sim_sdram; reply[6] = sim_usb_fast; }
        break;
    case 0xA4:
        reply[2] = c[2] == 'L' && c[3] == 'D' && c[1] <= 1 ? sim_reload_result : 2;
        sim_armed = c[1] == 1 && reply[2] == 0;
        break;
    case 0xA2:
        if (c[1] == 0xFE) { if (c[2]) memset(cfg[1], 0xFF, 16); reply[2] = 1; }
        else { if (c[2]) cfg[c[1] >> 7][c[1] & 15] = c[3]; reply[2] = cfg[c[1] >> 7][c[1] & 15]; }
        reply[3] = !(sim_unknown >> (c[1] & 15) & 1);
        break;
    case 0xA3:
        if (c[1] == 0x01) { for (int i = 0; i < 5 && c[2] + i < 256; i++) staged[c[2] + i] = c[3 + i]; reply[2] = c[2]; }
        else if (c[1] == 0x02 || c[1] == 0x04) {
            reply[2] = c[2];
            for (int i = 0; i < 5; i++) reply[3 + i] = (c[1] == 0x02 ? live_edid : staged)[(uint8_t)(c[2] + i)];
        } else if (c[1] == 0x03) { if (!(c[2] & 1)) memcpy(live_edid, staged, 256); reply[2] = 0; }
        break;
    case 0xF7:                                              /* flash content: the low address byte */
        if (c[1]) for (int i = 0; i < 256; i++) page_buf[i] = (uint8_t)(c[4] + i);
        else memcpy(reply, page_buf + (c[6] & 0xF8), 8);
        break;
    default: reply[0] = 0; break;
    }
    return 8;
}

/* Without hotplug notifications only a new context discovers the returning card. */
static int sim_init(libusb_context **ctx) {
    if (ctx) *ctx = (libusb_context *)&sim_away;
    return 0;
}
static ssize_t sim_list(libusb_context *c, libusb_device ***l) {
    static libusb_device *devs[8];
    if (sim_away && !c) return LIBUSB_ERROR_NO_DEVICE;
    sim_lists++;
    if (sim_list_errors > 0) { sim_list_errors--; return LIBUSB_ERROR_IO; }
    int n = 0;
    if (sim_away) sim_away_lists++;
    for (int i = 0; i < sim_n; i++) {       /* away: not listed, then back in the third listing */
        if (i + 1 == sim_away && (sim_back == BACK_NEVER || sim_away_lists < 3)) continue;
        devs[n++] = (libusb_device *)(intptr_t)(i + 1);
    }
    for (int i = 0; i < sim_roms; i++) devs[n++] = (libusb_device *)(intptr_t)100;   /* someone else's */
    devs[n] = NULL;
    *l = devs;
    return n;
}
static int sim_desc(libusb_device *d, struct libusb_device_descriptor *dd) {
    memset(dd, 0, sizeof *dd);
    if ((intptr_t)d == 100 || ((intptr_t)d == sim_away && sim_back == BACK_ROM)) {
        dd->idVendor = sim_ms2130s ? 0x345F : 0x534D;       /* the ROM loader */
        dd->idProduct = sim_ms2130s ? 0x0001 : 0x2130;
        return 0;
    }
    dd->idVendor = 0x345F; dd->idProduct = 0x2130; dd->iSerialNumber = 3;
    if (sim_ms2130s && (intptr_t)d == 1) {
        dd->idProduct = (uint16_t)(0x2131 + sim_ms2130s);
        dd->iManufacturer = 1;
    }
    if ((intptr_t)d == sim_ms2131) {
        dd->idProduct = 0x2131;
        dd->iManufacturer = 1;
    }
    return 0;
}
static int sim_open(libusb_device *d, libusb_device_handle **h) {
    if (sim_locked >> ((int)(intptr_t)d - 1) & 1) return LIBUSB_ERROR_ACCESS;
    *h = (libusb_device_handle *)d;
    return 0;
}
static int sim_string(libusb_device_handle *h, uint8_t i, unsigned char *b, int n) {
    if (i == 1) return sim_maker ? snprintf((char *)b, (size_t)n, "%s", sim_maker) : LIBUSB_ERROR_IO;
    if (sim_no_serial >> ((int)(intptr_t)h - 1) & 1) return LIBUSB_ERROR_IO;
    if (sim_duplicate_serial) return snprintf((char *)b, (size_t)n, "00000001");
    return snprintf((char *)b, (size_t)n, "SIM%d", (int)(intptr_t)h - 1);
}

/* The real one refuses a second or more in tv_nsec, and then doesn't wait at all */
static int sim_sleep(const struct timespec *t, struct timespec *left) {
    (void)left;
    if (t->tv_nsec < 0 || t->tv_nsec > 999999999L) { fprintf(stderr, "FAILED: a sleep that would not wait\n"); exit(1); }
    return 0;
}
/* Another program has the HID interface for the next claim_busy tries */
static int claim_busy, claims;
static int sim_claim(void) {
    claims++;
    return claim_busy && claim_busy-- ? LIBUSB_ERROR_BUSY : 0;
}
#define nanosleep sim_sleep
#define libusb_control_transfer sim_transfer
#define libusb_get_device_list sim_list
#define libusb_free_device_list(l, u) (void)(l)
#define libusb_get_device_descriptor sim_desc
#define libusb_open sim_open
#define libusb_close(h) (void)(h)
#define libusb_get_string_descriptor_ascii sim_string
#define libusb_set_auto_detach_kernel_driver(h, v) (void)(h)
#define libusb_claim_interface(h, i) sim_claim()
#define libusb_release_interface(h, i) (void)(h)
#define libusb_get_bus_number(d) 1
#define libusb_get_device_address(d) ((int)(intptr_t)(d))
#define libusb_init sim_init
#define libusb_exit(c) (void)0
#define libusb_strerror(e) ((void)(e), "simulated")
#define main ctl_main
#include "../tools/open_ms2130_ctl.c"
#undef main

static char name[160];

/* Run one command line (words separated by single spaces); returns the exit code */
static int run(const char *line) {
    static char buf[256];
    char *argv[12] = { (char *)"ctl" };
    int argc = 1;
    snprintf(buf, sizeof buf, "%s", line);
    for (char *w = strtok(buf, " "); w && argc < 12; w = strtok(NULL, " ")) argv[argc++] = w;
    n_sent = sim_lists = 0;
    sim_armed = sim_away = 0;
    devh = NULL;
    return ctl_main(argc, argv);
}

/* SET_REPORTs with this opcode and second byte (-1 = any) that went to a stick (-1 = any) */
static int count(int dev, int op, int sub) {
    int n = 0;
    for (int i = 0; i < n_sent && i < LOG_MAX; i++)
        if ((dev < 0 || sent[i].dev == dev) && (op < 0 || sent[i].c[0] == op) && (sub < 0 || sent[i].c[1] == sub)) n++;
    return n;
}

/* The last such report, or eight zero bytes */
static const uint8_t *last(int op, int sub) {
    static const uint8_t none[8];
    const uint8_t *c = none;
    for (int i = 0; i < n_sent && i < LOG_MAX; i++)
        if (sent[i].c[0] == op && sent[i].c[1] == sub) c = sent[i].c;
    return c;
}

static long file_size(void) {
    FILE *f = fopen(name, "rb");
    long n = -1;
    if (f && fseek(f, 0, SEEK_END) == 0) n = ftell(f);
    if (f) fclose(f);
    return n;
}

static int messages(const char *line, const char *text, int *code);

static void test_several_sticks(void) {
    sim_n = 2;
    /* No choice: nothing is sent, also not by the forms that only show */
    CHECK(run("settings reset") == 1 && n_sent == 0);
    CHECK(run("pillarbox off --save") == 1 && n_sent == 0);
    CHECK(run("latency") == 1 && n_sent == 0);
    CHECK(run("edid default --save") == 1 && n_sent == 0);
    CHECK(run("flashread 0 10") == 1 && n_sent == 0);
    CHECK(run("restart") == 1 && n_sent == 0);
    /* A choice that is no number, or two choices */
    CHECK(run("-i abc settings reset") == 1 && n_sent == 0);
    CHECK(run("-i 1x pillarbox off --save") == 1 && n_sent == 0);
    CHECK(run("-i -1 settings reset") == 1 && n_sent == 0);
    CHECK(run("-s SIM1 -i 0 latency low") == 1 && n_sent == 0);
    CHECK(run("-i 2 settings reset") == 1 && n_sent == 0);
    CHECK(run("-s SIM2 settings reset") == 1 && n_sent == 0);
    /* The chosen stick gets the command, the other one nothing */
    CHECK(run("-i 1 settings reset") == 0 && count(1, 0xA2, 0xFE) == 1 && count(0, -1, -1) == 0);
    CHECK(run("-s SIM1 latency low") == 0 && count(1, 0xA2, CFG_LOW_LATENCY) == 1 && count(0, -1, -1) == 0);
    CHECK(run("-i 0 pillarbox off --save") == 0 && count(0, 0xA2, CFG_PILLARBOX | CFG_SAVED) == 1 && count(1, -1, -1) == 0);
    CHECK(run("-s SIM0 settings") == 0 && n_sent > 0 && count(1, -1, -1) == 0);
    /* Commands that only read status still take the first stick */
    CHECK(run("status") == 0 && n_sent > 0 && count(1, -1, -1) == 0 && count(-1, 0xA1, -1) == n_sent);
    CHECK(run("json") == 0 && n_sent > 0 && count(1, -1, -1) == 0);
    CHECK(run("version") == 0 && n_sent > 0 && count(1, -1, -1) == 0);
    CHECK(run("-i 1 status") == 0 && n_sent > 0 && count(0, -1, -1) == 0);
    CHECK(run("list") == 0 && n_sent == 0);
    /* Two sticks with the fallback serial of a flash without a UID: -s does not choose between them */
    sim_duplicate_serial = 1;
    CHECK(run("-s 00000001 settings reset") == 1 && n_sent == 0);
    CHECK(run("-s 00000001 status") == 1 && n_sent == 0);
    CHECK(run("-i 1 settings reset") == 0 && count(1, 0xA2, 0xFE) == 1 && count(0, -1, -1) == 0);
    /* The same serial with the other stick unreadable: it may be a second one, so -s still does not choose */
    for (unsigned which = 1; which <= 2; which++) {
        int code;
        sim_locked = which;                             /* it cannot be opened */
        CHECK(messages("-s 00000001 settings reset", "could not be read", &code) == 1 && code == 1 && n_sent == 0);
        CHECK(run("-s 00000001 status") == 1 && n_sent == 0);
        CHECK(run("-i 0 settings reset") == 0 && count(which == 1 ? 1 : 0, 0xA2, 0xFE) == 1);   /* the one that opens */
        sim_locked = 0;
        sim_no_serial = which;                          /* its serial number cannot be read */
        /* run() splits on spaces, so pass an empty shell argument directly. */
        char *args[] = { "ctl", "-s", "", "settings", "reset", NULL };
        n_sent = sim_lists = 0;
        CHECK(ctl_main(5, args) == 1 && sim_lists == 0 && n_sent == 0);
        CHECK(messages("-s 00000001 settings reset", "could not be read", &code) == 1 && code == 1 && n_sent == 0);
        CHECK(run("-s 00000001 status") == 1 && n_sent == 0);
        CHECK(run("-i 1 settings reset") == 0 && count(1, 0xA2, 0xFE) == 1 && count(0, -1, -1) == 0);
        sim_no_serial = 0;
    }
    sim_duplicate_serial = 0;
    /* A serial of its own is no fallback serial: an unreadable other stick cannot be that one */
    sim_locked = 1;
    CHECK(run("-s SIM1 settings reset") == 0 && count(1, 0xA2, 0xFE) == 1 && count(0, -1, -1) == 0);
    sim_locked = 0;
    sim_no_serial = 1;
    CHECK(run("-s SIM1 settings reset") == 0 && count(1, 0xA2, 0xFE) == 1 && count(0, -1, -1) == 0);
    sim_no_serial = 0;
    /* A choice after the command is not dropped without a word, nor is anything else */
    CHECK(run("status -s SIM1") == 1 && n_sent == 0);
    CHECK(run("json -i 1") == 1 && n_sent == 0);
    CHECK(run("version -s SIM1") == 1 && n_sent == 0);
    CHECK(run("flash -i 1") == 1 && n_sent == 0);
    CHECK(run("list all") == 1 && sim_lists == 0);
    CHECK(run("watch 1s") == 1 && n_sent == 0);
    CHECK(run("watch -5") == 1 && n_sent == 0);
    CHECK(run("watch 500 -s SIM1") == 1 && n_sent == 0);
    /* One stick needs no choice */
    sim_n = 1;
    CHECK(run("settings reset") == 0 && count(0, 0xA2, 0xFE) == 1);
    CHECK(run("-i 0 settings reset") == 0 && count(0, 0xA2, 0xFE) == 1);
    CHECK(run("-i 1 settings reset") == 1 && n_sent == 0);
    sim_n = 0;
    CHECK(run("settings reset") == 1 && run("status") == 1);
}

/* How often the tool's messages of one command line have this text */
static int printed(FILE *stream, const char *line, const char *text, int *code) {
    static char buf[8192];
    size_t n = 0;
    int found = 0;
    FILE *f;
    if (!freopen(name, "w", stream)) return -1;
    *code = run(line);
    if (!freopen("/dev/null", "w", stream)) return -1;
    if ((f = fopen(name, "rb")) != NULL) {
        n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
    }
    buf[n] = '\0';
    for (const char *p = buf; (p = strstr(p, text)) != NULL; p++) found++;
    return found;
}
static int messages(const char *line, const char *text, int *code) { return printed(stderr, line, text, code); }
/* The same for what a command prints as its result */
static int output(const char *line, const char *text, int *code) { return printed(stdout, line, text, code); }

/* "watch" has the HID interface for up to 0.6 s at a time. A command waits for it, but not for ever */
static void test_busy_interface(void) {
    int code;
    claim_busy = 60;
    CHECK(run("pillarbox off") == 0 && n_sent > 0 && !claim_busy);
    claim_busy = 1000000; claims = 0;
    CHECK(messages("pillarbox off", "claim_interface", &code) == 1 && code != 0 && n_sent == 0 && claims == 201);
    claim_busy = 0;
}

/* A stick that cannot be opened is still one of several, and is reported once */
static void test_locked_stick(void) {
    int code;
    sim_n = 2;
    sim_locked = 1;
    CHECK(messages("settings reset", "Several sticks", &code) == 1 && code == 1 && n_sent == 0);
    CHECK(messages("settings reset", "cannot open", &code) == 0);
    CHECK(run("pillarbox off --save") == 1 && n_sent == 0);
    /* Chosen, or a command that only reads: the one that opens, as listed */
    CHECK(messages("-i 0 settings reset", "cannot open", &code) == 1 && code == 0);
    CHECK(count(1, 0xA2, 0xFE) == 1 && count(0, -1, -1) == 0);
    CHECK(messages("status", "cannot open", &code) == 1 && code == 0 && n_sent > 0 && count(0, -1, -1) == 0);
    CHECK(run("-i 1 settings reset") == 1 && n_sent == 0);
    /* The only stick cannot be opened: one message, no question */
    sim_n = 1;
    CHECK(messages("settings reset", "cannot open", &code) == 1 && code == 1 && n_sent == 0);
    CHECK(messages("settings reset", "Several sticks", &code) == 0);
    sim_locked = 0;
    CHECK(run("settings reset") == 0 && count(0, 0xA2, 0xFE) == 1);
}

/* An unreadable MS2131 manufacturer does not establish that the card runs stock firmware. */
static void test_ms2131_manufacturer(void) {
    sim_n = 2;
    for (sim_ms2131 = 1; sim_ms2131 <= 2; sim_ms2131++) {
        sim_maker = NULL;
        CHECK(run("settings reset") == 1 && n_sent == 0);
        sim_maker = "";
        CHECK(run("settings reset") == 1 && n_sent == 0);
        sim_maker = "open-ms2130";
        CHECK(run("settings reset") == 1 && n_sent == 0);
        sim_maker = "Stock";
        CHECK(run("settings reset") == 0 && count(2 - sim_ms2131, 0xA2, 0xFE) == 1);
    }
    sim_ms2131 = 0;
    sim_n = 1;
}

/* A list of the sticks that fails opens none, also when a second list would work */
static void test_list_error(void) {
    int code;
    sim_n = 2;
    sim_list_errors = 1;
    CHECK(messages("settings reset", "Cannot list", &code) == 1 && code == 1 && n_sent == 0 && sim_lists == 1);
    sim_list_errors = 1;
    CHECK(run("pillarbox off --save") == 1 && n_sent == 0);
    sim_list_errors = 1;
    CHECK(run("-i 1 settings reset") == 1 && n_sent == 0 && sim_lists == 1);
    sim_list_errors = 1;
    CHECK(run("-s SIM1 settings reset") == 1 && n_sent == 0);
    sim_list_errors = 1;
    CHECK(messages("status", "Cannot list", &code) == 1 && code == 1 && n_sent == 0);
    sim_list_errors = 1;
    CHECK(run("list") == 1 && n_sent == 0);
    sim_n = 1;
    sim_list_errors = 1;
    CHECK(messages("settings reset", "Cannot list", &code) == 1 && code == 1 && n_sent == 0 && sim_lists == 1);
    sim_list_errors = 1;
    CHECK(run("-i 0 settings reset") == 1 && n_sent == 0);
    CHECK(sim_list_errors == 0);
}

/* The stick is opened from the list that showed it is the only one, or the chosen one */
static void test_one_list(void) {
    sim_n = 1;
    CHECK(run("settings reset") == 0 && count(0, 0xA2, 0xFE) == 1 && sim_lists == 1);
    CHECK(run("latency") == 0 && n_sent > 0 && sim_lists == 1);
    CHECK(run("status") == 0 && n_sent > 0 && sim_lists == 1);
    sim_n = 2;
    CHECK(run("settings reset") == 1 && n_sent == 0 && sim_lists == 1);
    CHECK(run("-i 1 settings reset") == 0 && count(1, 0xA2, 0xFE) == 1 && sim_lists == 1);
    sim_locked = 2;
    CHECK(run("settings reset") == 1 && n_sent == 0 && sim_lists == 1);
    sim_locked = 0;
    sim_n = 1;
}

static void test_edid_arguments(void) {
    sim_n = 1;
    /* Words the subcommand does not take: usage error, nothing sent */
    CHECK(run("edid default 1080p --save") == 1 && n_sent == 0);
    CHECK(run("edid default 1080p") == 1 && n_sent == 0);
    CHECK(run("edid default --sav") == 1 && n_sent == 0);
    CHECK(run("edid set 1080p --sav") == 1 && n_sent == 0);
    CHECK(run("edid set 1080p --save --save") == 1 && n_sent == 0);
    CHECK(run("edid set --save 1080p") == 1 && n_sent == 0);
    CHECK(run("edid set --save") == 1 && n_sent == 0);
    CHECK(run("edid set") == 1 && n_sent == 0);
    CHECK(run("edid info now") == 1 && n_sent == 0);
    CHECK(run("edid show") == 1 && n_sent == 0);
    CHECK(run("edid get --save") == 1 && n_sent == 0);
    CHECK(remove("--save") != 0);                           /* and no file of that name */
    char line[256];
    snprintf(line, sizeof line, "edid get %s more", name);
    CHECK(run(line) == 1 && n_sent == 0);
    /* The forms of the usage text */
    if (access("/dev/full", W_OK) == 0) CHECK(run("edid export 1080p /dev/full") == 1);     /* a full disk is a failure */
    CHECK(run("edid set 1080p") == 0 && count(0, 0xA3, 0x03) == 1 && last(0xA3, 0x03)[2] == 0);
    CHECK(run("edid set 1080p --save") == 0 && count(0, 0xA3, 0x03) == 1 && last(0xA3, 0x03)[2] == EDID_APPLY_SAVE);
    CHECK(run("edid") == 0 && run("edid info") == 0 && count(0, 0xA3, 0x01) + count(0, 0xA3, 0x03) == 0);
    CHECK(run("edid get") == 0 && count(0, 0xA3, 0x01) + count(0, 0xA3, 0x03) == 0);
    snprintf(line, sizeof line, "edid get %s", name);
    CHECK(run(line) == 0 && file_size() == 256);
    CHECK(run("edid default") == 0 && count(0, 0xA3, 0x03) == 1 && last(0xA3, 0x03)[2] == EDID_APPLY_DEFAULT);
    CHECK(run("edid default --save") == 0 && count(0, 0xA3, 0x03) == 1
          && last(0xA3, 0x03)[2] == (EDID_APPLY_DEFAULT | EDID_APPLY_SAVE));
    /* presets and export need no stick and look for none */
    sim_n = 0;
    CHECK(run("edid presets") == 0 && sim_lists == 0);
    CHECK(run("edid export 1080p") == 1 && sim_lists == 0);
    CHECK(run("edid export") == 1 && sim_lists == 0);
    snprintf(line, sizeof line, "edid export 1080p %s more", name);
    CHECK(run(line) == 1 && sim_lists == 0);
    remove(name);
    snprintf(line, sizeof line, "edid export 1080p %s", name);
    CHECK(run(line) == 0 && sim_lists == 0 && file_size() == 256);
}

/* export takes no file name that starts like an option: tried in an empty directory of its own */
static void test_export_file_name(void) {
    char dir[sizeof name + 8], here[1024];
    snprintf(dir, sizeof dir, "%s.dXXXXXX", name);
    if (!getcwd(here, sizeof here) || !mkdtemp(dir) || chdir(dir) != 0) {
        CHECK(!"a directory to export into");
        return;
    }
    sim_n = 0;
    CHECK(run("edid export 1080p --save") == 1 && sim_lists == 0);
    CHECK(access("--save", F_OK) != 0);
    CHECK(run("edid export 1080p -e.bin") == 1 && access("-e.bin", F_OK) != 0);
    CHECK(run("edid export 1080p ./-e.bin") == 0 && access("-e.bin", F_OK) == 0);
    CHECK(run("edid export 1080p e.bin") == 0 && access("e.bin", F_OK) == 0);
    remove("--save");
    remove("-e.bin");
    remove("e.bin");
    CHECK(chdir(here) == 0);
    CHECK(rmdir(dir) == 0);                 /* so nothing else was written there */
}

static void test_flashread_arguments(void) {
    sim_n = 1;
    /* Not two hexadecimal numbers */
    CHECK(run("flashread zz 10") == 1 && n_sent == 0);
    CHECK(run("flashread 10000 zz") == 1 && n_sent == 0);
    CHECK(run("flashread 10000 10z") == 1 && n_sent == 0);
    CHECK(run("flashread -1 10") == 1 && n_sent == 0);
    CHECK(run("flashread 10000") == 1 && n_sent == 0);
    CHECK(run("flashread") == 1 && n_sent == 0);
    CHECK(run("flashread 10000 10 20") == 1 && n_sent == 0);
    /* Outside the 24-bit address range, or too long */
    CHECK(run("flashread 1000000 8") == 1 && n_sent == 0);
    CHECK(run("flashread ffffff 2") == 1 && n_sent == 0);
    CHECK(run("flashread 10000 0") == 1 && n_sent == 0);
    CHECK(run("flashread 0 100001") == 1 && n_sent == 0);
    CHECK(run("flashread 0 ffffffff") == 1 && n_sent == 0);
    CHECK(run("flashread 0 100000000") == 1 && n_sent == 0);
    /* Good ones read the address they name */
    CHECK(run("flashread 10000 10") == 0 && count(0, 0xF7, 0x01) == 1 && count(0, 0xF7, 0x00) == 2);
    CHECK(!memcmp(last(0xF7, 0x01), "\xF7\x01\x01\x00\x00\x00\x10", 8));
    CHECK(run("flashread ffffff 1") == 0 && !memcmp(last(0xF7, 0x01), "\xF7\x01\xFF\xFF\xFF\x00\x01", 8));
    CHECK(run("flashread 0 100000") == 0 && n_sent == 0x1000 * 33);
    CHECK(n_sent < SENT_MAX);               /* else the simulation would cut it short */
}

/* blank: options that name a side with "off", or both sides, send nothing; --out on a stick without
 * HDMI OUT asks what the stick has and then leaves its blank alone */
static void test_blank_arguments(void) {
    static const char *const bad[] = { "blank off --out", "blank off --capture", "blank off --mute",
                                       "blank red --out --capture", "blank --out", "blank red blue" };
    sim_n = 1;
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) CHECK(run(bad[i]) != 0 && n_sent == 0);

    cfg[0][0x0B] = 0x20 | 0x40 | 1;                         /* MS2130: black in the capture, muted */
    CHECK(run("blank red --out") != 0);
    CHECK(n_sent == 1 && last(0xA2, 0x0B)[2] == 0 && cfg[0][0x0B] == (0x20 | 0x40 | 1));
    CHECK(run("blank off") == 0 && cfg[0][0x0B] == 0);

    cfg[0][0x0B] = 0x80;                                    /* MS2131: has an HDMI OUT */
    CHECK(run("blank red --out") == 0 && cfg[0][0x0B] == (0x10 | 3));
    CHECK(run("blank on --capture --mute") == 0 && cfg[0][0x0B] == (0x20 | 0x40 | 1));
    cfg[0][0x0B] = 0xFF;
}

/* latency: three values, extreme only on firmware that has it */
static void test_latency(void) {
    sim_n = 1;
    memset(cfg, 0, sizeof cfg);
    sim_proto = 19;
    CHECK(run("latency extreme --save") == 1 && count(-1, 0xA2, -1) == 0);
    CHECK(run("latency low") == 0 && cfg[0][1] == 1);
    sim_proto = 20;
    CHECK(run("latency extreme") == 0 && cfg[0][1] == 2 && cfg[1][1] == 0);
    CHECK(run("latency --save") == 0 && cfg[0][1] == 2 && cfg[1][1] == 2);
    CHECK(run("latency low --save") == 0 && cfg[0][1] == 1 && cfg[1][1] == 1);
    CHECK(run("latency tearfree") == 0 && cfg[0][1] == 0 && cfg[1][1] == 1);
    CHECK(run("latency low extreme") == 1 && run("latency fast") == 1 && cfg[0][1] == 0);
    sim_proto = 17;
}

/* pillarbox native: key 0x02 = 2 from protocol 22 on, nothing is set on firmware without it */
static void test_pillarbox_native(void) {
    sim_n = 1;
    memset(cfg, 0, sizeof cfg);
    sim_proto = 21;
    CHECK(run("pillarbox native --save") == 1 && count(-1, 0xA2, -1) == 0);
    CHECK(run("pillarbox on") == 0 && cfg[0][2] == 1);
    sim_proto = 22;
    CHECK(run("pillarbox native") == 0 && cfg[0][2] == 2 && cfg[1][2] == 0);
    int code;
    CHECK(output("json", "\"layout\":\"native\"", &code) == 1 && code == 0);
    CHECK(run("pillarbox --save") == 0 && cfg[0][2] == 2 && cfg[1][2] == 2);
    CHECK(run("pillarbox off --save") == 0 && cfg[0][2] == 0 && cfg[1][2] == 0);
    CHECK(run("pillarbox on native") == 1 && run("pillarbox 2") == 1 && cfg[0][2] == 0);
    CHECK(run("status") == 0 && count(-1, 0xA1, 18) == 1);
    CHECK(run("json") == 0 && count(-1, 0xA1, 18) == 1);
    sim_proto = 17;
}

/* What status and json say of the latency: low and extreme are two bits of status page 4, and low alone is
 * not extreme */
static void test_latency_status(void) {
    static const char *const frc[3] = { "FRC mode   : tearfree (", "FRC mode   : low (", "FRC mode   : extreme:" };
    static const char *const json[3] = { "\"latency\":\"tearfree\",\"low_latency\":false",
                                         "\"latency\":\"low\",\"low_latency\":true",
                                         "\"latency\":\"extreme\",\"low_latency\":true" };
    int code;
    sim_n = 1;
    sim_proto = 20;
    memset(cfg, 0, sizeof cfg);
    for (int set = 0; set < 3; set++) {
        cfg[0][1] = (uint8_t)set;
        for (int i = 0; i < 3; i++) {
            CHECK(output("status", frc[i], &code) == (i == set) && code == 0);
            CHECK(output("json", json[i], &code) == (i == set) && code == 0);
        }
    }
    sim_proto = 19;                                         /* firmware before extreme: the bit means nothing */
    CHECK(output("status", frc[1], &code) == 1 && output("json", json[1], &code) == 1);
    cfg[0][1] = 0;
    sim_proto = 17;
}

/* fast-usb: key 0x0C live and 0x8C saved, and nothing is set on firmware without it */
static void test_fast_usb(void) {
    sim_n = 1;
    memset(cfg, 0, sizeof cfg);
    sim_proto = 19;
    CHECK(run("fast-usb on --save") == 1 && count(-1, 0xA2, -1) == 0);
    sim_proto = 20;
    CHECK(run("fast-usb on") == 0 && cfg[0][0x0C] == 1 && cfg[1][0x0C] == 0);
    CHECK(run("fast-usb --save") == 0 && cfg[0][0x0C] == 1 && cfg[1][0x0C] == 1);
    CHECK(run("fast-usb off --save") == 0 && cfg[0][0x0C] == 0 && cfg[1][0x0C] == 0);
    CHECK(run("fast-usb fast") == 1 && cfg[0][0x0C] == 0);
    sim_proto = 17;
}

/* The USB bus clock in status and json: 250 MHz, 320 while a stream runs with fast-usb, or 309 for 2560x1440 at
 * 60 fps (status page 9, d4). With protocol 23 it was 336 for both; firmware without fast-usb has no such line */
static void test_usb_bus_status(void) {
    int code;
    sim_n = 1;
    sim_proto = 20;
    sim_usb_fast = 0;
    CHECK(output("status", "USB bus    : 250 MHz", &code) == 1 && code == 0);
    CHECK(output("status", "320", &code) == 0);
    CHECK(output("json", "\"usb_bus_mhz\":250,", &code) == 1 && code == 0);
    sim_usb_fast = 1;
    CHECK(output("status", "USB bus    : 320 MHz", &code) == 1 && code == 0);
    CHECK(output("status", "USB bus    : 250", &code) == 0);
    CHECK(output("json", "\"usb_bus_mhz\":320,", &code) == 1 && code == 0);
    sim_proto = 21;
    sim_usb_fast = 2;
    CHECK(output("status", "USB bus    : 309 MHz", &code) == 1 && code == 0);
    CHECK(output("json", "\"usb_bus_mhz\":309,", &code) == 1 && code == 0);
    sim_proto = 23;
    CHECK(output("status", "USB bus    : ? MHz", &code) == 1 && code == 0);     /* 23 had no 2 */
    CHECK(output("json", "\"usb_bus_mhz\":null,", &code) == 1 && code == 0);
    sim_usb_fast = 1;
    CHECK(output("status", "USB bus    : 336 MHz", &code) == 1 && code == 0);
    CHECK(output("json", "\"usb_bus_mhz\":336,", &code) == 1 && code == 0);
    sim_proto = 24;
    CHECK(output("status", "USB bus    : 320 MHz", &code) == 1 && code == 0);
    CHECK(output("json", "\"usb_bus_mhz\":320,", &code) == 1 && code == 0);
    sim_usb_fast = 2;
    CHECK(output("status", "USB bus    : 309 MHz", &code) == 1 && code == 0);
    CHECK(output("json", "\"usb_bus_mhz\":309,", &code) == 1 && code == 0);
    sim_usb_fast = 0;
    CHECK(output("status", "USB bus    : 250 MHz", &code) == 1 && code == 0);
    sim_usb_fast = 3;                                       /* a level this tool doesn't know */
    CHECK(output("status", "USB bus    : ? MHz", &code) == 1 && code == 0);
    CHECK(output("json", "\"usb_bus_mhz\":null,", &code) == 1 && code == 0);
    sim_proto = 19;
    CHECK(output("status", "USB bus", &code) == 0 && code == 0 && output("json", "usb_bus_mhz", &code) == 0);
    sim_usb_fast = 0;
    sim_proto = 17;
}

/* The SDRAM clock (status page 9, d3): bits 2..0 say which, 4 = the 273 MHz of 2560x1440 at 60 fps, and bits 6
 * and 7 are the boot test for 282 MHz, whatever the clock is */
static void test_sdram_status(void) {
    static const char *const mhz[5] = { "180", "210", "282", NULL, "273" };
    char want[64];
    int code;
    sim_n = 1;
    sim_proto = 21;
    for (int i = 0; i < 5; i++) {
        sim_sdram = (uint8_t)i;
        snprintf(want, sizeof want, "SDRAM      : %s MHz, not tested", mhz[i] ? mhz[i] : "?");
        CHECK(output("status", want, &code) == 1 && code == 0);
        snprintf(want, sizeof want, "\"sdram_mhz\":%s,\"sdram_282_tested\":false,", mhz[i] ? mhz[i] : "null");
        CHECK(output("json", want, &code) == 1 && code == 0);
    }
    sim_sdram = 0xC4;
    CHECK(output("status", "SDRAM      : 273 MHz, 282 MHz test at boot passed", &code) == 1 && code == 0);
    CHECK(output("json", "\"sdram_mhz\":273,\"sdram_282_tested\":true,\"sdram_282_ok\":true,", &code) == 1 && code == 0);
    sim_sdram = 0x44;
    CHECK(output("status", "SDRAM      : 273 MHz, 282 MHz test at boot failed", &code) == 1 && code == 0);
    sim_proto = 15;                                         /* firmware before the clock was reported */
    CHECK(output("status", "SDRAM", &code) == 0 && code == 0 && output("json", "sdram_mhz", &code) == 0);
    sim_sdram = 0;
    sim_proto = 17;
}

/* The individual switches cannot disable an option forced on by extreme. */
static void test_extreme_override(void) {
    int code;
    sim_n = 1;
    sim_proto = 20;
    memset(cfg, 0, sizeof cfg);
    CHECK(run("latency extreme --save") == 0);
    CHECK(messages("fast-usb off --save", "extreme overrides", &code) == 1 && code == 0);
    CHECK(messages("fast-sdram off --save", "latency low --save", &code) == 1 && code == 0);
    CHECK(messages("first-copy off", "extreme overrides", &code) == 1 && code == 0);
    CHECK(cfg[0][1] == 2 && cfg[1][1] == 2);
    CHECK(run("latency low --save") == 0);
    CHECK(messages("fast-usb off", "extreme overrides", &code) == 0 && code == 0);
    CHECK(messages("first-copy off", "extreme overrides", &code) == 0 && code == 0);
    sim_proto = 17;
}

/* What only some boards have: the MS2130S answers these settings as unknown, and has neither clock in its status */
static int prints(const char *line, const char *text) {
    int code, found = output(line, text, &code);
    return code ? -1 : found != 0;
}
static void test_board_settings(void) {
    int code;
    sim_n = 1; sim_proto = 20;
    memset(cfg, 0, sizeof cfg);
    sim_sdram = 3;                                          /* MS2130 / MS2131: PLL2 not locked */
    CHECK(prints("status", "SDRAM      : ? MHz") == 1 && prints("status", "USB bus    : 250 MHz") == 1);
    sim_unknown = 1u << 7;
    CHECK(messages("hdr on", "no HDR setting", &code) == 1 && code == 1);
    sim_ms2130s = 1; sim_maker = "open-ms2130";
    for (; sim_ms2130s <= 2; sim_ms2130s++) {
        CHECK(prints("status", "SDRAM ") == 0 && prints("status", "USB bus") == 0 && prints("json", "usb_bus_mhz") == 0);
        sim_proto = 22;
        cfg[0][2] = 1;
        CHECK(prints("status", ", pillarbox") == 1);
        CHECK(prints("json", "\"layout\":\"pillarbox\"") == 1);
        cfg[0][2] = 0;
        CHECK(run("pillarbox native --save") == 1 && count(-1, 0xA2, -1) == 0);
        CHECK(cfg[0][2] == 0 && cfg[1][2] == 0);
        sim_proto = 20;
    }
    sim_ms2130s = 2;
    sim_unknown = 1u << 1 | 1u << 9 | 1u << 12;
    CHECK(messages("latency extreme --save", "does not have this setting", &code) == 1 && code == 1);
    CHECK(messages("latency", "does not have this setting", &code) == 1 && code == 1);
    CHECK(messages("fast-usb on", "does not have this setting", &code) == 1 && code == 1);
    CHECK(messages("fast-sdram on", "does not have this setting", &code) == 1 && code == 1);
    sim_ms2130s = 0; sim_maker = NULL; sim_unknown = 0; sim_sdram = 0; sim_proto = 17;
}

/* restart --reload: only sent to firmware that says it can, and what the stick does afterwards */
static void test_reload(void) {
    int code;
    sim_n = 1;
    /* plain restart: unchanged, and no reload request */
    CHECK(run("restart") == 1 && count(0, 0xB6, 0xFF) == 1 && count(-1, 0xA4, -1) == 0);   /* the stick still answers */
    CHECK(run("restart now") == 1 && n_sent == 0);
    CHECK(run("restart --reload now") == 1 && n_sent == 0);
    CHECK(run("restart --reboot") == 1 && n_sent == 0);

    /* older firmware, and firmware without the capability bit: nothing is sent */
    sim_proto = 18; sim_build = 0x07;
    CHECK(run("restart --reload") == 1 && count(-1, 0xA4, -1) == 0 && count(-1, 0xB6, -1) == 0);
    sim_proto = 19; sim_build = 0x03;
    CHECK(run("restart --reload") == 1 && count(-1, 0xA4, -1) == 0 && count(-1, 0xB6, -1) == 0);

    /* the firmware refuses (no image, image without the catch, anything new). 5 means that it has only just started,
       from older firmware that the chip can't do it */
    sim_build = 0x06;
    for (sim_proto = 24; sim_proto <= 25; sim_proto++) for (sim_reload_result = 1; sim_reload_result <= 7; sim_reload_result++)
        CHECK(run("restart --reload") == 1 && count(0, 0xA4, 1) == (sim_reload_result == 5 && sim_proto == 25 ? 20 : 1) && !sim_away);
    sim_proto = 24; sim_reload_result = 5; CHECK(messages("restart --reload", "0xFF10 is not 2", &code) == 1 && code == 1);
    sim_proto = 25; sim_reload_result = 6; CHECK(messages("restart --reload", "0xFF10 is not 2", &code) == 1 && code == 1);
    sim_proto = 25; sim_reload_result = 5; CHECK(messages("restart --reload", "try again", &code) == 1 && code == 1);
    sim_proto = 19; sim_reload_result = 0;

    /* agreed: 'L' 'D', and the stick comes back */
    sim_back = BACK_FW; sim_silent = 0;
    CHECK(run("restart --reload") == 0 && count(0, 0xA4, 1) == 1 && last(0xA4, 1)[2] == 'L' && last(0xA4, 1)[3] == 'D');
    CHECK(count(-1, 0xB6, -1) == 0);                        /* never the plain reset on top */
    sim_silent = 5;                                         /* silent while the loader reads the flash */
    CHECK(run("restart --reload") == 0);
    /* it comes back as the ROM loader; one that was there before does not count */
    sim_back = BACK_ROM; sim_silent = 2;
    CHECK(run("restart --reload") == 1 && sim_away == 1);
    sim_back = BACK_FW; sim_roms = 1;
    CHECK(run("restart --reload") == 0);
    sim_back = BACK_NEVER;
    CHECK(run("restart --reload") == 1 && sim_lists > 50);
    sim_roms = 0;
    CHECK(run("restart --reload") == 1 && sim_lists > 50);
    /* it never leaves: silent for good, or still answering */
    sim_back = BACK_FW; sim_silent = 1000;
    CHECK(run("restart --reload") == 1 && sim_lists == 2);  /* opened, ROM loaders counted, no search */
    sim_back = BACK_STAYS; sim_silent = 0;
    CHECK(run("restart --reload") == 1 && sim_lists == 2);

    /* two sticks: only the chosen one, known again by its serial */
    sim_n = 2; sim_back = BACK_FW;
    CHECK(run("restart --reload") == 1 && n_sent == 0);
    CHECK(run("-i 1 restart --reload") == 0 && count(1, 0xA4, 1) == 1 && count(0, -1, -1) == 0);
    sim_back = BACK_NEVER;
    CHECK(run("-s SIM0 restart --reload") == 1 && count(0, 0xA4, 1) == 1 && count(1, -1, -1) == 0);

    /* Both sticks use the fallback serial. The one left on USB cannot confirm a reload. */
    sim_duplicate_serial = 1;
    for (int i = 0; i < 2; i++) {
        const char *cmd = i ? "-i 1 restart --reload" : "-i 0 restart --reload";
        sim_back = BACK_NEVER;
        CHECK(run(cmd) == 1 && sim_lists > 50 && count(i, 0xA4, 1) == 1);
        sim_back = BACK_ROM;
        CHECK(messages(cmd, "-b ms2130 IMAGE", &code) == 1 && code == 1);
        sim_back = BACK_FW;
        CHECK(run(cmd) == 0 && sim_away_lists >= 3);
    }
    sim_duplicate_serial = 0;
    sim_n = 1;

    /* the same on both boards (the sticks above are MS2130s): an MS2131 gets the request too,
       and a card that comes back as the ROM loader is told the board to name to the flash tool */
    for (sim_ms2131 = 0; sim_ms2131 <= 1; sim_ms2131++) {
        sim_maker = "open-ms2130";
        sim_back = BACK_FW; sim_silent = 2;
        CHECK(run("restart --reload") == 0 && count(0, 0xA4, 1) == 1 && count(-1, 0xB6, -1) == 0);
        sim_back = BACK_ROM;
        CHECK(messages("restart --reload", sim_ms2131 ? "-b ms2131 IMAGE" : "-b ms2130 IMAGE", &code) == 1 && code == 1);
        CHECK(messages("restart --reload", sim_ms2131 ? "-b ms2130 IMAGE" : "-b ms2131 IMAGE", &code) == 0 && code == 1);
        sim_build = 0x03;                                   /* a build without the bit: nothing is sent */
        CHECK(run("restart --reload") == 1 && count(-1, 0xA4, -1) == 0);
        sim_build = 0x06;
        sim_reload_result = 1;                              /* "not in this build": refused, the stick stays */
        CHECK(messages("restart --reload", "Refused by the firmware", &code) == 1 && code == 1 && !sim_away);
        sim_reload_result = 0;
    }
    sim_ms2131 = 0;

    /* an MS2130S: its ROM loader has another ID */
    {
        sim_ms2130s = 1;
        sim_back = BACK_FW; sim_silent = 0;
        CHECK(run("restart --reload") == 0 && count(0, 0xA4, 1) == 1 && count(-1, 0xB6, -1) == 0);
        sim_back = BACK_ROM;
        CHECK(messages("restart --reload", "345f:0001", &code) == 1 && code == 1);
        CHECK(messages("restart --reload", "-b ms2130s IMAGE", &code) == 1 && code == 1);
        sim_ms2130s = 2;
        CHECK(messages("restart --reload", "-b ms2131s IMAGE", &code) == 1 && code == 1);
        sim_reload_result = 5;
        CHECK(messages("restart --reload", "try again", &code) == 1 && code == 1 && !sim_away && count(0, 0xA4, 1) == 20);
        sim_reload_result = 0; sim_ms2130s = 0;
    }
    sim_maker = NULL;
    sim_proto = 17; sim_build = 0; sim_back = BACK_FW;
    sim_armed = sim_away = 0;
}

int main(void) {
    const char *dir = getenv("TMPDIR");
    int fd;
    if (!dir || !dir[0]) dir = "/tmp";
    if (strchr(dir, ' ') || snprintf(name, sizeof name, "%s/ctl_testXXXXXX", dir) >= (int)sizeof name) {
        fprintf(stderr, "ctl_test: TMPDIR is too long or has a space: %s\n", dir);
        return 1;
    }
    if ((fd = mkstemp(name)) < 0) {
        perror(name);
        return 1;
    }
    close(fd);
    report = fdopen(dup(1), "w");           /* the tool's own messages are not shown */
    if (!report || !freopen("/dev/null", "w", stdout) || !freopen("/dev/null", "w", stderr)) {
        perror("ctl_test: cannot redirect the output");
        remove(name);
        return 1;
    }
    memset(cfg, 0xFF, sizeof cfg);

    test_several_sticks();
    test_locked_stick();
    test_busy_interface();
    test_ms2131_manufacturer();
    test_list_error();
    test_one_list();
    test_edid_arguments();
    test_export_file_name();
    test_flashread_arguments();
    test_blank_arguments();
    test_latency();
    test_pillarbox_native();
    test_latency_status();
    test_fast_usb();
    test_board_settings();
    test_usb_bus_status();
    test_sdram_status();
    test_extreme_override();
    test_reload();
    remove(name);
    if (!failed) fputs("ctl: all tests passed\n", report);
    return failed;
}
