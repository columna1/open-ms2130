/* SPDX-License-Identifier: MIT */
/*
 * open-ms2130-flash: write, verify and back up MS2130 / MS2131 / MS2130S firmware over USB (libusb).
 *
 * open-ms2130 has vendor requests that move whole flash pages (see ep0_vendor_request() in
 * src/usb_hid.c). Older versions, stock firmware and the mask ROM loaders only have the HID
 * protocol of ms213x_flash, 6 bytes per write and 8 per read. The tool uses whichever the card
 * answers. HID protocol facts: https://github.com/steve-m/ms213x_flash
 *
 * The chips have no known ID register, and all three boards accept each other's bytes. So the
 * tool compares the USB ID the card enumerates with against the one in the image's own device
 * descriptors (stock images have them too) and writes nothing unless they agree.
 */
#include <getopt.h>
#include <libusb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define VID         0x345F
#define HEADER_LEN  0x30u
#define PAGE        256u
#define FLASH_LEN   0x10000u    /* MS2130 / MS2131: the image and the MS2131's serial number */
#define S_IMAGE_LEN 0x18034u    /* MS2130S: header, 96 KB code, two checksums */
#define BUF_LEN     0x18100u
#define READ_MAX    1024u
#define SERIAL_ADDR 0xFC40u     /* MS2131 cards: their serial number, 8 bytes of 0..9 */

#define REQ_BEGIN   1
#define REQ_WRITE   2
#define REQ_READ    3
#define REQ_STATUS  4
#define ST_DONE     2

#define TIMEOUT       2000
#define ERASE_TIMEOUT 15000     /* the ROM erases the whole chip before it answers */

struct board { uint16_t pid; uint8_t s; const char *name; };
static const struct board boards[] = {
    { 0x2130, 0, "MS2130" },
    { 0x2131, 0, "MS2131" },
    { 0x2132, 1, "MS2130S" },
};
#define NBOARDS (sizeof boards / sizeof *boards)

struct card {
    uint8_t s;                  /* an MS2130S type chip */
    const struct board *board;  /* what it enumerates as; NULL = ROM loader, which can't tell */
};

struct image {
    uint8_t d[BUF_LEN];         /* padded with 0xFF */
    unsigned len;               /* of the file */
    uint8_t s;
    uint16_t pid;               /* 0 = none found */
};

static libusb_device_handle *devh;
static int iface;
static struct card card;

static const struct board *board_by_pid(uint16_t pid) {
    for (unsigned i = 0; i < NBOARDS; i++) if (boards[i].pid == pid) return &boards[i];
    return NULL;
}

static const struct board *board_by_name(const char *name) {
    for (unsigned i = 0; i < NBOARDS; i++) if (!strcasecmp(boards[i].name, name)) return &boards[i];
    return NULL;
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static void progress(const char *what, unsigned done, unsigned total) {
    static int last = -1;
    int pct = (int)(done * 100u / total);
    if (pct == last) return;
    last = done == total ? -1 : pct;
    fprintf(stderr, "\r%s %3d%%%s", what, pct, done == total ? "\n" : "");
}

static int fail(const char *what, int r) {
    fprintf(stderr, "\n%s failed: %s\n", what, r < 0 ? libusb_strerror((enum libusb_error)r) : "short transfer");
    return -1;
}

/* --- whole-page vendor requests --- */

static int vendor(uint8_t dir, uint8_t req, uint16_t value, uint8_t *buf, uint16_t len, unsigned timeout) {
    return libusb_control_transfer(devh, (uint8_t)(dir | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_INTERFACE),
                                   req, value, (uint16_t)iface, buf, len, timeout);
}

static int fast_state(void) {
    uint8_t s[8];
    int r = vendor(LIBUSB_ENDPOINT_IN, REQ_STATUS, 0, s, sizeof s, TIMEOUT);
    if (r != (int)sizeof s || s[0] != 'O' || s[1] != 'F' || s[2] != 1) return -1;
    return s[3];
}

static int page_blank(const uint8_t *p) {
    for (unsigned i = 0; i < PAGE; i++) if (p[i] != 0xFF) return 0;
    return 1;
}

static int fast_write(uint8_t *img, unsigned len, uint16_t pid) {
    unsigned pages = (len + PAGE - 1u) / PAGE;
    int r = vendor(LIBUSB_ENDPOINT_OUT, REQ_BEGIN, pid, NULL, 0, ERASE_TIMEOUT);
    if (r < 0) return fail("Starting the update", r);
    for (unsigned n = 1; n <= pages; n++) {
        /* The header goes last, so that a replug after a break starts the ROM loader and not
         * half an image. An MS2130S wants the pages in order and does this by itself. */
        unsigned p = card.s ? n - 1u : n % pages;
        if (card.s || !page_blank(img + p * PAGE)) {
            r = vendor(LIBUSB_ENDPOINT_OUT, REQ_WRITE, (uint16_t)p, img + p * PAGE, PAGE, TIMEOUT);
            if (r != (int)PAGE) {
                fprintf(stderr, "\nAt page %u of %u: ", p, pages);
                return fail("writing", r);
            }
        }
        progress("Writing  ", n, pages);
    }
    if (card.s && fast_state() != ST_DONE) {
        fprintf(stderr, "The card did not accept the finished image\n");
        return -1;
    }
    return 0;
}

static int fast_read(uint8_t *buf, unsigned len) {
    len = (len + PAGE - 1u) / PAGE * PAGE;
    for (unsigned off = 0; off < len;) {
        unsigned n = len - off;
        if (n > READ_MAX) n = READ_MAX;
        int r = vendor(LIBUSB_ENDPOINT_IN, REQ_READ, (uint16_t)(off / PAGE), buf + off, (uint16_t)n, TIMEOUT);
        if (r != (int)n) return fail("Reading", r);
        off += n;
        progress("Reading  ", off, len);
    }
    return 0;
}

/* --- HID feature reports --- */

/* The MS2130S chips put the report ID in front of the 8 data bytes, the others leave it out */
static int hid_set(const uint8_t cmd[8], unsigned timeout) {
    uint8_t b[9] = { 1 };
    uint16_t n = card.s ? 9 : 8;
    memcpy(b + n - 8, cmd, 8);
    int r = libusb_control_transfer(devh, LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE | LIBUSB_ENDPOINT_OUT,
                                    9, 0x0301, (uint16_t)iface, b, n, timeout);
    return r == n ? 0 : r < 0 ? r : LIBUSB_ERROR_IO;
}

static int hid_get(uint8_t resp[8]) {
    uint8_t b[64];
    int skip = card.s ? 1 : 0;
    int r = libusb_control_transfer(devh, LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE | LIBUSB_ENDPOINT_IN,
                                    1, 0x0301, (uint16_t)iface, b, card.s ? sizeof b : 8, TIMEOUT);
    if (r < 8 + skip) return r < 0 ? r : LIBUSB_ERROR_IO;
    memcpy(resp, b + skip, 8);
    return 0;
}

static int sfr_mod(uint8_t sfr, uint8_t clear, uint8_t set) {
    uint8_t v[8];
    int r = hid_set((uint8_t[8]){ 0xC5, sfr }, TIMEOUT);
    if (!r) r = hid_get(v);
    if (!r) r = hid_set((uint8_t[8]){ 0xC6, sfr, (uint8_t)((v[2] & ~clear) | set) }, TIMEOUT);
    return r;
}

/* Hand the flash pins to the SPI controller, in the order ms213x_flash uses */
static int hid_setup(void) {
    int r = hid_set((uint8_t[8]){ 0xB6, 0xF0, 0x1F, 0x00 }, TIMEOUT);
    if (!r) r = sfr_mod(0xB0, 0x1C, 0x20);
    if (!r) r = sfr_mod(0xA0, 0x00, 0x1C);
    if (!r) r = hid_set((uint8_t[8]){ 0xB6, 0xF0, 0x1F, 0x10 }, TIMEOUT);
    return r ? fail("Setting up the flash pins", r) : 0;
}

static int hid_page_cmd(uint8_t op, unsigned page) {
    return hid_set((uint8_t[8]){ op, 1, (uint8_t)(page >> 8), (uint8_t)page, 0, PAGE >> 8, 0 }, TIMEOUT);
}

static int hid_read(uint8_t *buf, unsigned addr, unsigned len) {
    unsigned pages = (len + PAGE - 1u) / PAGE;
    for (unsigned p = 0; p < pages; p++) {
        int r = hid_page_cmd(0xF7, addr / PAGE + p);
        for (unsigned off = 0; !r && off < PAGE; off += 8) {
            r = hid_set((uint8_t[8]){ 0xF7, 0, 0, 0, 0, 0, (uint8_t)off }, TIMEOUT);
            if (!r) r = hid_get(buf + p * PAGE + off);
        }
        if (r) return fail("Reading", r);
        progress("Reading  ", p + 1, pages);
    }
    return 0;
}

/* Stock firmware may acknowledge the erase before the flash is ready. Check
 * both ends of the firmware region, even for a short input image. (open-ms2130 on the MS2130S
 * erases the later sectors only when their first page comes.) */
static int hid_wait_erased(void) {
    uint8_t page[PAGE];
    unsigned last = !card.s ? FLASH_LEN / PAGE - 1u : fast_state() >= 0 ? 0 : (S_IMAGE_LEN - 1u) / PAGE;
    double deadline = now() + ERASE_TIMEOUT / 1000.0;
    do {
        if (hid_read(page, 0, PAGE)) return -1;
        if (page_blank(page)) {
            if (hid_read(page, last * PAGE, PAGE)) return -1;
            if (page_blank(page)) return 0;
        }
        nanosleep(&(struct timespec){ .tv_nsec = 50000000 }, NULL);
    } while (now() < deadline);
    fprintf(stderr, "Timed out waiting for the flash to erase\n");
    return -1;
}

static int hid_write(uint8_t *img, unsigned len) {
    unsigned pages = (len + PAGE - 1u) / PAGE;
    int r = hid_set((uint8_t[8]){ 0xFE }, ERASE_TIMEOUT);
    if (r) return fail("Erasing", r);
    if (hid_wait_erased()) return -1;
    for (unsigned n = 1; n <= pages; n++) {
        /* Keep the S protocol sequential. On other cards commit the header last. */
        unsigned p = card.s ? n - 1u : n % pages;
        if (!card.s && page_blank(img + p * PAGE)) continue;
        r = hid_page_cmd(0xF8, p);
        for (unsigned off = 0; !r && off < PAGE; off += 6) {
            uint8_t cmd[8] = { 0xF8, 0 };
            memcpy(cmd + 2, img + p * PAGE + off, PAGE - off < 6 ? PAGE - off : 6);
            r = hid_set(cmd, TIMEOUT);
        }
        if (r) return fail("Writing", r);
        progress("Writing  ", n, pages);
    }
    return 0;
}

/* --- image files --- */

/* Length of the image at d (which has len bytes), 0 = bad header, length or checksums */
static unsigned image_len(const uint8_t *d, unsigned len, int s) {
    uint16_t h = 0, c = 0;
    unsigned n;
    if (len < HEADER_LEN + 4 || d[0] != 0x3C || d[1] != 0xC3) return 0;
    n = s ? S_IMAGE_LEN : HEADER_LEN + (unsigned)(d[2] << 8 | d[3]) + 4u;
    if (n > len) return 0;
    for (unsigned i = 2; i < HEADER_LEN; i++) if (i < 0x0C || i > 0x0F) h = (uint16_t)(h + d[i]);
    for (unsigned i = HEADER_LEN; i < n - 4; i++) c = (uint16_t)(c + d[i]);
    d += n - 4;
    return d[0] == h >> 8 && d[1] == (h & 0xFF) && d[2] == c >> 8 && d[3] == (c & 0xFF) ? n : 0;
}

/* The product ID in the image's USB device descriptors, 0 = none, or more than one */
static uint16_t image_pid(const uint8_t *d, unsigned len) {
    uint16_t pid = 0;
    for (unsigned i = 0; i + 18 <= len; i++) {
        const uint8_t *p = d + i;
        if (p[0] != 18 || p[1] != 1 || (p[3] != 2 && p[3] != 3) || (p[7] != 9 && p[7] != 64)
            || (p[8] | p[9] << 8) != VID || p[17] != 1) continue;
        uint16_t v = (uint16_t)(p[10] | p[11] << 8);
        if (pid && pid != v) return 0;
        pid = v;
    }
    return pid;
}

static int load_image(const char *name, struct image *m) {
    FILE *f = fopen(name, "rb");
    unsigned n;
    if (!f) { perror(name); return -1; }
    memset(m->d, 0xFF, sizeof m->d);
    m->len = (unsigned)fread(m->d, 1, sizeof m->d, f);
    fclose(f);
    m->s = m->len == S_IMAGE_LEN;
    if (!m->s && m->len > FLASH_LEN) {
        fprintf(stderr, "%s: not the size of a firmware image\n", name);
        return -1;
    }
    n = image_len(m->d, m->len, m->s);
    if (!n) {
        fprintf(stderr, "%s: not a firmware image, or damaged (header, length or checksums)\n", name);
        return -1;
    }
    m->pid = image_pid(m->d, n);
    return 0;
}

/* May this image go on this card? forced = the board the user names with -b, or NULL.
 * Returns the board, or NULL after printing why not. */
static const struct board *check_target(const struct card *c, const struct image *m, const struct board *forced) {
    const struct board *ib = board_by_pid(m->pid);
    const struct board *b = forced ? forced : c->board;

    if (m->pid && !ib) {
        fprintf(stderr, "REFUSED: the image is for %04x:%04x, which this tool does not know\n", VID, m->pid);
        return NULL;
    }
    if (!b) {
        fprintf(stderr, "REFUSED: the ROM loader does not say which board this is. Read the marking on the chip\n"
                        "or the card's label, then name it with -b (%s).\n", c->s ? "ms2130s" : "ms2130 or ms2131");
        return NULL;
    }
    if (c->s != b->s || m->s != b->s || (ib && ib != b)) {
        fprintf(stderr, "REFUSED: the image is for the %s, the card is an %s. Nothing was written.\n",
                ib ? ib->name : m->s ? "MS2130S" : "MS2130 or MS2131",
                c->s != b->s ? c->s ? "MS2130S" : "MS2130 or MS2131" : b->name);
        return NULL;
    }
    if (!ib && !forced) {
        fprintf(stderr, "REFUSED: the image does not say which board it is for. If you are sure that it is for the\n"
                        "%s, name the board with -b.\n", b->name);
        return NULL;
    }
    if (c->board && c->board != b)
        fprintf(stderr, "WARNING: the card says it is an %s. Going on because -b says it is an %s.\n", c->board->name, b->name);
    return b;
}

/* --- device --- */

/* The interface with the 0x84 interrupt endpoint is HID on both the firmware and the ROM loader;
 * find it by class so that stock, open-ms2130 and the ROM all work. */
static int find_hid(libusb_device *dev) {
    struct libusb_config_descriptor *c;
    int n = -1;
    if (libusb_get_active_config_descriptor(dev, &c)) return -1;
    for (int i = 0; i < c->bNumInterfaces; i++)
        if (c->interface[i].num_altsetting && c->interface[i].altsetting[0].bInterfaceClass == LIBUSB_CLASS_HID)
            n = c->interface[i].altsetting[0].bInterfaceNumber;
    libusb_free_config_descriptor(c);
    return n;
}

static int find_card(uint16_t vid, uint16_t pid, struct card *c) {
    c->board = vid == VID ? board_by_pid(pid) : NULL;
    c->s = c->board ? c->board->s : vid == VID;
    return c->board || (vid == VID && pid == 0x0001) || (vid == 0x534D && pid == 0x2130);
}

static int open_card(const char *serial) {
    libusb_device **list;
    libusb_device_handle *found = NULL;
    int count = 0;
    ssize_t n = libusb_get_device_list(NULL, &list);
    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor dd;
        libusb_device_handle *h;
        struct card c;
        char mf[64] = "", name[64] = "", sn[64] = "";
        if (libusb_get_device_descriptor(list[i], &dd) || !find_card(dd.idVendor, dd.idProduct, &c)) continue;
        int r = libusb_open(list[i], &h);
        if (r) { fprintf(stderr, "Found a card but cannot open it: %s\n", libusb_strerror((enum libusb_error)r)); continue; }
        if (dd.iManufacturer) libusb_get_string_descriptor_ascii(h, dd.iManufacturer, (unsigned char *)mf, sizeof mf);
        if (dd.iProduct) libusb_get_string_descriptor_ascii(h, dd.iProduct, (unsigned char *)name, sizeof name);
        if (serial && dd.iSerialNumber) libusb_get_string_descriptor_ascii(h, dd.iSerialNumber, (unsigned char *)sn, sizeof sn);
        fprintf(stderr, "%s: %s %s\n", c.board ? c.board->name : "ROM loader", mf, name);
        if (serial && strcmp(serial, sn)) { libusb_close(h); continue; }
        count++;
        if (found) { libusb_close(h); continue; }
        found = h;
        card = c;
        iface = find_hid(list[i]);
    }
    if (n >= 0) libusb_free_device_list(list, 1);
    if (count != 1) {
        fprintf(stderr, count ? "Several cards match. Choose one with -s SERIAL.\n" : "No matching card or ROM loader found\n");
        if (found) libusb_close(found);
        return -1;
    }
    devh = found;
    if (iface < 0) { fprintf(stderr, "The card has no HID interface\n"); return -1; }
    libusb_set_auto_detach_kernel_driver(devh, 1);
    int r = libusb_claim_interface(devh, iface);
    return r ? fail("Claiming the HID interface", r) : 0;
}

/* Use the destination serial for both programming and verification. Stock firmware
 * erases it, while open firmware restores it before accepting any pages. */
static int keep_serial(struct image *m, int fast) {
    uint8_t p[PAGE];
    unsigned off = SERIAL_ADDR % PAGE;

    if (fast) {
        int r = vendor(LIBUSB_ENDPOINT_IN, REQ_READ, SERIAL_ADDR / PAGE, p, PAGE, TIMEOUT);
        if (r != (int)PAGE) return fail("Reading the serial number", r);
    } else if (hid_read(p, SERIAL_ADDR - off, PAGE)) return -1;
    for (unsigned i = 0; i < 8; i++) if (p[off + i] > 9) return 0;
    if (image_len(m->d, m->len, m->s) > SERIAL_ADDR) {
        fprintf(stderr, "REFUSED: the firmware overlaps the card's serial number\n");
        return -1;
    }
    memcpy(m->d + SERIAL_ADDR, p + off, 8);
    if (m->len < SERIAL_ADDR + 8) m->len = SERIAL_ADDR + 8;
    fprintf(stderr, "Keeping the card's serial number\n");
    return 0;
}

static void usage(void) {
    puts("open-ms2130-flash [options] IMAGE     write a firmware image and verify it\n"
         "open-ms2130-flash [options] -v IMAGE  only compare the flash with an image\n"
         "open-ms2130-flash [options] -r FILE   save the firmware region to a new file\n"
         "  -s SERIAL  choose a card\n"
         "  -b BOARD   ms2130, ms2131 or ms2130s: what the card really is. Needed for a card in\n"
         "             the ROM loader, or one that got the firmware of another board\n"
         "  -c         use the slow HID protocol even if the card has the fast one\n"
         "The image must be for the same board as the card, otherwise nothing is written.\n"
         "Works with open-ms2130, the stock firmware and the ROM loaders (345f:0001, 534d:2130).");
}

int main(int argc, char **argv) {
    static struct image img;
    static uint8_t got[BUF_LEN];
    const char *serial = NULL, *out = NULL;
    const struct board *forced = NULL, *target;
    int verify_only = 0, compat = 0, opt, r = -1, fast;
    unsigned len;
    double t0, t1;

    while ((opt = getopt(argc, argv, "s:b:r:vch")) != -1) {
        if (opt == 's') serial = optarg;
        else if (opt == 'b' && (forced = board_by_name(optarg))) ;
        else if (opt == 'r') out = optarg;
        else if (opt == 'v') verify_only = 1;
        else if (opt == 'c') compat = 1;
        else { usage(); return opt == 'h' ? 0 : 2; }
    }
    if (argc - optind != (out ? 0 : 1) || (out && verify_only)) { usage(); return 2; }
    if (!out && load_image(argv[optind], &img)) return 1;
    if (libusb_init(NULL)) { fprintf(stderr, "libusb does not start\n"); return 1; }
    if (open_card(serial)) goto done;

    target = card.board;
    if (!out && !(target = check_target(&card, &img, forced))) goto done;

    /* The fast protocol makes its own check of the board, which would refuse a corrected one */
    fast = !compat && target == card.board && fast_state() >= 0;
    fprintf(stderr, "Using the %s protocol\n", fast ? "fast" : "slow HID");
    if (!fast && hid_setup()) goto done;
    if (!out && !verify_only && target->pid == 0x2131 && keep_serial(&img, fast)) goto done;
    len = !out ? img.len : card.s ? S_IMAGE_LEN : FLASH_LEN;

    t0 = now();
    if (!out && !verify_only && (fast ? fast_write(img.d, len, target->pid) : hid_write(img.d, len))) {
        fprintf(stderr, "The card may have no valid image now. Leave it plugged in and run this again.\n");
        goto done;
    }
    t1 = now();
    if (fast ? fast_read(got, len) : hid_read(got, 0, len)) goto done;
    if (!out && !verify_only) fprintf(stderr, "Write %.1f s, ", t1 - t0);
    fprintf(stderr, "read %.1f s\n", now() - t1);
    if (out) {
        FILE *f = fopen(out, "wbx");
        if (!f) { perror(out); goto done; }
        size_t n = fwrite(got, 1, len, f);
        if (fclose(f) || n != len) { perror(out); goto done; }
        printf("Saved %u bytes to %s (%s)\n", len, out, image_len(got, len, card.s) ? "valid image" : "not a bootable image");
        r = 0;
    } else {
        unsigned i = 0;
        while (i < len && got[i] == img.d[i]) i++;
        if (i == len) {
            printf("Verified: the flash matches the image\n%s", verify_only ? "" : "Unplug and replug the card to start it\n");
            r = 0;
        } else if (target->pid == 0x2131 && i >= SERIAL_ADDR && i < SERIAL_ADDR + 8)
            puts("DIFFERENT: MS2131 serial number");
        else printf("DIFFERENT at 0x%05x: flash %02x, image %02x\n", i, got[i], img.d[i]);
    }
done:
    if (devh) { libusb_release_interface(devh, iface); libusb_close(devh); }
    libusb_exit(NULL);
    return r ? 1 : 0;
}
