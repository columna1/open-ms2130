/* SPDX-License-Identifier: MIT */
/*
 * tools/open_ms2130_flash.c against simulated cards: libusb is replaced by the functions below.
 * With -DFLASH_SIM_HIDCLASS the tool is built as for Windows, and the test is the HID class
 * driver in between: reports must fit the card's report descriptor, and there are no vendor
 * requests. Every check has to come out the same, over the slow protocol alone.
 */
#include <libusb.h>
#define TEST_TOOL
#define TEST_GOES_ON
#include "test_common.h"
#include <unistd.h>
#include <time.h>

static uint16_t sim_vid, sim_pid, sim_board;    /* sim_board = what a fast card's firmware is made for */
static int sim_fast, sim_break, sim_erases, sim_writes, sim_last_page;
static int sim_reads;    /* pages read from the flash */
static const char *sim_watch;   /* a file that must not be there while the flash is read */
static int sim_watched;

static void sim_read(void) {
    FILE *f;
    sim_reads++;
    if (sim_watch && (f = fopen(sim_watch, "rb"))) { sim_watched++; fclose(f); }
}
static uint8_t sim_flash[0x20000], page_buf[256];
static unsigned page_no, page_pos;
static int sim_keep, sim_busy, sim_early;
static int sim_lazy;    /* erases a sector only when its first page comes: open-ms213x on the MS2130S */
static int sim_pins;    /* 0xF01F: without bit 4 the flash is off its pins (stock MS2131S), reads give FF */
static int sim_old;         /* open-ms213x from before it knew the report ID in front */
static int sim_vendor_reqs;
/* Starting the image without a replug: what status page 4 says, the firmware's answer to the reload
   command, how often that command came, and what the card does once the answer was read: stay silent
   for some requests, leave USB, and be listed again later as itself, as the ROM loader, or never */
enum { BACK_FW, BACK_ROM, BACK_NEVER, BACK_STAYS };
static uint8_t sim_proto, sim_build, sim_reload_result;
static int sim_reloads, sim_back, sim_armed, sim_away, sim_silent, sim_away_lists, sim_lists, sim_roms;
static int sim_stale;       /* listings that still have the card after it left: only Windows has those */
static int sim_twin;        /* a second card with the same serial number, plugged in after the card was opened */
static int sim_opened;      /* the card was opened again after its restart */
static int sim_trial;       /* so often the new firmware's flash still reads 00 00 instead of its magic: its trial boot */
static int sim_heads;       /* how often the start of the flash was read after the restart */

/* One listing. Is the card in it (see sim_is_rom for as what), and another card's ROM loader? */
static int sim_listing(int *other_rom) {
    sim_lists++;
    *other_rom = sim_roms && sim_lists > 1;     /* there since the card was opened */
    if (!sim_away) return 1;
    if (sim_stale > 0) { sim_stale--; return 1; }
    if (sim_away_lists < 3) sim_away_lists++;   /* away: not listed, then back in the third listing */
    return sim_back != BACK_NEVER && sim_away_lists >= 3;
}
static int sim_is_rom(void) { return sim_away && sim_back == BACK_ROM; }

static int sim_s(void) { return sim_vid == 0x345F && (sim_pid == 0x2132 || sim_pid == 0x2133 || sim_pid == 1); }
static void sim_erase(void) {
    uint8_t serial[8];
    memcpy(serial, sim_flash + 0xFC40, sizeof serial);
    memset(sim_flash, 0xFF, sim_lazy ? 0x1000 : sizeof sim_flash);
    if (sim_keep) memcpy(sim_flash + 0xFC40, serial, sizeof serial);
    sim_erases++;
}
static int sim_program(unsigned page, const uint8_t *d) {
    if (sim_busy) sim_early++;
    if (sim_lazy && page && !(page & 15)) memset(sim_flash + page * 256, 0xFF, 0x1000);
    if (sim_break && sim_writes == sim_break) return LIBUSB_ERROR_NO_DEVICE;
    for (unsigned i = 0; i < 256; i++) sim_flash[page * 256 + i] &= d[i];
    sim_writes++;
    sim_last_page = (int)page;
    return 0;
}

static int sim_transfer(libusb_device_handle *h, uint8_t type, uint8_t req, uint16_t value, uint16_t index,
                        unsigned char *d, uint16_t len, unsigned timeout) {
    static uint8_t resp[8];
    (void)h; (void)timeout;
    if (index != 4) return LIBUSB_ERROR_PIPE;
    if (sim_away && !sim_opened) {
        if (sim_silent > 0) { sim_silent--; return LIBUSB_ERROR_TIMEOUT; }
        return LIBUSB_ERROR_NO_DEVICE;
    }
    if ((type & 0x60) == 0x40) {
        sim_vendor_reqs++;
        if (!sim_fast) return LIBUSB_ERROR_PIPE;
        switch (req) {
            case 1:
                if (!sim_s() && value != sim_board) return LIBUSB_ERROR_PIPE;
                sim_erase();
                return 0;
            case 2: { int r = sim_program(value, d); return r ? r : len; }
            case 3: sim_read(); memcpy(d, sim_flash + value * 256, len); return len;
            case 4: memcpy(d, "OF\1\2\0\0\0\0", 8); return 8;
        }
        return LIBUSB_ERROR_PIPE;
    }
    /* the report ID on the S chips, and on open-ms213x for a host that sends or asks for 9 bytes */
    unsigned id = sim_s() || (sim_fast && len > 8) ? 1 : 0;
    if (sim_old) {                              /* takes the ID for the op code, answers 8 bytes */
        if (type & 0x80) memset(d, 0, len);
        return len;
    }
    if (type & 0x80) {
        if (len < 8 + id) return LIBUSB_ERROR_PIPE;
        memset(d, 0, len);
        d[0] = (uint8_t)id;
        memcpy(d + id, resp, 8);
        if (sim_armed && sim_back != BACK_STAYS) sim_away = 1;
        sim_armed = 0;
        return len;
    }
    if (len != 8 + id || (!sim_s() && id && d[0] != 1)) return LIBUSB_ERROR_PIPE;
    d += id;
    sim_armed = 0;
    if (d[0] == 0xA1 && sim_proto) {            /* open-ms213x's status op; others leave the answer as it was */
        memset(resp, 0, 8);
        resp[0] = 0xA1; resp[1] = d[1];
        if (d[1] == 4) { resp[2] = sim_proto; resp[6] = sim_build; }
    }
    if (sim_pid == 1 && d[0] == 0xC6 && d[1] == 0xFE && d[2] == 1) {    /* the S ROM loader resets into the image */
        sim_reloads++;
        if (sim_back == BACK_STAYS) return len;
        sim_away = 1; sim_pid = sim_board;
        return LIBUSB_ERROR_TIMEOUT;
    }
    if (d[0] == 0xA4) {
        sim_reloads++;
        memset(resp, 0, 8);
        if (sim_proto >= 19) {
            resp[0] = 0xA4; resp[1] = d[1];
            resp[2] = d[1] == 1 && d[2] == 'L' && d[3] == 'D' ? sim_reload_result : 2;
            sim_armed = resp[2] == 0;
        }
    }
    if (d[0] == 0xB5 && d[1] == 0xF0 && d[2] == 0x1F) { memset(resp, 0, 8); memcpy(resp, d, 3); resp[3] = (uint8_t)sim_pins; }
    if (d[0] == 0xB6 && d[1] == 0xF0 && d[2] == 0x1F) sim_pins = d[3];
    if (d[0] == 0xFE && (sim_pins & 0x10)) {
        sim_erase();
        if (sim_busy) sim_flash[0xFFFF] = 0; /* first page blank, last page still busy */
    }
    if ((d[0] == 0xF7 || d[0] == 0xF8) && d[1]) {
        page_no = (unsigned)(d[2] << 8 | d[3]);
        page_pos = 0;
        if (d[0] == 0xF7) {
            if (page_no == 255 && sim_busy && !--sim_busy) sim_flash[0xFFFF] = 0xFF;
            sim_read();
            memcpy(page_buf, sim_flash + page_no * 256, 256);
            if (!(sim_pins & 0x10)) memset(page_buf, 0xFF, 256);
            if (sim_opened && !page_no) {
                sim_heads++;
                if (sim_trial) { sim_trial--; page_buf[0] = page_buf[1] = 0; }
            }
        }
    } else if (d[0] == 0xF7) memcpy(resp, page_buf + d[6], 8);
    else if (d[0] == 0xF8) {
        for (unsigned i = 2; i < 8 && page_pos < 256; i++) page_buf[page_pos++] = d[i];
        if (page_pos == 256 && (sim_pins & 0x10)) { int r = sim_program(page_no, page_buf); if (r) return r; }
    }
    return len;
}

#ifndef FLASH_SIM_HIDCLASS
static struct libusb_interface_descriptor sim_if = { .bInterfaceClass = LIBUSB_CLASS_HID, .bInterfaceNumber = 4 };
static struct libusb_interface sim_ifs = { &sim_if, 1 };
static struct libusb_config_descriptor sim_cfg = { .bNumInterfaces = 1, .interface = &sim_ifs };
static int sim_config(libusb_device *d, struct libusb_config_descriptor **c) { (void)d; *c = &sim_cfg; return 0; }
/* Without hotplug notifications only a new context discovers the returning card: one of its own, or a new default one */
static int sim_new_default;
static int sim_init(libusb_context **ctx) {
    if (ctx) *ctx = (libusb_context *)&sim_away;
    else sim_new_default = sim_away;
    return 0;
}
static ssize_t sim_list(libusb_context *c, libusb_device ***l) {
    static libusb_device *devs[4];
    int n = 0, other_rom, here = sim_listing(&other_rom);
    if (sim_away && !c && !sim_new_default) return LIBUSB_ERROR_NO_DEVICE;
    if (other_rom) devs[n++] = (libusb_device *)&sim_ifs;
    if (here) devs[n++] = (libusb_device *)&sim_cfg;
    if (sim_twin && sim_lists > 1) devs[n++] = (libusb_device *)&sim_if;
    devs[n] = NULL;
    *l = devs;
    return n;
}
static int sim_desc(libusb_device *d, struct libusb_device_descriptor *dd) {
    (void)d;
    memset(dd, 0, sizeof *dd);
    dd->idVendor = sim_vid; dd->idProduct = sim_pid;
    if (d == (libusb_device *)&sim_ifs || (d == (libusb_device *)&sim_cfg && sim_is_rom())) {
        dd->idVendor = (sim_pid == 0x2132 || sim_pid == 0x2133) ? 0x345F : 0x534D;
        dd->idProduct = (sim_pid == 0x2132 || sim_pid == 0x2133) ? 0x0001 : 0x2130;
    }
    return 0;
}
static int sim_open(libusb_device *d, libusb_device_handle **h) { *h = (libusb_device_handle *)d; return 0; }
static int sim_claim(void) { sim_opened = sim_away; return 0; }
#endif

/* Advance the erase timeout without waiting 15 seconds in the test. */
static int sim_clock(clockid_t id, struct timespec *t) {
    static time_t seconds;
    (void)id;
    t->tv_sec = seconds;
    t->tv_nsec = 0;
    seconds += 5;
    return 0;
}
/* The real one refuses a second or more in tv_nsec, and then doesn't wait at all */
static int sim_sleep(const struct timespec *t, struct timespec *left) {
    (void)left;
    if (t->tv_nsec < 0 || t->tv_nsec > 999999999L) { fprintf(stderr, "FAILED: a sleep that would not wait\n"); exit(1); }
    return 0;
}
#define nanosleep sim_sleep
#define clock_gettime sim_clock
#define libusb_control_transfer sim_transfer
#define libusb_get_device(h) ((void)(h), (libusb_device *)0)
#define libusb_get_bus_number(d) ((void)(d), 0)   /* host_awake(): no such bus, nothing is opened */
#define libusb_get_active_config_descriptor sim_config
#define libusb_free_config_descriptor(c) (void)(c)
#define libusb_get_device_list sim_list
#define libusb_free_device_list(l, u) (void)(l)
#define libusb_get_device_descriptor sim_desc
#define libusb_open sim_open
#define libusb_close(h) (void)(h)
__attribute__((unused)) static int sim_string(const void *b) { (void)b; return 0; }
#define libusb_get_string_descriptor_ascii(h, i, b, n) sim_string(b)
#define libusb_set_auto_detach_kernel_driver(h, v) (void)(h)
#define libusb_claim_interface(h, i) ((void)(h), sim_claim())
#define libusb_release_interface(h, i) (void)(h)
#define libusb_init sim_init
#define libusb_exit(c) (void)0
#define libusb_strerror(e) ((void)(e), "simulated")
#define main flash_main
#include "../tools/open_ms2130_flash.c"
#undef main

#ifdef FLASH_SIM_HIDCLASS
static int sim_bad_reports;

/* What the card's report descriptor says: open-ms213x and the S chips have report ID 1, the
 * stock firmware and ROM loader of the MS2130 / MS2131 have none */
static uint8_t sim_report_id(void) { return sim_s() || sim_fast || sim_old; }

static int sim_open, sim_open_at_list;

static int usb_init(void) { return 0; }
static void close_card(void) { sim_open = 0; }
static void release_card(void) { sim_open = 0; }
static void host_awake(void) {}
static const char *usb_strerror(int r) { (void)r; return "simulated"; }
static int card_gone(int r) { return r == LIBUSB_ERROR_NO_DEVICE; }

static int open_card(const char *serial) {
    int other_rom;
    (void)serial;
    (void)sim_listing(&other_rom);
    if (!find_card(sim_vid, sim_pid, &card)) return -1;
    feat_id = sim_report_id();
    feat_len = 9;
    card_open_fw = sim_fast;                    /* the manufacturer string */
    strcpy(card_sn, "20250001");
    sim_open = 1;
    sim_opened = sim_away;
    return 0;
}

/* The listing of the Windows transport, from the same simulated USB as libusb's in the other run */
static int scan_cards(uint16_t pid, int *roms) {
    int other_rom, here = sim_listing(&other_rom);
    if (sim_away && sim_open && !sim_opened) sim_open_at_list++;       /* looked for the card while still holding it */
    *roms = other_rom + (here && (sim_is_rom() || is_rom_of(pid, sim_vid, sim_pid)));
    listed = (here && !sim_is_rom() && sim_vid == VID && sim_pid == pid) + (sim_twin && sim_vid == VID && sim_pid == pid);
    if (strcmp(card_sn, "20250001")) return 0;
    return (here && !sim_is_rom() && sim_vid == VID && sim_pid == pid) + (sim_twin && sim_vid == VID && sim_pid == pid);
}

/* As hidclass.sys: refuse what does not fit the descriptor, leave a report ID of 0 off the wire */
static int os_feature(int get, uint8_t *b, unsigned len, unsigned timeout) {
    unsigned skip = sim_report_id() ? 0 : 1;
    if (len != 9 || b[0] != sim_report_id() || !sim_open) { sim_bad_reports++; return -87; }
    int r = sim_transfer(NULL, get ? 0xA1 : 0x21, get ? 1 : 9, (uint16_t)(0x0300 | b[0]), 4, b + skip,
                         (uint16_t)(len - skip), timeout);
    return r == (int)(len - skip) ? 0 : r < 0 ? r : ERR_IO;
}
#endif

static char name[] = "/tmp/flash_tool_testXXXXXX";
static uint8_t file[S_IMAGE_LEN];
static unsigned file_len;

/* An image with a device descriptor for pid (0 = none), as packed by tools/pack_fw.py */
static void make_image(uint16_t pid, int s, unsigned code_len) {
    uint8_t dev[18] = { 18, 1, 0, 2, 0xEF, 2, 1, 64, 0x5F, 0x34, (uint8_t)pid, (uint8_t)(pid >> 8), 0, 0x21, 1, 2, 3, 1 };
    unsigned h = 0, c = 0, n = HEADER_LEN + code_len;
    memset(file, 0xFF, sizeof file);
    for (unsigned i = HEADER_LEN; i < n; i++) file[i] = (uint8_t)(i * 7 + (i >> 8));
    memset(file + 0x800, 0xFF, 0x200);          /* blank pages in between */
    file[0] = 0x3C; file[1] = 0xC3;
    file[2] = (uint8_t)(code_len >> 8); file[3] = (uint8_t)code_len;
    if (s) file[2] = 0x80;
    file[8] = 0x80; file[9] = file[10] = file[11] = 0;
    if (pid) {
        memcpy(file + 0x1234, dev, 18);
        dev[3] = 3; dev[7] = 9;
        memcpy(file + 0x1246, dev, 18);
    }
    for (unsigned i = 2; i < HEADER_LEN; i++) if (i < 0x0C || i > 0x0F) h += file[i];
    for (unsigned i = HEADER_LEN; i < n; i++) c += file[i];
    file[n] = (uint8_t)(h >> 8); file[n + 1] = (uint8_t)h; file[n + 2] = (uint8_t)(c >> 8); file[n + 3] = (uint8_t)c;
    file_len = n + 4;
}

static void make_card(uint16_t vid, uint16_t pid, int fast) {
    sim_vid = vid; sim_pid = sim_board = pid; sim_fast = fast;
    sim_keep = sim_busy = sim_early = sim_lazy = sim_old = 0;
    sim_break = sim_erases = sim_writes = sim_reads = 0;
    sim_proto = sim_build = sim_reload_result = 0;
    sim_reloads = sim_armed = sim_away = sim_silent = sim_away_lists = sim_roms = sim_stale = sim_twin = 0;
    sim_opened = sim_trial = sim_heads = 0;
    sim_back = BACK_FW;
    sim_pins = 0x10;
    memset(sim_flash, 0x55, sizeof sim_flash);
    if (sim_s()) {                              /* a stock header with its build date */
        memset(sim_flash, 0xFF, HEADER_LEN);
        memcpy(sim_flash, "\x3C\xC3\x80\x00\xFF\xFF\xFF\xFF\x80\x00\x00\x00\x14\x19\x08\x0D", 16);
    }
}

/* The board of the reload cases: each runs for an MS2130 and for an MS2131 */
static uint16_t reload_pid = 0x2131;

/* A card of that board that runs open-ms213x with the reload command */
static void make_reload_card(int fast) {
    make_card(VID, reload_pid, fast);
    sim_fast = 1;                               /* the firmware has the fast protocol; -c only stops its use */
    sim_proto = 19; sim_build = 0x06;
}

/* An image for that board as the build makes it: the code ends with the hand-over catch at CODE 0xF6E3 */
static void make_reload_image(void) {
    static const uint8_t c[8] = { 0x90, 0xFF, 0xFF, 0x74, 0x01, 0xF0, 0x80, 0xFE };
    unsigned sum = 0, n;
    make_image(reload_pid, 0, 0xF6EB);
    n = HEADER_LEN + 0xF6EB;
    memcpy(file + HEADER_LEN + 0xF6E3, c, sizeof c);
    for (unsigned i = HEADER_LEN; i < n; i++) sum += file[i];
    file[n + 2] = (uint8_t)(sum >> 8); file[n + 3] = (uint8_t)sum;
}

static int run(const char *board, const char *flag) {
    char *argv[8] = { (char *)"flash" };
    int argc = 1;
    FILE *f = fopen(name, "wb");
    fwrite(file, 1, file_len, f);
    fclose(f);
    if (board) { argv[argc++] = (char *)"-b"; argv[argc++] = (char *)board; }
    if (flag) argv[argc++] = (char *)flag;
    argv[argc++] = name;
#ifndef FLASH_SIM_HIDCLASS
    devh = NULL;
#endif
    optind = 1;
    sim_lists = 0;
    return flash_main(argc, argv);
}

static uint8_t backup_data[S_IMAGE_LEN + 1];
static size_t backup_len;
static int backup_file;     /* a file is there afterwards, even an empty one */

/* -r to a file that is not there yet; backup_len = 0 when none was made */
static int backup(void) {
    char *argv[] = { (char *)"flash", (char *)"-r", name };
    FILE *f;
    remove(name);
#ifndef FLASH_SIM_HIDCLASS
    devh = NULL;
#endif
    optind = 1;
    sim_lists = 0;
    sim_watch = name;
    int r = flash_main(3, argv);
    sim_watch = NULL;
    backup_len = 0;
    backup_file = 0;
    if ((f = fopen(name, "rb"))) {
        backup_file = 1;
        backup_len = fread(backup_data, 1, sizeof backup_data, f);
        fclose(f);
    }
    return r;
}

#define UNTOUCHED() (sim_erases == 0 && sim_writes == 0)
#define WRITTEN()   (sim_erases == 1 && !memcmp(sim_flash, file, file_len))

int main(void) {
    static const uint16_t pids[4] = { 0x2130, 0x2131, 0x2132, 0x2133 };
    static const char *const names[4] = { "ms2130", "ms2131", "ms2130s", "ms2131s" };
    int fd = mkstemp(name);
    report = fdopen(dup(1), "w");           /* the tool's own messages are not shown */
    if (fd < 0 || !report || !freopen("/dev/null", "w", stdout) || !freopen("/dev/null", "w", stderr)) return 1;
    close(fd);

    for (int im = 0; im < 4; im++) for (int fast = 0; fast < 2; fast++) {
        make_image(pids[im], im >= 2, im >= 2 ? 0x18000 : 0xD0A2);
        for (int c = 0; c < 4; c++) {           /* every image on every card */
            make_card(VID, pids[c], fast);
            CHECK(run(NULL, NULL) == (im != c));
            CHECK(im == c ? WRITTEN() : UNTOUCHED());
            if (im == c) CHECK(sim_last_page == (c >= 2 ? (int)((file_len - 1) / PAGE) : 0));
        }
        for (int b = 0; b < 4; b++) {           /* -b never overrules what the image says */
            make_card(VID, pids[im], fast);
            CHECK(run(names[b], NULL) == (b != im));
            CHECK(b == im ? WRITTEN() : UNTOUCHED());
        }
        for (int rom = 0; rom < 2; rom++) {     /* the ROM loaders don't know their board */
            make_card(rom ? VID : 0x534D, rom ? 0x0001 : 0x2130, 0);
            if (rom) sim_board = pids[im];      /* what it is after the restart */
            CHECK(run(NULL, NULL) == 1 && UNTOUCHED());
            CHECK(run(names[im], NULL) == (rom != (im >= 2)));
            CHECK(rom == (im >= 2) ? WRITTEN() : UNTOUCHED());
        }
    }

    /* from the ROM loader of an MS2130S or MS2131S: started by a reset, unless -n. Back, gone for good, or never left */
    for (int im = 2; im < 4; im++) {
        make_image(pids[im], 1, 0x18000);
        make_card(VID, 0x0001, 0); sim_board = pids[im];
        sim_trial = 9;
        CHECK(run(names[im], NULL) == 0 && WRITTEN() && sim_reloads == 1 && sim_away_lists == 3 && sim_heads == 10);
        make_card(VID, 0x0001, 0); sim_board = pids[im];
        CHECK(run(names[im], "-n") == 0 && WRITTEN() && sim_reloads == 0);
        make_card(VID, 0x0001, 0); sim_board = pids[im];
        sim_back = BACK_NEVER;
        CHECK(run(names[im], NULL) == 1 && WRITTEN() && sim_reloads == 1 && sim_lists > 50);
        make_card(VID, 0x0001, 0); sim_board = pids[im];
        sim_back = BACK_STAYS;
        CHECK(run(names[im], NULL) == 0 && WRITTEN() && sim_reloads == 1);
    }

    /* the S card's own header: another date, USB names or a magic taken out are fine, another kind is refused before the erase */
    for (int im = 2; im < 4; im++) for (int fast = 0; fast < 2; fast++) {
        make_image(pids[im], 1, 0x18000);
        make_card(VID, pids[im], fast);
        sim_flash[0] = sim_flash[1] = 0;
        CHECK(run(NULL, NULL) == 0 && WRITTEN());
        make_card(VID, pids[im], fast);
        memset(sim_flash, 0xFF, PAGE);          /* a broken update, the firmware still runs */
        CHECK(run(NULL, NULL) == 0 && WRITTEN());
        for (unsigned i = 2; i < HEADER_LEN; i++) {
            make_card(VID, pids[im], fast);
            sim_flash[i] ^= 1;
            int ok = i >= 0x0C;
            CHECK(run(NULL, NULL) == !ok && (ok ? WRITTEN() : UNTOUCHED()));
            if (i != 4) continue;
            CHECK(run(names[im], NULL) == 1 && UNTOUCHED());                /* nor with -b */
            CHECK(run(NULL, "-v") == 1 && backup() == 0 && UNTOUCHED());    /* reading is fine */
        }
        make_card(VID, 0x0001, 0); sim_board = pids[im];
        sim_flash[4] ^= 1;                      /* the ROM loader runs because the flash isn't good: go on */
        CHECK(run(names[im], NULL) == 0 && WRITTEN());
    }

    /* the firmware's mark for an image that has worked is no difference, and gets neither into a backup nor onto a card */
    for (int im = 2; im < 4; im++) for (int fast = 0; fast < 2; fast++) {
        make_image(pids[im], 1, 0x18000);
        make_card(VID, pids[im], fast);
        CHECK(run(NULL, NULL) == 0 && WRITTEN());
        sim_flash[0x0C] = 0x4F; sim_flash[0x0D] = 0x4B;
        CHECK(run(NULL, "-v") == 0);
        CHECK(backup() == 0 && backup_len == S_IMAGE_LEN && !memcmp(backup_data, file, S_IMAGE_LEN));
        sim_flash[0x0E] ^= 1;
        CHECK(run(NULL, "-v") == 1);
        file[0x0C] = 0x4F; file[0x0D] = 0x4B;
        make_card(VID, 0x0001, 0); sim_board = pids[im];
        CHECK(run(names[im], NULL) == 0 && sim_flash[0x0C] == 0xFF && sim_flash[0x0D] == 0xFF);
    }
    for (int im = 0; im < 2; im++) for (int fast = 0; fast < 2; fast++) {
        make_image(pids[im], 0, 0xF6EB);
        make_card(VID, pids[im], fast);
        CHECK(run(NULL, NULL) == 0 && WRITTEN());
        sim_flash[0x0C] = 0x4F; sim_flash[0x0D] = 0x4B;
        CHECK(run(NULL, "-v") == 0);
        CHECK(backup() == 0 && !memcmp(backup_data, file, file_len));
        sim_vid = 0x534D; sim_pid = 0x2130;                     /* the same from the ROM loader */
        CHECK(backup() == 0 && !memcmp(backup_data, file, file_len));
        file[0x0C] = 0x4F; file[0x0D] = 0x4B;
        CHECK(run(names[im], NULL) == 0 && sim_flash[0x0C] == 0xFF && sim_flash[0x0D] == 0xFF);
    }

    /* the stock MS2131S firmware leaves the flash off its pins: the tool connects it */
    make_image(0x2133, 1, 0x18000);
    make_card(VID, 0x2133, 0); sim_pins = 0;
    CHECK(run(NULL, NULL) == 0 && WRITTEN());
    sim_pins = 0;
    CHECK(run(NULL, "-v") == 0);
    sim_pins = 0;
    CHECK(backup() == 0 && backup_len == S_IMAGE_LEN && !memcmp(backup_data, sim_flash, S_IMAGE_LEN));
    for (int im = 0; im < 4; im++) {                            /* no backup of an empty flash */
        make_card(VID, pids[im], 0);
        memset(sim_flash, 0xFF, sizeof sim_flash);
        CHECK(backup() == 1 && !backup_file && UNTOUCHED());
    }

    /* an MS2131 that got MS2130 firmware: back with -b, which its firmware would refuse */
    make_image(0x2131, 0, 0xD0A2);
    make_card(VID, 0x2130, 1);
    CHECK(run(NULL, NULL) == 1 && UNTOUCHED());
    CHECK(run("ms2131", NULL) == 0 && WRITTEN());

    /* an image without a known USB ID needs -b, a foreign one is always refused */
    make_image(0, 0, 0xD0A2);
    make_card(VID, 0x2130, 1);
    CHECK(run(NULL, NULL) == 1 && UNTOUCHED());
    CHECK(run("ms2130", NULL) == 0 && WRITTEN());
    make_image(0x2134, 0, 0xD0A2);
    make_card(VID, 0x2130, 1);
    CHECK(run("ms2130", NULL) == 1 && UNTOUCHED());

    /* damaged and cut images */
    make_image(0x2130, 0, 0xD0A2);
    file[0x3000] ^= 1;
    CHECK(run(NULL, NULL) == 1 && UNTOUCHED());
    file[0x3000] ^= 1;
    file_len--;
    CHECK(run(NULL, NULL) == 1 && UNTOUCHED());
    make_image(0x2132, 1, 0x18000);
    file_len = 0x10000;
    CHECK(run(NULL, NULL) == 1 && UNTOUCHED());

    /* a header with no code: 3C C3 and zeros has code length 0 and two checksums of nothing */
    memset(file, 0, 0x34);
    file[0] = 0x3C;
    file[1] = 0xC3;
    file_len = 0x34;
    make_card(0x534D, 0x2130, 1);
    CHECK(run("ms2130", NULL) == 1 && UNTOUCHED());
    make_card(VID, 0x2130, 1);
    CHECK(run("ms2130", NULL) == 1 && UNTOUCHED());

    /* a broken update leaves no header; -v and a second try work */
    make_image(0x2130, 0, 0xD0A2);
    make_card(VID, 0x2130, 1);
    sim_break = 100;
    CHECK(run(NULL, NULL) == 1 && sim_flash[0] == 0xFF);
    CHECK(run(NULL, "-v") == 1);
    sim_break = 0;
    CHECK(run(NULL, NULL) == 0 && !memcmp(sim_flash, file, file_len));
    CHECK(run(NULL, "-v") == 0 && run(NULL, "-c") == 0);

    /* the MS2131's serial number survives an erase of the whole chip */
    for (int fast = 0; fast < 2; fast++) {
        static const uint8_t sn[8] = { 1, 2, 3, 4, 5, 6, 7, 9 };
        make_image(0x2131, 0, 0xD0A2);
        make_card(VID, 0x2131, fast);
        memcpy(sim_flash + SERIAL_ADDR, sn, 8);
        CHECK(run(NULL, NULL) == 0 && WRITTEN() && !memcmp(sim_flash + SERIAL_ADDR, sn, 8));
        CHECK(sim_flash[SERIAL_ADDR - 1] == 0xFF && sim_flash[SERIAL_ADDR + 8] == 0xFF);
    }
    /* A stock firmware's erase takes the serial number, and it is in no image: its page goes first,
       so a break right after it, or anywhere later, leaves it for the second try to keep */
    for (int at = 1; at <= 101; at += 100) {
        static const uint8_t sn[8] = { 3, 1, 4, 1, 5, 9, 2, 6 };
        make_image(0x2131, 0, 0xD0A2);
        make_card(VID, 0x2131, 0);
        sim_keep = 0;
        memcpy(sim_flash + SERIAL_ADDR, sn, 8);
        sim_break = at;
        CHECK(run(NULL, NULL) == 1 && sim_flash[0] == 0xFF && !memcmp(sim_flash + SERIAL_ADDR, sn, 8));
        if (at == 1) CHECK(sim_last_page == (int)(SERIAL_ADDR / PAGE));
        sim_break = 0;
        CHECK(run(NULL, NULL) == 0 && !memcmp(sim_flash, file, file_len) && !memcmp(sim_flash + SERIAL_ADDR, sn, 8));
        CHECK(sim_last_page == 0);  /* the header still goes last */
    }
    {   /* and no page is written twice or left out for it */
        static const uint8_t sn[8] = { 3, 1, 4, 1, 5, 9, 2, 6 };
        int want = 1;
        make_image(0x2131, 0, 0xD0A2);
        for (unsigned p = 0; p < pages_of(file_len); p++) {
            int blank = 1;
            for (unsigned i = 0; i < PAGE && p * PAGE + i < file_len; i++) if (file[p * PAGE + i] != 0xFF) blank = 0;
            want += !blank;
        }
        make_card(VID, 0x2131, 0);
        sim_keep = 0;
        memcpy(sim_flash + SERIAL_ADDR, sn, 8);
        CHECK(run(NULL, NULL) == 0 && WRITTEN() && sim_writes == want && !memcmp(sim_flash + SERIAL_ADDR, sn, 8));
    }
    /* A donor backup must not replace the destination serial or shorten verification. */
    for (int fast = 0; fast < 2; fast++) for (int keep = 0; keep < 2; keep++) {
        static const uint8_t sn[8] = { 9, 8, 7, 6, 5, 4, 3, 2 };
        make_image(0x2131, 0, 0xD0A2);
        file_len = FLASH_LEN;
        memset(file + SERIAL_ADDR, 1, 8);
        file[SERIAL_ADDR - 1] = 0x42;
        file[FLASH_LEN - 1] = 0xA5;
        make_card(VID, 0x2131, fast);
        sim_keep = keep;
        memcpy(sim_flash + SERIAL_ADDR, sn, 8);
        CHECK(run(NULL, NULL) == 0);
        CHECK(!memcmp(sim_flash + SERIAL_ADDR, sn, 8));
        CHECK(run(NULL, "-v") == 1);   /* standalone verification is byte-exact */
        memcpy(file + SERIAL_ADDR, sn, 8);
        CHECK(WRITTEN() && run(NULL, "-v") == 0);

        make_card(VID, 0x2131, fast);
        memset(sim_flash + SERIAL_ADDR, 0xFF, 8);
        CHECK(run(NULL, NULL) == 0 && WRITTEN()); /* restore a missing serial */

        make_image(0x2131, 0, 0xFD00);
        make_card(VID, 0x2131, fast);
        memcpy(sim_flash + SERIAL_ADDR, sn, 8);
        CHECK(run(NULL, NULL) == 1 && UNTOUCHED()); /* serial overlaps checksummed code */
    }

    for (int lazy = 0; lazy < 2; lazy++) {
        make_image(0x2132, 1, 0x18000);
        make_card(VID, 0x2132, 1);
        sim_lazy = lazy;
        CHECK(run(NULL, NULL) == 0 && WRITTEN());
        CHECK(run(NULL, "-c") == 0 && !memcmp(sim_flash, file, file_len));
    }

    make_image(0x2130, 0, 0xD0A2);
    make_card(VID, 0x2130, 0);
    sim_busy = 2;
    CHECK(run(NULL, NULL) == 0 && !sim_busy && !sim_early && WRITTEN());
    make_card(VID, 0x2130, 0);
    sim_busy = 100;
    CHECK(run(NULL, NULL) == 1 && sim_erases == 1 && sim_writes == 0);
    make_card(VID, 0x2130, 0);
    sim_break = 100;
    CHECK(run(NULL, NULL) == 1 && sim_flash[0] == 0xFF);

    /* --- starting the new image without a replug --- */
    for (int n = 0; n < 4; n++) {
        const int fast = n & 1;
        const char *flag = fast ? NULL : "-c";
        const char *board = n < 2 ? "ms2130" : "ms2131";
        const uint16_t other_pid = n < 2 ? 0x2131 : 0x2130;
        reload_pid = n < 2 ? 0x2130 : 0x2131;
        /* the card can and the image has the catch: sent once, after the write, and the card comes back */
        make_reload_image();
        make_reload_card(fast);
        CHECK(run(NULL, flag) == 0 && WRITTEN() && sim_reloads == 1 && sim_away);
        /* then it waits for the new firmware's trial boot, which a release doesn't have */
        CHECK(sim_heads == 1);
        make_reload_card(fast);
        sim_trial = 9;
        CHECK(run(NULL, flag) == 0 && WRITTEN() && sim_reloads == 1 && sim_heads == 10);
        make_reload_card(fast);
        sim_trial = 1000;                       /* it never gets there */
        CHECK(run(NULL, flag) == 1 && WRITTEN() && sim_reloads == 1 && sim_heads == 20);
        make_reload_card(fast);
        sim_silent = 4;                         /* silent while the loader reads the flash */
        CHECK(run(NULL, flag) == 0 && WRITTEN() && sim_reloads == 1);
        make_reload_card(fast);
        sim_roms = 1;                           /* another card's ROM loader does not count */
        CHECK(run(NULL, flag) == 0 && sim_reloads == 1);
        /* nor does a second card with the same serial number: back is when both are listed */
        make_reload_card(fast);
        sim_twin = 1;
        CHECK(run(NULL, flag) == 0 && sim_reloads == 1 && sim_away_lists == 3 && !sim_heads);
        make_reload_card(fast);
        sim_twin = 1; sim_back = BACK_NEVER;
        CHECK(run(NULL, flag) == 1 && sim_reloads == 1 && sim_lists > 50);
#ifdef FLASH_SIM_HIDCLASS
        /* Windows may still list the card after the first error on its handle: not back yet */
        make_reload_card(fast);
        sim_stale = 2;
        CHECK(run(NULL, flag) == 0 && sim_reloads == 1 && sim_away_lists == 3);
        make_reload_card(fast);
        sim_stale = 1000;                       /* an error, but it never leaves the listing: replug */
        CHECK(run(NULL, flag) == 0 && WRITTEN() && sim_reloads == 1 && sim_lists == 102);
#endif
        /* -n, a comparison only and a backup never send it */
        make_reload_card(fast);
        CHECK(run(NULL, "-n") == 0 && WRITTEN() && sim_reloads == 0 && sim_lists == 1);
        CHECK(run(NULL, "-v") == 0 && sim_reloads == 0);
        /* it comes back as the ROM loader, or not at all: the write is good, the start failed */
        make_reload_card(fast);
        sim_back = BACK_ROM;
        CHECK(run(NULL, flag) == 1 && WRITTEN() && sim_reloads == 1);
        make_reload_card(fast);
        sim_back = BACK_NEVER;
        CHECK(run(NULL, flag) == 1 && WRITTEN() && sim_reloads == 1 && sim_lists > 50);
        make_reload_card(fast);
        sim_back = BACK_NEVER; sim_roms = 1;
        CHECK(run(NULL, flag) == 1 && sim_lists > 50);
        /* it never leaves (silent for good, or still answering), or refuses: replug as before */
        make_reload_card(fast);
        sim_silent = 1000;
        CHECK(run(NULL, flag) == 0 && WRITTEN() && sim_reloads == 1 && sim_lists == 2);
        make_reload_card(fast);
        sim_back = BACK_STAYS;
        CHECK(run(NULL, flag) == 0 && WRITTEN() && sim_reloads == 1 && sim_lists == 2);
        for (int why = 1; why <= 5; why++) {
            make_reload_card(fast);
            sim_reload_result = (uint8_t)why;
            CHECK(run(NULL, flag) == 0 && WRITTEN() && sim_reloads == 1 && !sim_away && sim_lists == 2);
        }

        /* cards that cannot: older open-ms213x, a build without the capability, stock firmware */
        make_reload_card(fast);
        sim_proto = 18; sim_build = 0x07;
        CHECK(run(NULL, flag) == 0 && WRITTEN() && sim_reloads == 0 && sim_lists == 1);
        make_reload_card(fast);
        sim_build = 0x03;
        CHECK(run(NULL, flag) == 0 && WRITTEN() && sim_reloads == 0);
        make_card(VID, reload_pid, 0);              /* stock: no fast protocol, no status op */
        CHECK(run(NULL, NULL) == 0 && WRITTEN() && sim_reloads == 0 && sim_lists == 1);
        make_reload_card(fast);                 /* not open-ms213x, whatever it answers to the status op */
        sim_fast = 0;
        CHECK(run(NULL, flag) == 0 && WRITTEN() && sim_reloads == 0 && sim_lists == 1);
        make_card(0x534D, 0x2130, 0);           /* the ROM loader */
        CHECK(run(board, NULL) == 0 && WRITTEN() && sim_reloads == 0 && sim_lists == 1);
        make_reload_card(fast);                 /* a card that says it is the other board gets its own image back */
        sim_pid = sim_board = other_pid;
        CHECK(run(board, "-c") == 0 && WRITTEN() && sim_reloads == 0);

        /* images that must not be started this way: an older release, other bytes at the address */
        make_image(reload_pid, 0, 0xE8AE);
        make_reload_card(fast);
        CHECK(run(NULL, flag) == 0 && WRITTEN() && sim_reloads == 0 && sim_lists == 1);
        make_image(reload_pid, 0, 0xF6EB);
        make_reload_card(fast);
        CHECK(run(NULL, flag) == 0 && WRITTEN() && sim_reloads == 0);
        make_image(reload_pid, 0, 0xF6EA);      /* one byte short */
        make_reload_card(fast);
        CHECK(run(NULL, flag) == 0 && WRITTEN() && sim_reloads == 0);
    }
    /* an MS2130S or MS2131S: any image for it, without the catch. Its ROM loader has its own ID */
    for (int im = 2; im < 4; im++) {
        make_image(pids[im], 1, 0x18000);
        for (int back = 0; back < 3; back++) {
            make_card(VID, pids[im], 1);
            sim_proto = 19; sim_build = 0x06;
            sim_back = back == 0 ? BACK_FW : back == 1 ? BACK_ROM : BACK_NEVER;
            CHECK(run(NULL, NULL) == (back != 0) && WRITTEN() && sim_reloads == 1 && (sim_lists > 50) == (back == 2));
            CHECK(sim_heads == !back);
        }
        /* an image with a build date may be the stock firmware, which reads can fail with: no wait */
        file[0x0C] = 0x14; file[0x0D] = 0x19;
        make_card(VID, pids[im], 1);
        sim_proto = 19; sim_build = 0x06; sim_trial = 1000;
        CHECK(run(NULL, NULL) == 0 && WRITTEN() && sim_reloads == 1 && !sim_heads);
        file[0x0C] = file[0x0D] = 0xFF;
        make_card(VID, pids[im], 1);
        sim_proto = 19; sim_build = 0x06; sim_reload_result = 5;    /* refused */
        CHECK(run(NULL, NULL) == 0 && WRITTEN() && sim_reloads == 1 && !sim_away);
        make_card(VID, pids[im], 1);
        sim_proto = 19; sim_build = 0x02;                           /* an earlier build */
        CHECK(run(NULL, NULL) == 0 && WRITTEN() && sim_reloads == 0 && sim_lists == 1);
    }

#ifdef FLASH_SIM_HIDCLASS
    /* all of the above went through reports the driver accepts, and nothing else; and the card
       was let go of before it was looked for again */
    CHECK(!sim_bad_reports && !sim_vendor_reqs && !sim_open_at_list);

    /* firmware that can't be reached through the driver: no erase, no backup of zeros */
    make_image(0x2130, 0, 0xD0A2);
    make_card(VID, 0x2130, 0);
    sim_old = 1;
    CHECK(run(NULL, NULL) == 1 && UNTOUCHED());
    CHECK(run(NULL, "-v") == 1 && UNTOUCHED());
    CHECK(backup() == 1 && !backup_file);
    /* a backup comes out whole, and never goes over an existing file */
    make_card(VID, 0x2131, 1);
    CHECK(backup() == 0 && backup_len == FLASH_LEN && !memcmp(backup_data, sim_flash, FLASH_LEN));
    optind = 1;
    sim_reads = 0;
    CHECK(flash_main(3, (char *[]){ (char *)"flash", (char *)"-r", name }) == 1);
    CHECK(!sim_reads);          /* refused before the read, not after it */
    {   /* and the file that was there is as it was */
        FILE *f = fopen(name, "rb");
        static uint8_t again[FLASH_LEN + 1];
        size_t n = f ? fread(again, 1, sizeof again, f) : 0;
        if (f) fclose(f);
        CHECK(n == FLASH_LEN && !memcmp(again, backup_data, FLASH_LEN));
    }
    CHECK(!sim_bad_reports && !sim_vendor_reqs);
#else
    CHECK(sim_vendor_reqs);
#endif
    /* no file was there during any read of a backup: a run that is interrupted leaves none in the way */
    CHECK(!sim_watched);
    remove(name);
    if (!failed) fputs(HID_ONLY ? "flash tool, HID only: all tests passed\n" : "flash tool: all tests passed\n", report);
    return failed;
}
