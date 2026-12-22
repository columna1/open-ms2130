/* SPDX-License-Identifier: MIT */
/*
 * open-ms2130-flash: write, verify and read MS2130S firmware over USB (libusb).
 *
 * open-ms2130 on the MS2130S has vendor requests that move whole flash pages (see
 * ep0_flash_request() in src/usb_hid.c). Stock firmware and the mask ROM loader only have the
 * HID protocol of ms213x_flash, 6 bytes per write and 8 per read. The tool uses whichever the
 * card answers. HID protocol facts: https://github.com/steve-m/ms213x_flash
 */
#include <getopt.h>
#include <libusb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define VID         0x345F
#define PID_S       0x2132
#define PID_ROM     0x0001      /* MS213xS mask ROM loader */
#define IMAGE_LEN   0x18034u    /* 48-byte header, 96 KB code, two checksums */
#define HEADER_LEN  0x30u
#define PAGE        256u
#define PAGES       ((IMAGE_LEN + PAGE - 1u) / PAGE)
#define READ_MAX    1024u

#define REQ_BEGIN   1
#define REQ_WRITE   2
#define REQ_READ    3
#define REQ_STATUS  4
#define ST_ACTIVE   1
#define ST_DONE     2

#define TIMEOUT       2000
#define ERASE_TIMEOUT 15000     /* the ROM erases the whole chip before it answers */

static libusb_device_handle *devh;
static int iface;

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

static int fast_status(uint8_t *state, uint16_t *next) {
    uint8_t s[8];
    int r = vendor(LIBUSB_ENDPOINT_IN, REQ_STATUS, 0, s, sizeof s, TIMEOUT);
    if (r != (int)sizeof s || s[0] != 'O' || s[1] != 'F' || s[2] != 1) return -1;
    *state = s[3];
    *next = (uint16_t)(s[4] | s[5] << 8);
    return 0;
}

static int fast_write(uint8_t *img) {
    uint8_t state;
    uint16_t next;
    int r = vendor(LIBUSB_ENDPOINT_OUT, REQ_BEGIN, 0, NULL, 0, ERASE_TIMEOUT);
    if (r < 0) return fail("Starting the update", r);
    for (unsigned p = 0; p < PAGES; p++) {
        /* the card refuses a page when the one before it failed */
        r = vendor(LIBUSB_ENDPOINT_OUT, REQ_WRITE, (uint16_t)p, img + p * PAGE, PAGE, TIMEOUT);
        if (r != (int)PAGE) {
            fprintf(stderr, "\nAt page %u of %u: ", p, PAGES);
            return fail("writing", r);
        }
        progress("Writing  ", p + 1, PAGES);
    }
    if (fast_status(&state, &next) || state != ST_DONE) {
        fprintf(stderr, "The card did not accept the finished image\n");
        return -1;
    }
    return 0;
}

static int fast_read(uint8_t *buf) {
    for (unsigned off = 0; off < PAGES * PAGE;) {
        unsigned n = PAGES * PAGE - off;
        if (n > READ_MAX) n = READ_MAX;
        int r = vendor(LIBUSB_ENDPOINT_IN, REQ_READ, (uint16_t)(off / PAGE), buf + off, (uint16_t)n, TIMEOUT);
        if (r != (int)n) return fail("Reading", r);
        off += n;
        progress("Reading  ", off, PAGES * PAGE);
    }
    return 0;
}

/* --- HID feature reports --- */

static int hid_set(const uint8_t cmd[8], unsigned timeout) {
    uint8_t b[9] = { 1 };
    memcpy(b + 1, cmd, 8);
    int r = libusb_control_transfer(devh, LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE | LIBUSB_ENDPOINT_OUT,
                                    9, 0x0301, (uint16_t)iface, b, sizeof b, timeout);
    return r == (int)sizeof b ? 0 : r < 0 ? r : LIBUSB_ERROR_IO;
}

static int hid_get(uint8_t resp[8]) {
    uint8_t b[64];
    int r = libusb_control_transfer(devh, LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE | LIBUSB_ENDPOINT_IN,
                                    1, 0x0301, (uint16_t)iface, b, sizeof b, TIMEOUT);
    if (r < 9) return r < 0 ? r : LIBUSB_ERROR_IO;
    memcpy(resp, b + 1, 8);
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

static int hid_write(uint8_t *img) {
    int r = hid_set((uint8_t[8]){ 0xFE }, ERASE_TIMEOUT);
    if (r) return fail("Erasing", r);
    for (unsigned p = 0; p < PAGES; p++) {
        r = hid_page_cmd(0xF8, p);
        for (unsigned off = 0; !r && off < PAGE; off += 6) {
            uint8_t cmd[8] = { 0xF8, 0 };
            memcpy(cmd + 2, img + p * PAGE + off, PAGE - off < 6 ? PAGE - off : 6);
            r = hid_set(cmd, TIMEOUT);
        }
        if (r) return fail("Writing", r);
        progress("Writing  ", p + 1, PAGES);
    }
    return 0;
}

static int hid_read(uint8_t *buf) {
    for (unsigned p = 0; p < PAGES; p++) {
        int r = hid_page_cmd(0xF7, p);
        for (unsigned off = 0; !r && off < PAGE; off += 8) {
            r = hid_set((uint8_t[8]){ 0xF7, 0, 0, 0, 0, 0, (uint8_t)off }, TIMEOUT);
            if (!r) r = hid_get(buf + p * PAGE + off);
        }
        if (r) return fail("Reading", r);
        progress("Reading  ", p + 1, PAGES);
    }
    return 0;
}

/* --- image files --- */

static int image_ok(const uint8_t *d) {
    uint16_t h = 0, c = 0;
    if (d[0] != 0x3C || d[1] != 0xC3) return 0;
    for (unsigned i = 2; i < HEADER_LEN; i++) if (i < 0x0C || i > 0x0F) h = (uint16_t)(h + d[i]);
    for (unsigned i = HEADER_LEN; i < IMAGE_LEN - 4; i++) c = (uint16_t)(c + d[i]);
    d += IMAGE_LEN - 4;
    return d[0] == h >> 8 && d[1] == (h & 0xFF) && d[2] == c >> 8 && d[3] == (c & 0xFF);
}

static int load_image(const char *name, uint8_t *img) {
    FILE *f = fopen(name, "rb");
    if (!f) { perror(name); return -1; }
    size_t n = fread(img, 1, PAGES * PAGE, f);
    fclose(f);
    if (n != IMAGE_LEN) {
        fprintf(stderr, "%s is not an MS2130S image: it must be exactly %u bytes\n", name, IMAGE_LEN);
        return -1;
    }
    memset(img + n, 0xFF, PAGES * PAGE - n);
    if (!image_ok(img)) {
        fprintf(stderr, "%s: bad header or checksums\n", name);
        return -1;
    }
    return 0;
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

static int open_card(const char *serial) {
    libusb_device **list;
    libusb_device_handle *found = NULL;
    int count = 0;
    ssize_t n = libusb_get_device_list(NULL, &list);
    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor dd;
        libusb_device_handle *h;
        char mf[64] = "", name[64] = "", sn[64] = "";
        if (libusb_get_device_descriptor(list[i], &dd) || dd.idVendor != VID
            || (dd.idProduct != PID_S && dd.idProduct != PID_ROM)) continue;
        int r = libusb_open(list[i], &h);
        if (r) { fprintf(stderr, "Found a card but cannot open it: %s\n", libusb_strerror((enum libusb_error)r)); continue; }
        if (dd.iManufacturer) libusb_get_string_descriptor_ascii(h, dd.iManufacturer, (unsigned char *)mf, sizeof mf);
        if (dd.iProduct) libusb_get_string_descriptor_ascii(h, dd.iProduct, (unsigned char *)name, sizeof name);
        if (dd.iSerialNumber) libusb_get_string_descriptor_ascii(h, dd.iSerialNumber, (unsigned char *)sn, sizeof sn);
        fprintf(stderr, "%s: %s %s, serial %s\n", dd.idProduct == PID_ROM ? "ROM loader" : "MS2130S", mf, name, sn);
        if (serial && strcmp(serial, sn)) { libusb_close(h); continue; }
        count++;
        if (found) { libusb_close(h); continue; }
        found = h;
        iface = find_hid(list[i]);
    }
    if (n >= 0) libusb_free_device_list(list, 1);
    if (count != 1) {
        fprintf(stderr, count ? "Several cards match. Choose one with -s SERIAL.\n" : "No matching MS2130S card or ROM loader found\n");
        if (found) libusb_close(found);
        return -1;
    }
    devh = found;
    if (iface < 0) { fprintf(stderr, "The card has no HID interface\n"); return -1; }
    libusb_set_auto_detach_kernel_driver(devh, 1);
    int r = libusb_claim_interface(devh, iface);
    return r ? fail("Claiming the HID interface", r) : 0;
}

static void usage(void) {
    puts("open-ms2130-flash [options] IMAGE     write an MS2130S image and verify it\n"
         "open-ms2130-flash [options] -v IMAGE  only compare the flash with an image\n"
         "open-ms2130-flash [options] -r FILE   save the firmware region to a new file\n"
         "  -s SERIAL  choose a card\n"
         "  -c         use the slow HID protocol even if the card has the fast one\n"
         "Works with open-ms2130, the stock firmware and the ROM loader (345f:0001).");
}

int main(int argc, char **argv) {
    static uint8_t img[PAGES * PAGE], got[PAGES * PAGE];
    const char *serial = NULL, *out = NULL;
    int verify_only = 0, compat = 0, opt, r = -1, fast;
    uint8_t state;
    uint16_t next;
    double t0, t1;

    while ((opt = getopt(argc, argv, "s:r:vch")) != -1) {
        if (opt == 's') serial = optarg;
        else if (opt == 'r') out = optarg;
        else if (opt == 'v') verify_only = 1;
        else if (opt == 'c') compat = 1;
        else { usage(); return opt == 'h' ? 0 : 2; }
    }
    if (argc - optind != (out ? 0 : 1) || (out && verify_only)) { usage(); return 2; }
    if (!out && load_image(argv[optind], img)) return 1;
    if (libusb_init(NULL)) { fprintf(stderr, "libusb does not start\n"); return 1; }
    if (open_card(serial)) goto done;

    fast = !compat && !fast_status(&state, &next);
    fprintf(stderr, "Using the %s protocol\n", fast ? "fast" : "slow HID");
    if (!fast && hid_setup()) goto done;

    t0 = now();
    if (!out && !verify_only && (fast ? fast_write(img) : hid_write(img))) {
        fprintf(stderr, "The card has no valid image now. Leave it plugged in and run this again.\n");
        goto done;
    }
    t1 = now();
    if (fast ? fast_read(got) : hid_read(got)) goto done;
    fprintf(stderr, "Write %.1f s, read %.1f s\n", t1 - t0, now() - t1);
    if (out) {
        FILE *f = fopen(out, "wbx");
        if (!f) { perror(out); goto done; }
        size_t n = fwrite(got, 1, IMAGE_LEN, f);
        if (fclose(f) || n != IMAGE_LEN) { perror(out); goto done; }
        printf("Saved %u bytes to %s (%s)\n", IMAGE_LEN, out, image_ok(got) ? "valid image" : "not a bootable image");
        r = 0;
    } else {
        unsigned i = 0;
        while (i < IMAGE_LEN && got[i] == img[i]) i++;
        if (i == IMAGE_LEN) { puts("Verified: the flash matches the image"); r = 0; }
        else printf("DIFFERENT at 0x%05x: flash %02x, image %02x\n", i, got[i], img[i]);
    }
done:
    if (devh) { libusb_release_interface(devh, iface); libusb_close(devh); }
    libusb_exit(NULL);
    return r ? 1 : 0;
}
