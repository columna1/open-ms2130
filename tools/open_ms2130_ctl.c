/* SPDX-License-Identifier: MIT */
/*
 * open-ms2130-ctl - live signal telemetry for open-ms2130 capture sticks.
 *
 * Talks to the HID vendor interface (IF 4) with the open-ms2130 0xA1 status op, so it
 * works while UVC video / UAC audio are streaming. Build: `make ctl`.
 *
 *   open-ms2130-ctl [-s SERIAL | -i INDEX] [status|watch [ms]|json|list|flash|version|
 *                   latency [low|tearfree] [--save]|pillarbox [on|off] [--save]|settings [reset]|
 *                   flashread ADDR LEN]
 */
#include <libusb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define VID 0x345f
#define PID 0x2130
#define HID_IF 4
#define HID_GET_REPORT 0x01
#define HID_SET_REPORT 0x09
#define CTRL_TIMEOUT_MS 300
#define OP_STATUS 0xA1
#define OP_CONFIG 0xA2
#define CFG_LOW_LATENCY 0x01
#define CFG_PILLARBOX 0x02
#define CFG_SAVED 0x80       /* key | 0x80 = saved boot default (protocol >= 5) */
#define CFG_RESET_SAVED 0xFE
#define SAVED_UNSET 0xFF

typedef struct {
    uint8_t flags;
    uint16_t in_w, in_h;
    uint8_t colorspace;
    uint32_t frame_ticks;
    uint16_t clk_raw;
    uint32_t audio_rate;
    uint8_t audio_mute, audio_alt;
    uint8_t fmt_idx, frame_idx;
    uint32_t interval_100ns;
    uint8_t proto, pages, uid_valid;
    uint8_t uid[16];
    int uid_len; /* 8 before protocol 3, then 16 */
    /* protocol >= 2 */
    uint32_t jpeg_last, jpeg_avg, jpeg_peak;
    uint8_t pclk_div, hw_live;
    uint16_t htot, vtot;
    /* protocol >= 4 */
    uint8_t low_latency, build_flags; /* build_flags: b0 git dirty, b1 git ID valid */
    uint32_t git_hash;
    uint16_t git_count;
} status_t;

static libusb_device_handle *devh;

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t le24(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16); }
static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* One 8-byte feature report SET (cmd) + GET (resp) pair on the HID interface. */
static int hid_xfer(const uint8_t cmd[8], uint8_t resp[8], unsigned timeout_ms) {
    uint8_t c[8];
    memcpy(c, cmd, 8);
    memset(resp, 0, 8);
    int r = libusb_control_transfer(devh,
        LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE | LIBUSB_ENDPOINT_OUT,
        HID_SET_REPORT, (3 << 8) | 0x01, HID_IF, c, 8, timeout_ms);
    if (r < 0) return r;
    r = libusb_control_transfer(devh,
        LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE | LIBUSB_ENDPOINT_IN,
        HID_GET_REPORT, (3 << 8) | 0x01, HID_IF, resp, 8, timeout_ms);
    return r < 0 ? r : 0;
}

static int read_page(uint8_t page, uint8_t out[6]) {
    uint8_t cmd[8] = { OP_STATUS, page };
    uint8_t resp[8];
    int r = hid_xfer(cmd, resp, CTRL_TIMEOUT_MS);
    if (r < 0) return r;
    if (resp[0] != OP_STATUS || resp[1] != page) return 1; /* firmware lacks the status op */
    memcpy(out, resp + 2, 6);
    return 0;
}

/*
 * Settings op 0xA2: set (if do_set) and read back one key. Returns 1 if unsupported,
 * 3 if saving to flash failed (message printed). Saved keys can erase a flash sector, so
 * they get a longer timeout.
 */
static int config_op(uint8_t key, int do_set, uint8_t val, uint8_t *out) {
    static const char *err[] = { "ok", "no settings store (flash smaller than 128 KB?)",
                                 "flash write/verify failed", "unknown field" };
    uint8_t cmd[8] = { OP_CONFIG, key, (uint8_t)(do_set ? 1 : 0), val };
    uint8_t resp[8];
    int r = hid_xfer(cmd, resp, (key & CFG_SAVED) ? 3000 : CTRL_TIMEOUT_MS);
    if (r < 0) return r;
    if (resp[0] != OP_CONFIG || resp[1] != key || resp[3] != 1) return 1;
    *out = resp[2];
    if (do_set && (key & CFG_SAVED) && resp[4] != 0) {
        fprintf(stderr, "Saving failed: %s\n", resp[4] < 4 ? err[resp[4]] : "unknown error");
        return 3;
    }
    return 0;
}

static const char *saved_name(uint8_t v, const char *on, const char *off) {
    return v == SAVED_UNSET ? "not saved (built-in default)" : v ? on : off;
}

/*
 * latency/pillarbox: no value = show live and saved; a value sets the live setting; --save
 * also stores it (or, with no value, the current live one) as the boot default.
 */
static int setting_cmd(uint8_t key, const char *on_word, const char *off_word, const char *on_desc,
                       const char *off_desc, int argc, char **argv, int argi) {
    const char *val = NULL;
    int save = 0, r;
    uint8_t v = 0, sv = SAVED_UNSET;
    for (int i = argi; i < argc; i++) {
        if (strcmp(argv[i], "--save") == 0) save = 1;
        else if (!val && (strcmp(argv[i], on_word) == 0 || strcmp(argv[i], off_word) == 0)) val = argv[i];
        else return 2;
    }
    if ((r = config_op(key, val != NULL, (uint8_t)(val && strcmp(val, on_word) == 0), &v)) != 0) return r;
    if (save) {
        if ((r = config_op((uint8_t)(key | CFG_SAVED), 1, v, &sv)) != 0) return r;
    } else if ((r = config_op((uint8_t)(key | CFG_SAVED), 0, 0, &sv)) == 1) {
        sv = SAVED_UNSET; /* firmware predates the settings store */
    } else if (r != 0) {
        return r;
    }
    printf("live : %s\n", v ? on_desc : off_desc);
    printf("saved: %s\n", saved_name(sv, on_desc, off_desc));
    return 0;
}

static int settings_cmd(int argc, char **argv, int argi) {
    static const char *st[] = { "disabled (flash < 128 KB or unreadable)", "empty (built-in defaults)",
                                "loaded" };
    uint8_t d[6], v;
    int r;
    if (argi < argc) {
        if (strcmp(argv[argi], "reset") != 0 || argi + 1 < argc) return 2;
        if ((r = config_op(CFG_RESET_SAVED, 1, 0, &v)) != 0) return r;
        printf("Saved defaults cleared; the next replug uses the built-in defaults.\n");
    }
    if ((r = read_page(4, d)) != 0) return r;
    if (d[0] < 5) {
        fprintf(stderr, "Firmware status protocol %u has no settings store (needs >= 5)\n", d[0]);
        return 3;
    }
    if ((r = read_page(12, d)) != 0) return r;
    printf("Store      : %s, %u/256 records used, flash 2^%u bytes, at 0x010000\n",
           d[0] < 3 ? st[d[0]] : "?", le16(d + 1), d[5]);
    printf("latency    : %s\n", saved_name(d[3], "low (single-buffer, can tear)", "tearfree (double-buffer)"));
    printf("pillarbox  : %s\n", saved_name(d[4], "on (pillarbox/letterbox)", "off (stretch)"));
    return 0;
}

/* Read-only raw SPI transaction via debug op 0xDA: returns 7 bytes read after `skip` dummies */
static int spi_raw(const uint8_t *out, uint8_t nout, uint8_t skip, uint8_t in[7]) {
    uint8_t cmd[8] = { 0xDA, nout, 0, 0, 0, 0, skip };
    uint8_t resp[8];
    memcpy(cmd + 2, out, nout);
    int r = hid_xfer(cmd, resp, CTRL_TIMEOUT_MS);
    if (r < 0) return r;
    if (resp[0] != 0xDA) return 1;
    memcpy(in, resp + 1, 7);
    return 0;
}

/* Read SPI flash through the ms213x_flash-compatible 0xF7 op (256-byte page buffer). */
static int flash_read(uint32_t addr, uint8_t *buf, uint32_t len) {
    while (len) {
        uint16_t n = len > 256 ? 256 : (uint16_t)len;
        uint8_t cmd[8] = { 0xF7, 0x01, (uint8_t)(addr >> 16), (uint8_t)(addr >> 8), (uint8_t)addr,
                           (uint8_t)(n >> 8), (uint8_t)n };
        uint8_t resp[8];
        int r = hid_xfer(cmd, resp, CTRL_TIMEOUT_MS);
        if (r < 0) return r;
        for (uint16_t off = 0; off < n; off += 8) {
            uint8_t c2[8] = { 0xF7, 0x00, 0, 0, 0, (uint8_t)(off >> 8), (uint8_t)off };
            if ((r = hid_xfer(c2, resp, CTRL_TIMEOUT_MS)) < 0) return r;
            memcpy(buf + off, resp, (size_t)(n - off < 8 ? n - off : 8));
        }
        addr += n; buf += n; len -= n;
    }
    return 0;
}

static int print_flashread(uint32_t addr, uint32_t len) {
    uint8_t *buf = malloc(len ? len : 1);
    int r;
    if (!buf) return -1;
    if ((r = flash_read(addr, buf, len)) == 0) {
        int skipping = 0;
        for (uint32_t i = 0; i < len; i += 16) {
            uint32_t end = i + 16 < len ? i + 16 : len;
            int same = i > 0 && end == i + 16 && memcmp(buf + i, buf + i - 16, 16) == 0;
            if (same && end < len) { /* like hexdump: '*' for repeated lines, keep the last one */
                if (!skipping) printf("*\n");
                skipping = 1;
                continue;
            }
            skipping = 0;
            printf("%06X:", addr + i);
            for (uint32_t j = i; j < end; j++) printf(" %02X", buf[j]);
            printf("\n");
        }
    }
    free(buf);
    return r;
}

static int print_flash(void) {
    uint8_t in[7], uid[21];
    uint8_t op = 0x9F;
    /* 0x4B, address 00 00 00 (Zbit parts index their UID area with it), 1 dummy byte */
    const uint8_t uid_cmd[4] = { 0x4B, 0x00, 0x00, 0x00 };
    int r = spi_raw(&op, 1, 0, in);
    if (r != 0) return r;
    printf("JEDEC ID   : %02X %02X %02X (manufacturer %02X)\n", in[0], in[1], in[2], in[0]);
    for (int off = 0; off < 16; off += 7) {
        if ((r = spi_raw(uid_cmd, 4, (uint8_t)(1 + off), in)) != 0) return r;
        memcpy(uid + off, in, 7);
    }
    printf("UID (0x4B) : ");
    for (int i = 0; i < 16; i++) printf("%02X", uid[i]);
    printf("\n");
    return 0;
}

static int read_status(status_t *s) {
    uint8_t d[6];
    int r;
    memset(s, 0, sizeof(*s));
    if ((r = read_page(4, d)) != 0) return r;
    s->proto = d[0]; s->pages = d[1]; s->uid_valid = d[2];
    if (s->proto >= 4) { s->low_latency = d[3] & 1; s->build_flags = d[4]; }
    if ((r = read_page(0, d)) != 0) return r;
    s->flags = d[0]; s->in_w = le16(d + 1); s->in_h = le16(d + 3); s->colorspace = d[5];
    if ((r = read_page(1, d)) != 0) return r;
    s->frame_ticks = le32(d); s->clk_raw = le16(d + 4);
    if ((r = read_page(2, d)) != 0) return r;
    s->audio_rate = le32(d); s->audio_mute = d[4]; s->audio_alt = d[5];
    if ((r = read_page(3, d)) != 0) return r;
    s->fmt_idx = d[0]; s->frame_idx = d[1]; s->interval_100ns = le32(d + 2);
    if ((r = read_page(5, d)) != 0) return r;
    memcpy(s->uid, d, 6);
    if ((r = read_page(6, d)) != 0) return r;
    s->uid_len = s->proto >= 3 ? 16 : 8;
    memcpy(s->uid + 6, d, s->proto >= 3 ? 6 : 2);
    if (s->proto >= 3) {
        if ((r = read_page(10, d)) != 0) return r;
        memcpy(s->uid + 12, d, 4);
    }
    if (s->proto >= 2) {
        if ((r = read_page(7, d)) != 0) return r;
        s->jpeg_last = le24(d); s->jpeg_avg = le24(d + 3);
        if ((r = read_page(8, d)) != 0) return r;
        s->pclk_div = d[0]; s->htot = le16(d + 1); s->vtot = le16(d + 3); s->hw_live = d[5] & 1;
        if ((r = read_page(9, d)) != 0) return r;
        s->jpeg_peak = le24(d);
    }
    if (s->proto >= 4) {
        if ((r = read_page(11, d)) != 0) return r;
        s->git_hash = le32(d); s->git_count = le16(d + 4);
    }
    return 0;
}

static const char *cs_name(uint8_t cs) {
    static const char *n[] = { "RGB", "YCbCr 4:2:2", "YCbCr 4:4:4", "YCbCr 4:2:0" };
    return cs < 4 ? n[cs] : "?";
}

static void frame_dims(uint8_t idx, unsigned *w, unsigned *h) {
    switch (idx) {
        case 2: *w = 1280; *h = 720; break;
        case 3: *w = 1024; *h = 768; break;
        case 4: *w = 640; *h = 480; break;
        default: *w = 1920; *h = 1080; break;
    }
}

static double in_fps(const status_t *s) { return s->frame_ticks ? 24e6 / s->frame_ticks : 0.0; }
static double tmds_mhz(const status_t *s) { return s->clk_raw * 375.0 / 64.0 / 1000.0; }

#define UVC_PAYLOAD 30720.0 /* bulk payload incl. the 12-byte UVC header */
#define UVC_HDR 12.0

typedef struct {
    int valid;        /* live hardware stream with known timing */
    double out_fps;   /* actual output cadence from the timing generator */
    double frame;     /* average image bytes per frame (UVC bytesused) */
    double peak;      /* peak image bytes per frame */
    double mbps;      /* video MB/s on the bus incl. UVC headers */
    double peak_mbps;
    double link_mbps; /* usable link bulk capacity */
} bw_t;

static double with_headers(double bytes) {
    double payloads = bytes > 0 ? (double)(long)((bytes + (UVC_PAYLOAD - UVC_HDR) - 1) / (UVC_PAYLOAD - UVC_HDR)) : 0;
    return bytes + payloads * UVC_HDR;
}

static bw_t bandwidth(const status_t *s) {
    bw_t b = { 0 };
    unsigned ow, oh;
    frame_dims(s->frame_idx, &ow, &oh);
    /* SuperSpeed: 5 Gbps after 8b/10b = 500 MB/s raw; High-Speed bulk max = 13 x 512 B per 125 us */
    b.link_mbps = (s->flags & 0x20) ? 500.0 : 53.248;
    if (s->proto < 2 || !s->hw_live || !s->htot || !s->vtot) return b;
    b.out_fps = 480e6 / (s->pclk_div + 1) / ((double)s->htot * s->vtot);
    if (s->fmt_idx == 2) {
        b.frame = s->jpeg_avg;
        b.peak = s->jpeg_peak;
    } else {
        b.frame = b.peak = (double)ow * oh * 2;
    }
    b.mbps = with_headers(b.frame) * b.out_fps / 1e6;
    b.peak_mbps = with_headers(b.peak) * b.out_fps / 1e6;
    b.valid = 1;
    return b;
}

static void print_build(const status_t *s) {
    if (s->proto < 4) printf("unknown (status protocol %u < 4)\n", s->proto);
    else if (!(s->build_flags & 2)) printf("unknown (built outside git)\n");
    else printf("git %08x, commit #%u%s\n", s->git_hash, s->git_count,
                (s->build_flags & 1) ? ", dirty (uncommitted changes)" : "");
}

static const char *latency_name(const status_t *s) {
    if (s->proto < 4) return "low-latency single-buffer (fixed, firmware predates the toggle)";
    return s->low_latency ? "low-latency single-buffer (can tear)" : "tear-free double-buffer (+1 frame)";
}

static void print_status(const status_t *s) {
    unsigned ow, oh;
    frame_dims(s->frame_idx, &ow, &oh);
    if (s->flags & 0x01) {
        printf("HDMI input : %ux%u @ %.3f Hz, %s, TMDS %.2f MHz\n",
               s->in_w, s->in_h, in_fps(s), cs_name(s->colorspace), tmds_mhz(s));
        printf("HDMI audio : %u Hz%s\n", s->audio_rate, s->audio_rate != 48000 ? " (ASRC -> 48000 Hz)" : "");
    } else {
        printf("HDMI input : NO SIGNAL (+5V %s, TMDS clock %s)\n",
               (s->flags & 0x02) ? "present" : "absent",
               (s->flags & 0x04) ? "stable" : "not stable");
    }
    printf("UVC output : %s %ux%u @ %.2f fps, %s%s\n",
           s->fmt_idx == 2 ? "MJPEG" : "YUY2", ow, oh,
           s->interval_100ns ? 1e7 / s->interval_100ns : 0.0,
           (s->flags & 0x08) ? ((s->flags & 0x10) ? "streaming NO SIGNAL screen" : "streaming live") : "idle",
           (s->flags & 0x80) ? ", pillarbox" : ", stretch");
    bw_t b = bandwidth(s);
    if (b.valid) {
        printf("Bandwidth  : %.1f MB/s video (%.1f%% of %s), output %.3f fps\n", b.mbps,
               100.0 * b.mbps / b.link_mbps, (s->flags & 0x20) ? "SuperSpeed" : "High-Speed bulk max",
               b.out_fps);
        if (s->fmt_idx == 2)
            printf("MJPEG      : %.1f KB/frame avg, %.1f KB last, %.1f KB peak (%.1f MB/s peak, %.1f:1 vs YUY2)\n",
                   s->jpeg_avg / 1000.0, s->jpeg_last / 1000.0, s->jpeg_peak / 1000.0, b.peak_mbps,
                   s->jpeg_avg ? (double)ow * oh * 2 / s->jpeg_avg : 0.0);
    } else if (s->proto >= 2 && (s->flags & 0x08)) {
        printf("Bandwidth  : NO SIGNAL screen (CPU-paced, negligible)\n");
    } else if (s->proto < 2) {
        printf("Bandwidth  : needs firmware with status protocol >= 2\n");
    }
    printf("FRC mode   : %s\n", latency_name(s));
    printf("UAC audio  : %s%s\n", (s->flags & 0x40) ? "streaming (0.19 MB/s)" : (s->audio_alt ? "armed" : "idle"),
           s->audio_mute ? ", muted" : "");
    printf("USB link   : %s\n", (s->flags & 0x20) ? "SuperSpeed (5 Gbps)" : "High-Speed (480 Mbps)");
    printf("Flash UID  : ");
    if (s->uid_valid) {
        for (int i = 0; i < s->uid_len; i++) printf("%02X", s->uid[i]);
        printf("\n");
    } else {
        printf("unavailable\n");
    }
    printf("Firmware   : ");
    print_build(s);
}

static void print_json(const status_t *s) {
    unsigned ow, oh;
    frame_dims(s->frame_idx, &ow, &oh);
    printf("{\"proto\":%u,\"locked\":%s,\"plus5v\":%s,\"tmds_stable\":%s,"
           "\"input\":{\"width\":%u,\"height\":%u,\"fps\":%.4f,\"frame_ticks_24mhz\":%u,"
           "\"colorspace\":\"%s\",\"tmds_mhz\":%.3f},"
           "\"audio\":{\"hdmi_rate\":%u,\"uac_streaming\":%s,\"uac_alt\":%u,\"muted\":%s},"
           "\"output\":{\"format\":\"%s\",\"width\":%u,\"height\":%u,\"fps\":%.3f,"
           "\"streaming\":%s,\"nosignal_screen\":%s,\"pillarbox\":%s},"
           "\"usb_superspeed\":%s,",
           s->proto, (s->flags & 1) ? "true" : "false", (s->flags & 2) ? "true" : "false",
           (s->flags & 4) ? "true" : "false", s->in_w, s->in_h, in_fps(s), s->frame_ticks,
           cs_name(s->colorspace), tmds_mhz(s), s->audio_rate,
           (s->flags & 0x40) ? "true" : "false", s->audio_alt, s->audio_mute ? "true" : "false",
           s->fmt_idx == 2 ? "MJPEG" : "YUY2", ow, oh,
           s->interval_100ns ? 1e7 / s->interval_100ns : 0.0,
           (s->flags & 0x08) ? "true" : "false", (s->flags & 0x10) ? "true" : "false",
           (s->flags & 0x80) ? "true" : "false", (s->flags & 0x20) ? "true" : "false");
    bw_t b = bandwidth(s);
    if (b.valid)
        printf("\"bandwidth\":{\"video_mb_s\":%.3f,\"video_peak_mb_s\":%.3f,\"link_mb_s\":%.3f,"
               "\"output_fps\":%.4f,\"frame_bytes_avg\":%.0f,\"frame_bytes_peak\":%.0f,"
               "\"jpeg_frame_bytes_last\":%u},",
               b.mbps, b.peak_mbps, b.link_mbps, b.out_fps, b.frame, b.peak, s->jpeg_last);
    else
        printf("\"bandwidth\":null,");
    if (s->proto >= 4)
        printf("\"low_latency\":%s,\"build\":{\"git\":\"%08x\",\"count\":%u,\"dirty\":%s,\"valid\":%s},",
               s->low_latency ? "true" : "false", s->git_hash, s->git_count,
               (s->build_flags & 1) ? "true" : "false", (s->build_flags & 2) ? "true" : "false");
    printf("\"uid\":");
    if (s->uid_valid) {
        printf("\"");
        for (int i = 0; i < s->uid_len; i++) printf("%02X", s->uid[i]);
        printf("\"}\n");
    } else {
        printf("null}\n");
    }
}

/* Open the stick whose iSerial matches `serial` (if given), else the index-th stick. */
static int open_device(const char *serial, int index, int list_only) {
    libusb_device **list;
    ssize_t n = libusb_get_device_list(NULL, &list);
    int seen = 0, ret = -1;
    if (n < 0) return -1;
    for (ssize_t i = 0; i < n && ret != 0; i++) {
        struct libusb_device_descriptor dd;
        libusb_device_handle *h;
        char sn[64] = "";
        if (libusb_get_device_descriptor(list[i], &dd) != 0 || dd.idVendor != VID || dd.idProduct != PID)
            continue;
        if (libusb_open(list[i], &h) != 0) {
            fprintf(stderr, "bus %u addr %u: cannot open (permissions?)\n",
                    libusb_get_bus_number(list[i]), libusb_get_device_address(list[i]));
            continue;
        }
        if (dd.iSerialNumber)
            libusb_get_string_descriptor_ascii(h, dd.iSerialNumber, (unsigned char *)sn, sizeof(sn));
        if (list_only) {
            printf("%d: bus %u addr %u serial %s\n", seen, libusb_get_bus_number(list[i]),
                   libusb_get_device_address(list[i]), sn);
            libusb_close(h);
        } else if (serial ? strcmp(sn, serial) == 0 : seen == index) {
            devh = h;
            ret = 0;
        } else {
            libusb_close(h);
        }
        seen++;
    }
    libusb_free_device_list(list, 1);
    if (list_only) return seen ? 0 : -1;
    if (ret != 0) {
        fprintf(stderr, "No matching %04x:%04x device (found %d)\n", VID, PID, seen);
        return -1;
    }
    libusb_set_auto_detach_kernel_driver(devh, 1);
    int r = libusb_claim_interface(devh, HID_IF);
    if (r < 0) {
        fprintf(stderr, "claim_interface(%d) failed: %s\n", HID_IF, libusb_strerror(r));
        libusb_close(devh);
        return -1;
    }
    return 0;
}

static void usage(const char *p) {
    fprintf(stderr,
        "Usage: %s [-s SERIAL | -i INDEX] [command]\n"
        "  status        Print live HDMI input / UVC output / audio telemetry (default)\n"
        "  json          Same as status, as one JSON object\n"
        "  watch [ms]    Re-print status every ms milliseconds (default 1000, min 100)\n"
        "  list          List connected sticks with their serial numbers\n"
        "  flash         Read the SPI flash JEDEC ID and Unique ID live (debug op 0xDA)\n"
        "  version       Print the firmware git build ID\n"
        "  flashread ADDR LEN\n"
        "                Hex-dump SPI flash (both hex) via the 0xF7 op; repeated lines print '*'\n"
        "  latency [low|tearfree] [--save]\n"
        "                Show or set the FRC buffer mode: low = single-buffer (~1 frame less\n"
        "                latency, can tear), tearfree = double-buffer (built-in default)\n"
        "  pillarbox [on|off] [--save]\n"
        "                Show or set aspect-preserving pillarbox/letterbox (built-in default: on)\n"
        "                --save also stores the (new or current) value in SPI flash as the boot default\n"
        "  settings [reset]\n"
        "                Show the saved boot defaults, or clear them all\n", p);
}

int main(int argc, char **argv) {
    const char *serial = NULL;
    int index = 0, argi = 1, ret = 0;
    while (argi + 1 < argc && argv[argi][0] == '-') {
        if (strcmp(argv[argi], "-s") == 0) serial = argv[argi + 1];
        else if (strcmp(argv[argi], "-i") == 0) index = atoi(argv[argi + 1]);
        else { usage(argv[0]); return 1; }
        argi += 2;
    }
    const char *cmd = argi < argc ? argv[argi] : "status";
    if (strcmp(cmd, "status") && strcmp(cmd, "json") && strcmp(cmd, "watch") && strcmp(cmd, "list")
        && strcmp(cmd, "flash") && strcmp(cmd, "version") && strcmp(cmd, "latency")
        && strcmp(cmd, "flashread") && strcmp(cmd, "pillarbox") && strcmp(cmd, "settings")) {
        usage(argv[0]);
        return 1;
    }
    if (libusb_init(NULL) < 0) return 1;
    if (strcmp(cmd, "list") == 0) {
        ret = open_device(NULL, 0, 1) == 0 ? 0 : 1;
        libusb_exit(NULL);
        return ret;
    }
    if (open_device(serial, index, 0) < 0) {
        libusb_exit(NULL);
        return 1;
    }

    status_t s;
    int r;
    if (strcmp(cmd, "flash") == 0) {
        r = print_flash();
    } else if (strcmp(cmd, "flashread") == 0) {
        if (argi + 2 >= argc) r = 2;
        else r = print_flashread((uint32_t)strtoul(argv[argi + 1], NULL, 16),
                                 (uint32_t)strtoul(argv[argi + 2], NULL, 16));
    } else if (strcmp(cmd, "version") == 0) {
        if ((r = read_status(&s)) == 0) print_build(&s);
    } else if (strcmp(cmd, "latency") == 0) {
        r = setting_cmd(CFG_LOW_LATENCY, "low", "tearfree", "low (single-buffer, can tear)",
                        "tearfree (double-buffer)", argc, argv, argi + 1);
    } else if (strcmp(cmd, "pillarbox") == 0) {
        r = setting_cmd(CFG_PILLARBOX, "on", "off", "on (pillarbox/letterbox)", "off (stretch)",
                        argc, argv, argi + 1);
    } else if (strcmp(cmd, "settings") == 0) {
        r = settings_cmd(argc, argv, argi + 1);
    } else if (strcmp(cmd, "watch") == 0) {
        long ms = argi + 1 < argc ? atol(argv[argi + 1]) : 1000;
        if (ms < 100) ms = 100; /* never hammer EP0/HID */
        struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
        /* Hold IF 4 only while reading, so llmon / ms2130_reg / a second ctl can use it in between */
        libusb_release_interface(devh, HID_IF);
        for (;;) {
            if ((r = libusb_claim_interface(devh, HID_IF)) < 0) {
                if (r == LIBUSB_ERROR_NO_DEVICE) break;
                nanosleep(&ts, NULL); /* someone else is mid-transaction; try next tick */
                continue;
            }
            r = read_status(&s);
            libusb_release_interface(devh, HID_IF);
            if (r != 0) break;
            printf("\033[H\033[2J");
            print_status(&s);
            fflush(stdout);
            nanosleep(&ts, NULL);
        }
    } else {
        r = read_status(&s);
        if (r == 0) {
            if (strcmp(cmd, "json") == 0) print_json(&s);
            else print_status(&s);
        }
    }
    if (r == 1) {
        fprintf(stderr, "Device does not answer this open-ms2130 HID op (stock or older firmware?)\n");
        ret = 1;
    } else if (r == 2) {
        usage(argv[0]);
        ret = 1;
    } else if (r == 3) {
        ret = 1; /* message already printed */
    } else if (r < 0) {
        fprintf(stderr, "HID transfer failed: %s\n", libusb_strerror(r));
        ret = 1;
    }
    libusb_release_interface(devh, HID_IF);
    libusb_close(devh);
    libusb_exit(NULL);
    return ret;
}
