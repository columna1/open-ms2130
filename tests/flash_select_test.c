/* SPDX-License-Identifier: MIT */
/*
 * Which card the flash tool opens (libusb build): open_card() against a simulated list of USB
 * devices, for the cases that need two cards or a card that does not answer.
 */
#include <libusb.h>
#define TEST_TOOL
#define TEST_GOES_ON
#include "test_common.h"
#include <unistd.h>

struct sim_dev {
    uint16_t vid, pid;
    const char *serial;         /* NULL: the card has no serial number string */
    int no_open, no_serial;     /* the call that fails */
    int is_open;
};
static struct sim_dev devs[4];
static int ndevs, opens, closes;

static struct libusb_interface_descriptor sim_if = { .bInterfaceClass = LIBUSB_CLASS_HID, .bInterfaceNumber = 4 };
static struct libusb_interface sim_ifs = { &sim_if, 1 };
static struct libusb_config_descriptor sim_cfg = { .bNumInterfaces = 1, .interface = &sim_ifs };
static int sim_config(libusb_device *d, struct libusb_config_descriptor **c) { (void)d; *c = &sim_cfg; return 0; }
static int sim_list_error;
static ssize_t sim_list(libusb_context *c, libusb_device ***l) {
    static libusb_device *list[5];
    (void)c;
    if (sim_list_error) return LIBUSB_ERROR_IO;
    for (int i = 0; i < ndevs; i++) list[i] = (libusb_device *)&devs[i];
    list[ndevs] = NULL;
    *l = list;
    return ndevs;
}
static int sim_desc(libusb_device *d, struct libusb_device_descriptor *dd) {
    struct sim_dev *s = (struct sim_dev *)d;
    memset(dd, 0, sizeof *dd);
    dd->idVendor = s->vid; dd->idProduct = s->pid;
    dd->iManufacturer = 1; dd->iProduct = 2;
    dd->iSerialNumber = s->serial ? 3 : 0;
    return 0;
}
static int sim_open(libusb_device *d, libusb_device_handle **h) {
    struct sim_dev *s = (struct sim_dev *)d;
    if (s->no_open) return LIBUSB_ERROR_ACCESS;
    s->is_open = 1; opens++;
    *h = (libusb_device_handle *)d;
    return 0;
}
static void sim_close(libusb_device_handle *h) { ((struct sim_dev *)h)->is_open = 0; closes++; }
static int sim_string(libusb_device_handle *h, uint8_t i, unsigned char *b, int n) {
    struct sim_dev *s = (struct sim_dev *)h;
    const char *v = i == 3 ? s->serial : i == 1 ? "sim" : "card";
    if (i == 3 && s->no_serial) return LIBUSB_ERROR_IO;
    snprintf((char *)b, (size_t)n, "%s", v);
    return (int)strlen((char *)b);
}
/* No test here sends anything */
static volatile int sim_answer = LIBUSB_ERROR_PIPE;
static int sim_transfer(libusb_device_handle *h, uint8_t type, uint8_t req, uint16_t value, uint16_t index,
                        unsigned char *d, uint16_t len, unsigned timeout) {
    (void)h; (void)type; (void)req; (void)value; (void)index; (void)timeout;
    memset(d, 0, len);
    return sim_answer;
}

#define libusb_get_active_config_descriptor sim_config
#define libusb_free_config_descriptor(c) (void)(c)
#define libusb_get_device_list sim_list
#define libusb_free_device_list(l, u) (void)(l)
#define libusb_get_device_descriptor sim_desc
#define libusb_open sim_open
#define libusb_close sim_close
#define libusb_get_string_descriptor_ascii sim_string
#define libusb_set_auto_detach_kernel_driver(h, v) (void)(h)
#define libusb_claim_interface(h, i) 0
#define libusb_release_interface(h, i) (void)(h)
#define libusb_control_transfer sim_transfer
#define libusb_get_device(h) ((void)(h), (libusb_device *)0)
#define libusb_get_bus_number(d) ((void)(d), 0)   /* host_awake(): no such bus, nothing is opened */
#define libusb_init(c) 0
#define libusb_exit(c) (void)0
#define libusb_strerror(e) ((void)(e), "simulated")

#define main flash_main
#include "../tools/open_ms2130_flash.c"
#undef main


static char said[2048];
static const char *errname = "flash_select_test.err";

static struct sim_dev *add(uint16_t pid, const char *serial) {
    struct sim_dev *d = &devs[ndevs++];
    memset(d, 0, sizeof *d);
    d->vid = pid == 0x046D ? 0x046D : 0x345F; d->pid = pid; d->serial = serial;
    return d;
}

/* open_card() with what it printed; afterwards exactly the chosen card may be open */
static int try_open(const char *serial) {
    FILE *f;
    size_t n;
    int r;
    devh = NULL;
    opens = closes = 0;
    if (!freopen(errname, "w", stderr)) return -99;
    r = open_card(serial);
    fflush(stderr);
    f = fopen(errname, "r");
    n = f ? fread(said, 1, sizeof said - 1, f) : 0;
    said[n] = 0;
    if (f) fclose(f);
    return r;
}
static int open_now(void) { int n = 0; for (int i = 0; i < ndevs; i++) n += devs[i].is_open; return n; }
static void done(void) {
    if (devh) { sim_close(devh); devh = NULL; }
    CHECK(open_now() == 0 && opens == closes);
    ndevs = 0;
}
#define SAID(s)    (strstr(said, s) != NULL)
#define OPENED(d)  (r == 0 && devh == (libusb_device_handle *)(d) && open_now() == 1)
#define UNSURE()   (r == -1 && open_now() == 0 && SAID("Nothing was opened") && !SAID("Several") && !SAID("No matching"))
#define SEVERAL()  (r == -1 && open_now() == 0 && SAID("Several cards match"))
#define NONE()     (r == -1 && open_now() == 0 && SAID("No matching card"))

int main(void) {
    struct sim_dev *a, *b;
    int r;
    report = fdopen(dup(1), "w");
    if (!report) return 1;

    /* a listing that fails is not "no card" */
    sim_list_error = 1;
    r = try_open(NULL); CHECK(r == -1 && SAID("Cannot list USB devices") && !SAID("No matching")); done();
    sim_list_error = 0;

    /* one card, with and without a serial number, with and without -s */
    a = add(0x2131, "AAAA");
    r = try_open(NULL); CHECK(OPENED(a)); done();
    a = add(0x2131, "AAAA");
    r = try_open("AAAA"); CHECK(OPENED(a)); done();
    a = add(0x2131, "AAAA");
    r = try_open("BBBB"); CHECK(NONE()); done();
    a = add(0x2130, NULL);
    r = try_open(NULL); CHECK(OPENED(a)); done();
    r = try_open(NULL); CHECK(NONE()); done();

    /* two cards */
    for (int swap = 0; swap < 2; swap++) {
        a = add(0x2131, swap ? "BBBB" : "AAAA");
        b = add(0x2130, swap ? "AAAA" : "BBBB");
        r = try_open(NULL); CHECK(SEVERAL()); done();
        ndevs = 2;
        r = try_open("AAAA"); CHECK(OPENED(swap ? b : a)); done();
        ndevs = 2;
        devs[0].serial = devs[1].serial = "AAAA";       /* as stock cards are */
        r = try_open("AAAA"); CHECK(SEVERAL()); done();

        /* one of two does not give its serial number: the other is not "the one with it" */
        for (int q = 0; q < 2; q++) {
            ndevs = 2;
            devs[q].no_serial = 1;
            r = try_open("AAAA"); CHECK(UNSURE() && SAID("serial number")); done();
            ndevs = 2;
            r = try_open(NULL); CHECK(SEVERAL()); done();   /* without -s the number is not read */
            devs[q].no_serial = 0;
        }
        /* one of two cannot be opened: with and without -s nothing is opened */
        for (int q = 0; q < 2; q++) {
            ndevs = 2;
            devs[0].serial = "AAAA"; devs[1].serial = "BBBB";
            devs[q].no_open = 1;
            r = try_open(NULL); CHECK(UNSURE() && SAID("cannot open")); done();
            ndevs = 2;
            r = try_open("AAAA"); CHECK(UNSURE()); done();
            ndevs = 2;
            r = try_open("BBBB"); CHECK(UNSURE()); done();
            devs[q].no_open = 0;
        }
        ndevs = 0;
    }

    /* a card without a serial number string next to the one -s names is not in the way */
    a = add(0x2131, "AAAA");
    b = add(0x2130, NULL);
    r = try_open("AAAA"); CHECK(OPENED(a)); done();

    /* the only card cannot be opened: said, and nothing opened */
    a = add(0x2131, "AAAA");
    a->no_open = 1;
    r = try_open(NULL); CHECK(UNSURE() && SAID("cannot open")); done();

    /* a foreign device that cannot be opened is never asked */
    a = add(0x2131, "AAAA");
    b = add(0x046D, "X");
    b->no_open = 1; b->no_serial = 1;
    r = try_open(NULL); CHECK(OPENED(a)); done();
    a = add(0x2131, "AAAA");
    b = add(0x046D, "X");
    b->no_open = 1;
    r = try_open("AAAA"); CHECK(OPENED(a)); done();

    remove(errname);
    if (failed) return 1;
    fprintf(report, "flash tool, card selection: all tests passed\n");
    return 0;
}
