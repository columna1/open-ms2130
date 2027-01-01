/* SPDX-License-Identifier: MIT */
#include "usb_hid.h"
#include "dwc3.h"
#include "ms2130_regs.h"
#include "board.h"
#include "hid_cmd.h"
#include "uvc.h"
#include "video.h"
#include "audio.h"
#ifdef BOARD_MS2130S
#include "watchdog.h"
#include "restart.h"
#endif
#include "hdmirx.h"
#include "reload.h"

/*
 * USB 2.0/3.0 EP0 control engine and DWC3 event dispatcher. The commands of the HID interface are in hid_cmd.c.
 *
 * Enumerates as VID 0x345F with a board-specific PID and:
 *   IF 0..1: UVC 1.10 Video Control + Video Streaming (YUY2 1080p60 / 720p120, Bulk EP 0x83)
 *   IF 2..3: UAC 1.0 Audio Control + Audio Streaming (48 kHz 16-bit stereo, Isoch EP 0x82)
 *   IF 4:    HID vendor interface (ms213x_flash / register access)
 */

/* --- USB / HID / UAC Protocol Constants --- */

#define USB_RT_TYPE_MASK        0x60u
#define USB_RT_TYPE_STD         0x00u
#define USB_RT_TYPE_CLASS       0x20u
#define USB_RT_TYPE_VENDOR      0x40u
#define USB_RT_RECIP_EP         0x02u

#define USB_REQ_GET_STATUS      0x00u
#define USB_REQ_CLEAR_FEATURE   0x01u
#define USB_REQ_SET_FEATURE     0x03u
#define USB_REQ_SET_ADDRESS     0x05u
#define USB_REQ_GET_DESCRIPTOR  0x06u
#define USB_REQ_GET_CONFIG      0x08u
#define USB_REQ_SET_CONFIG      0x09u
#define USB_REQ_GET_INTERFACE   0x0Au
#define USB_REQ_SET_INTERFACE   0x0Bu
#define USB_REQ_SET_SEL         0x30u
#define USB_REQ_SET_ISOCH_DELAY 0x31u

#define USB_DT_DEVICE           0x01u
#define USB_DT_CONFIG           0x02u
#define USB_DT_STRING           0x03u
#define USB_DT_BOS              0x0Fu
#define USB_DT_HID_REPORT       0x22u

#define USB_IF_UVC_VC           0u
#define USB_IF_UVC_VS           1u
#define USB_IF_UAC_AC           2u
#define USB_IF_UAC_AS           3u
#define USB_EP_AUDIO_IN         0x82u
#define USB_EP_VIDEO_IN         0x83u
#define USB_EP_HID_IN           0x84u

#define HID_REQ_GET_REPORT      0x01u
#define HID_REQ_SET_REPORT      0x09u
#define HID_REQ_SET_IDLE        0x0Au
#define HID_REQ_SET_PROTOCOL    0x0Bu

#define UAC_FU_MUTE_CONTROL     0x01u
#define UAC_FU_VOLUME_CONTROL   0x02u

/* --- USB Descriptors (stored in 8051 CODE flash) --- */

static const __code uint8_t desc_dev_usb2[18] = {
    18, 0x01,       /* bLength, DEVICE */
    0x00, 0x02,     /* bcdUSB 2.00 */
    0xEF, 0x02, 0x01, /* Miscellaneous / IAD */
    64,             /* bMaxPacketSize0 = 64 */
    0x5F, 0x34,     /* idVendor  = 0x345F */
    (uint8_t)USB_PID, USB_PID >> 8, /* board-specific idProduct */
    0x00, 0x21,     /* bcdDevice */
    1, 2, 3,        /* iManufacturer, iProduct, iSerialNumber */
    1               /* bNumConfigurations */
};

static const __code uint8_t desc_dev_usb3[18] = {
    18, 0x01,       /* bLength, DEVICE */
    0x00, 0x03,     /* bcdUSB 3.00 */
    0xEF, 0x02, 0x01, /* Miscellaneous / IAD */
    9,              /* bMaxPacketSize0 = 2^9 = 512 */
    0x5F, 0x34,     /* idVendor  = 0x345F */
    (uint8_t)USB_PID, USB_PID >> 8, /* board-specific idProduct */
    0x00, 0x31,     /* bcdDevice */
    1, 2, 3,
    1
};

/* USB 3.0 BOS Descriptor (22 bytes: BOS + USB2 Ext + SS Device Cap) */
static const __code uint8_t desc_bos[22] = {
    5, 0x0F, 22, 0, 2,
    /* USB 2.0 Extension */
    7, 0x10, 0x02, 0x02, 0x00, 0x00, 0x00,
    /* SuperSpeed USB Device Capability */
    10, 0x10, 0x03, 0x00, 0x0E, 0x00, 0x01, 0x0A, 0xFF, 0x07
};

/* Minimal 23-byte HID Vendor Feature Report Descriptor (Report ID 1, 8 bytes) */
static const __code uint8_t desc_hid_report[HID_REPORT_DESC_LEN] = {
    0x06, 0x00, 0xFF, /* Usage Page (Vendor Defined 0xFF00) */
    0x09, 0x01,       /* Usage (0x01) */
    0xA1, 0x01,       /* Collection (Application) */
    0x85, 0x01,       /*   Report ID (1) */
    0x09, 0x01,       /*   Usage (0x01) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x26, 0xFF, 0x00, /*   Logical Maximum (255) */
    0x75, 0x08,       /*   Report Size (8) */
    0x95, 0x08,       /*   Report Count (8) */
    0xB1, 0x02,       /*   Feature (Data,Var,Abs) */
    0xC0              /* End Collection */
};

static const __code uint8_t sample_rate_48k[3] = { 0x80, 0xBB, 0x00 }; /* 48000 Hz */

static const __code uint8_t desc_str0[4] = { 4, 0x03, 0x09, 0x04 };
/* The other strings are ASCII, ep0_send_str() makes UTF-16 of them */
static const __code char str_manufacturer[] = "open-ms2130";
#if defined(BOARD_MS2131S)
static const __code char str_product[] = "MS2131S Capture";
#elif defined(BOARD_MS2130S)
static const __code char str_product[] = "MS2130S Capture";
#elif defined(BOARD_MS2131)
static const __code char str_product[] = "MS2131 Capture"; /* many programs show it after the manufacturer's */
#else
static const __code char str_product[] = "MS2130 Capture";
#endif

/* --- DWC3 Event Ring & EP0 State --- */

enum {
    EP0_SETUP = 0,
    EP0_DATA_IN,
    EP0_DATA_OUT,
    EP0_STATUS2_IN_WAIT,
    EP0_STATUS3_OUT_WAIT,
    EP0_STATUS3_IN_WAIT,
    EP0_STATUS_ACTIVE,
    EP0_HELD                /* a request waits for its turn (ep0_hold) */
};

enum {
    OUT_NONE = 0,
    OUT_HID_SET,
    OUT_UVC_PROBE,
    OUT_UVC_COMMIT,
    OUT_UVC_PU,
    OUT_UAC_MUTE,
    OUT_UAC_VOLUME,
    OUT_FLASH_PAGE
};

static __xdata uint8_t evt_pos;
static __xdata uint8_t ep0_state;
static __xdata uint8_t ep0_setup_armed;
static __xdata uint8_t ep0_pending_out;
static __xdata uint8_t ep0_pu_cs;
static __bit usb_is_ss;

uint8_t usb_hid_is_superspeed(void) {
    return usb_is_ss;
}
static __xdata uint8_t usb_config_val;
#ifdef BOARD_MS2130S
static __xdata uint8_t host_seen;   /* a link came up since the start or the last retry (usb_hid_retry_tick) */
#endif
static __xdata uint8_t audio_alt;
#ifdef BOARD_MS2130S
static __xdata uint8_t ep5_wants_start;    /* usb_hid_drain() took an XFERNOTREADY of the audio endpoint */
#endif
static __bit ep7_start_pending;
static __bit ep5_start_pending;
static __xdata uint16_t ep5_pending_uframe;
__xdata uint8_t ep0_setup[8];

static void ep0_arm_setup(void) {
    ep0_state = EP0_SETUP;
    ep0_pending_out = OUT_NONE;
    if (!ep0_setup_armed) {
        ep0_setup_armed = 1;
        dwc3_ep0_start_trb(0, DWC3_DMA_EP0_SETUP, 8u, DWC3_TRBCTL_CONTROL_SETUP);
    }
}

#ifdef BOARD_MS2130S
/*
 * While video and sound stream over USB 3.0, a control transfer at the wrong moment made the controller miss
 * audio packets (2 ms lost per gap, ~10 times a second at 1000 requests a second). It depends on the
 * microframe in which the data stage starts: from microframe 0 of the 8 per audio packet there was no loss,
 * from 3 or 4 it was 40 to 60 gaps a second. So wait for microframe 0, 1 ms at most.
 */
__xdata uint8_t usb_dbg_ep0_late;    /* data stages started without their microframe */

static void ep0_wait_slot(void) {
    static __xdata uint8_t n;
    if (!usb_is_ss || !audio_is_streaming() || !uvc_is_streaming()) return;
    for (n = 60u; n; n--)
        if (((uint8_t)dwc3_uframe() & 7u) == 0u) return;
    usb_dbg_ep0_late++;
}
#else
#define ep0_wait_slot()
#endif

/*
 * EP0 IN data stage: bytes go into DWC3 DMA RAM in 4-byte LE words, the first 1 KB to
 * DWC3_DMA_EP0_DATA, the rest (UVC config descriptors) to DWC3_DMA_EP0_DATA2 (chained TRB).
 * ep0_begin(), ep0_put*(), ep0_end() starts the transfer. Bytes past the request's wLength are dropped.
 */
static __xdata uint16_t ep0_pos, ep0_lim;
static __xdata uint8_t  ep0_word[4];

void ep0_begin(void) {
    ep0_pos = 0u;
    ep0_lim = LE16(&ep0_setup[6]);           /* wLength */
    if (ep0_lim > DWC3_DMA_EP0_MAXLEN + DWC3_DMA_EP0_LEN2) ep0_lim = DWC3_DMA_EP0_MAXLEN + DWC3_DMA_EP0_LEN2;
}

static void ep0_flush(uint16_t i) {
    dwc3_mem_write32((i < DWC3_DMA_EP0_MAXLEN) ? (uint16_t)(DWC3_DMA_EP0_DATA + i)
                     : (uint16_t)(DWC3_DMA_EP0_DATA2 - DWC3_DMA_EP0_MAXLEN + i),
                     *(__xdata uint32_t *)ep0_word);
}

void ep0_put(uint8_t b) {
    if (ep0_pos >= ep0_lim) return;
    ep0_word[(uint8_t)ep0_pos & 3u] = b;
    ep0_pos++;
    if (((uint8_t)ep0_pos & 3u) == 0u) ep0_flush(ep0_pos - 4u);
}

void ep0_put16(uint16_t v) {
    ep0_put((uint8_t)v);
    ep0_put((uint8_t)(v >> 8));
}

void ep0_put32(uint32_t v) {
    ep0_put16((uint16_t)v);
    ep0_put16((uint16_t)(v >> 16));
}

void ep0_put_bytes(const uint8_t *src, uint8_t len) {
    while (len--) ep0_put(*src++);
}

void ep0_data_in(uint16_t len) {
    ep0_state = EP0_DATA_IN;
    if (len > DWC3_DMA_EP0_MAXLEN) {
        dwc3_ep0_start_data_in_chained((uint16_t)(len - DWC3_DMA_EP0_MAXLEN));
    } else {
        ep0_wait_slot();
        dwc3_ep0_start_trb(1, DWC3_DMA_EP0_DATA, len, DWC3_TRBCTL_CONTROL_DATA);
    }
}

void ep0_end(void) {
    uint16_t len = ep0_pos;
    if ((uint8_t)len & 3u) {
        for (uint8_t b = (uint8_t)len & 3u; b < 4u; b++) ep0_word[b] = 0u;
        ep0_flush(len & ~3u);
    }
    ep0_data_in(len);
}

/* Data stage to the host: len bytes from CODE or XDATA (a generic pointer) */
static void ep0_send(const uint8_t *src, uint8_t len) {
    ep0_begin();
    ep0_put_bytes(src, len);
    ep0_end();
}

/* The low len (1 or 2) bytes of a value */
static void ep0_send_val(uint16_t v, uint8_t len) {
    ep0_begin();
    ep0_put((uint8_t)v);
    if (len > 1u) ep0_put((uint8_t)(v >> 8));
    ep0_end();
}

/* A string descriptor */
static void ep0_send_str(const char *str) {
    uint8_t n = 0u;
    while (str[n]) n++;
    ep0_begin();
    ep0_put((uint8_t)(2u + 2u * n));
    ep0_put(USB_DT_STRING);
    while (n--) ep0_put16((uint8_t)*str++);
    ep0_end();
}

/* The fewest bytes each OUT_* acts on. A shorter data stage would be completed with what the last
 * transfer left in the buffer, and one of no bytes never comes at all */
static const __code uint8_t ep0_out_min[] = {
    1u,                     /* OUT_NONE: SET_SEL, the sample rate */
    HID_REPORT_LEN,         /* a report without its ID */
    UVC_PROBE_LEN_MIN, UVC_PROBE_LEN_MIN,
    2u,                     /* a Processing Unit value */
    1u, 2u,                 /* mute, volume */
    1u                      /* OUT_FLASH_PAGE: hid_flash_request() takes whole pages only */
};

/* Data stage from the host; out = what to do with the data (OUT_*). Returns 0 to stall: wLength is too short */
static uint8_t ep0_receive(uint8_t out) {
    if (ep0_setup[7] == 0u && ep0_setup[6] < ep0_out_min[out]) return 0u;
    ep0_pending_out = out;
    ep0_state = EP0_DATA_OUT;
    ep0_wait_slot();
    /* Whole packets: a flash page is a short 512-byte packet, or four of 64 */
    dwc3_ep0_start_trb(0, DWC3_DMA_EP0_DATA, usb_is_ss ? 512u : (out == OUT_FLASH_PAGE) ? 256u : 64u,
                       DWC3_TRBCTL_CONTROL_DATA);
    return 1u;
}

void ep0_receive_page(void) {
    (void)ep0_receive(OUT_FLASH_PAGE);
}

void ep0_no_data(void) {
    ep0_state = EP0_STATUS2_IN_WAIT;
}

/* The host starts EP 0x83 from scratch: it sends sequence number 0 next, and so must we */
static void video_ep_reset(void) {
    uvc_stream_stop();
    dwc3_ep_bulk_in_clear_halt();
}

/* Standard requests. Returns 0 to stall. */
static uint8_t ep0_std_request(void) {
    uint8_t  value  = ep0_setup[2];                 /* wValue, low byte */
    uint16_t wIndex = LE16(&ep0_setup[4]);
    uint8_t  ep     = 0u;                           /* endpoint address if the recipient is one */

    if ((ep0_setup[0] & USB_RT_RECIP_MASK) == USB_RT_RECIP_EP && ep0_setup[5] == 0u) ep = ep0_setup[4];

    switch (ep0_setup[1]) {
        case USB_REQ_GET_DESCRIPTOR:
            switch (ep0_setup[3]) {
                case USB_DT_DEVICE:
                    ep0_send(usb_is_ss ? desc_dev_usb3 : desc_dev_usb2, sizeof(desc_dev_usb2));
                    return 1u;
                case USB_DT_CONFIG:
                    ep0_begin();
                    uvc_put_config();
                    ep0_end();
                    return 1u;
                case USB_DT_BOS:
                    ep0_send(desc_bos, sizeof(desc_bos));
                    return 1u;
                case USB_DT_STRING:
                    if (value == 0u)      ep0_send(desc_str0, sizeof(desc_str0));
                    else if (value == 1u) ep0_send_str(str_manufacturer);
                    else if (value == 2u) ep0_send_str(str_product);
                    else if (value == 3u) ep0_send_str(hid_serial);
                    else return 0u;
                    return 1u;
                case USB_DT_HID_REPORT:
                    ep0_send(desc_hid_report, sizeof(desc_hid_report));
                    return 1u;
            }
            return 0u;
        case USB_REQ_GET_CONFIG:
            ep0_send_val(usb_config_val, 1u);
            return 1u;
        case USB_REQ_GET_INTERFACE:
            ep0_send_val((wIndex == USB_IF_UAC_AS) ? audio_alt : 0u, 1u);
            return 1u;
        case USB_REQ_GET_STATUS:
            ep0_send_val(0u, 2u);
            return 1u;
        case USB_REQ_SET_SEL:
            return ep0_receive(OUT_NONE);

        /* The rest has no data stage */
        case USB_REQ_SET_ADDRESS:
            dwc3_set_address(value);
            break;
        case USB_REQ_SET_CONFIG:
            usb_config_val = value;
            audio_alt = 0u;
            if (value == 1u) {
                dwc3_ep_start_cfg();
                dwc3_ep_bulk_in_cfg(usb_is_ss ? 1024u : 512u, usb_is_ss ? 15u : 0u);
                dwc3_ep_isoch_in_cfg();
                dwc3_ep_intr_in_cfg();
            }
            break;
        case USB_REQ_CLEAR_FEATURE:
#ifdef BOARD_MS2130S
            if ((ep0_setup[0] & USB_RT_RECIP_MASK) == USB_RT_RECIP_EP && ep != USB_EP_HID_IN
                && ep != USB_EP_VIDEO_IN && ep != USB_EP_AUDIO_IN) return 0u;
#endif
            if (ep == USB_EP_VIDEO_IN) {
                video_ep_reset();
            } else if (ep == USB_EP_AUDIO_IN) {
                audio_stream_stop();
                /* Never issue a command while the async End Transfer is pending;
                 * the EPCMDCMPLT handler issues CLEARSTALL / re-arms instead. */
                if (!dwc3_ep_isoch_in_is_ending()) {
                    dwc3_ep_cmd0(DWC3_EP_ISOCH_IN_PHYS, DWC3_DEPCMD_CLEARSTALL);
                }
            } else if (ep == USB_EP_HID_IN) {
                /* usbhid clears a halt after an error; resets the data toggle / seq num */
                dwc3_ep_cmd0(DWC3_EP_HID_IN_PHYS, DWC3_DEPCMD_CLEARSTALL);
            }
            break;
        case USB_REQ_SET_INTERFACE:
            if (wIndex > USB_IF_HID || LE16(&ep0_setup[2]) > (wIndex == USB_IF_UAC_AS ? 1u : 0u)) return 0u;
            if (wIndex == USB_IF_UVC_VS) {
                /* A program over libusb that ends without clearing the halt leaves this as the only sign. Ignored,
                 * the next stream got nothing but errors (-71 on Linux) */
                video_ep_reset();
            } else if (wIndex == USB_IF_UAC_AS) {
                audio_alt = value;
#ifdef BOARD_MS2130S
                ep5_wants_start = 0u;
#endif
                if (value == 0u) {
                    ep5_start_pending = 0u;
                    audio_stream_stop();
                } else if (!dwc3_ep_isoch_in_is_active() && !dwc3_ep_isoch_in_is_ending()) {
                    dwc3_ep_cmd0(DWC3_EP_ISOCH_IN_PHYS, DWC3_DEPCMD_CLEARSTALL);
                }
            }
            break;
        case USB_REQ_SET_FEATURE:
        case USB_REQ_SET_ISOCH_DELAY:
            break;
        default:
            return 0u;
    }
    ep0_no_data();
    return 1u;
}

/* Class requests to the UVC (IF 0/1), UAC (IF 2, EP 0x82) and HID (IF 4) interfaces.
 * Returns 0 to stall. */
static uint8_t ep0_class_request(void) {
    uint8_t in    = ep0_setup[0] & USB_RT_DIR_IN;
    uint8_t bReq  = ep0_setup[1];
    uint8_t cs    = ep0_setup[3];                   /* control selector */
    uint8_t iface = ep0_setup[4];                   /* or endpoint */
    uint8_t unit  = ep0_setup[5];
    uint8_t n;

#ifdef BOARD_MS2130S
    if (iface >= USB_IF_HID && (unit != 0u || (iface != USB_IF_HID && iface != USB_EP_AUDIO_IN))) return 0u;
    /* ms213x_flash asks an S device for 64 bytes and gets the 9 there are */
    if (iface == USB_IF_HID && (bReq == HID_REQ_GET_REPORT || bReq == HID_REQ_SET_REPORT)
        && (LE16(&ep0_setup[2]) != 0x0301u || LE16(&ep0_setup[6]) < 8u
            || (bReq == HID_REQ_SET_REPORT && LE16(&ep0_setup[6]) > 9u))) return 0u;
#endif
    switch (iface) {
        case USB_IF_HID:
            if (bReq == HID_REQ_GET_REPORT && in) {
                hid_send_report();
                return 1u;
            }
            if (bReq == HID_REQ_SET_REPORT && !in) {
                return ep0_receive(OUT_HID_SET);
            }
            if (bReq == HID_REQ_SET_IDLE || bReq == HID_REQ_SET_PROTOCOL) {
                ep0_no_data();
                return 1u;
            }
            return 0u;

        case USB_IF_UVC_VS: /* VS_PROBE / VS_COMMIT */
            if (cs != UVC_VS_PROBE_CONTROL && cs != UVC_VS_COMMIT_CONTROL) return 0u;
            if (!in) {
                if (bReq != UVC_SET_CUR) return 0u;
                return ep0_receive((cs == UVC_VS_COMMIT_CONTROL) ? OUT_UVC_COMMIT : OUT_UVC_PROBE);
            }
            switch (bReq) {
                case UVC_GET_CUR:
                case UVC_GET_MIN:
                case UVC_GET_MAX:
                case UVC_GET_DEF:
                    uvc_fill_probe(bReq, cs == UVC_VS_COMMIT_CONTROL);
                    ep0_send(uvc_ctrl_buf, UVC_PROBE_LEN);
                    return 1u;
                case UVC_GET_LEN:
                    ep0_send_val(UVC_PROBE_LEN, 2u);
                    return 1u;
                case UVC_GET_INFO:
                    ep0_send_val(0x03u, 1u);        /* GET + SET supported */
                    return 1u;
            }
            return 0u;

        case USB_IF_UVC_VC:
            if (unit != UVC_PU_UNIT_ID) {           /* GET_CUR (e.g. error code) */
                if (bReq != UVC_GET_CUR || !in) return 0u;
                ep0_send_val(0u, 1u);
                return 1u;
            }
            if (in) {
                n = uvc_pu_get(cs, bReq);
                if (n == 0u) return 0u;
                ep0_send(uvc_ctrl_buf, n);
                return 1u;
            }
            if (bReq != UVC_SET_CUR || !uvc_pu_known(cs)) return 0u;
            ep0_pu_cs = cs;
            return ep0_receive(OUT_UVC_PU);

        case USB_IF_UAC_AC: /* Feature Unit ID 2: mute, volume */
            if (cs == UAC_FU_VOLUME_CONTROL) {
                if (in) {
                    int16_t v;
                    if (bReq == UVC_GET_CUR)      v = audio_get_volume();
                    else if (bReq == UVC_GET_MIN) v = AUDIO_VOL_MIN;
                    else if (bReq == UVC_GET_MAX) v = 0;
                    else if (bReq == UVC_GET_RES) v = AUDIO_VOL_RES;
                    else return 0u;
                    ep0_send_val((uint16_t)v, 2u);
                    return 1u;
                }
                n = OUT_UAC_VOLUME;
            } else if (cs == UAC_FU_MUTE_CONTROL) {
                if (in) {
                    if (bReq != UVC_GET_CUR) return 0u;
                    ep0_send_val(audio_get_mute(), 1u);
                    return 1u;
                }
                n = OUT_UAC_MUTE;
            } else {
                return 0u;
            }
            if (bReq != UVC_SET_CUR) return 0u;
            return ep0_receive(n);

        case USB_EP_AUDIO_IN: /* sample rate, fixed at 48 kHz */
            if ((ep0_setup[0] & USB_RT_RECIP_MASK) != USB_RT_RECIP_EP || unit != 0u) return 0u;
            if (in && bReq == UVC_GET_CUR) {
                ep0_send(sample_rate_48k, sizeof(sample_rate_48k));
                return 1u;
            }
            if (in || bReq != UVC_SET_CUR) return 0u;
            return ep0_receive(OUT_NONE);
    }
    return 0u;
}

#ifndef BOARD_MS2130S
/*
 * 2560x1440 at 50 and 60 fps needs nearly all of USB 3.0, and a control request takes ~0.15 ms of it while sound is
 * recorded. A program that reads the whole status sends ~60 in a row: the video lost ~10 ms, more than the 0.2 to 0.5
 * a frame can make up for, so the picture stuttered at each of them (1440p60, 3 a second: 12 to 26 gaps in 5 s). So
 * during such a stream they get their answer one by one, EP0_SPACING apart. The host just waits for the data stage.
 * Only requests with one: without, the event that asks for the status stage could come in meanwhile. Not for the
 * flash, where a whole image takes thousands of them. And not the picture and sound controls: those come one at a time,
 * and Linux hands out no video frame while one waits (frames came up to 0.2 s late).
 */
#define EP0_SPACING 128u                     /* uframes: 16 ms, about one request per frame */
static __xdata uint16_t ep0_last;            /* when the last one was answered */

static uint8_t ep0_hold(void) {
    uint16_t now;
    if (!uvc_is_streaming() || !video_is_full_rate() || (ep0_setup[0] & USB_RT_TYPE_MASK) != USB_RT_TYPE_CLASS
        || ep0_setup[4] != USB_IF_HID
        || !ep0_setup[6]                     /* wLength: none has a multiple of 256 */
        || hid_cmd[0] >= HID_OP_FLASH_READ) return 0u;
    now = dwc3_uframe();
    if (((now - ep0_last) & 0x3FFFu) < EP0_SPACING) return 1u;
    ep0_last = now;
    return 0u;
}
#endif

static void ep0_handle_setup(void) {
    uint8_t type = ep0_setup[0] & USB_RT_TYPE_MASK;

    if ((type == USB_RT_TYPE_STD && ep0_std_request())
        || (type == USB_RT_TYPE_CLASS && ep0_class_request())
        || (type == USB_RT_TYPE_VENDOR && hid_flash_request())) return;
    dwc3_ep0_stall();
    ep0_arm_setup();
}

/* The data stage of a request from the host is complete: act on it */
static void ep0_handle_data_out(void) {
    uint8_t out = ep0_pending_out;
    uint8_t n = (out == OUT_UVC_PROBE || out == OUT_UVC_COMMIT) ? UVC_PROBE_LEN : 2u;

    if (out == OUT_NONE) return;
    if (out == OUT_FLASH_PAGE) {
        hid_flash_page_received();
        return;
    }
    if (out == OUT_HID_SET) {
        hid_report_received();
        return;
    }
    dwc3_mem_read_bytes(DWC3_DMA_EP0_DATA, uvc_ctrl_buf, n);
    switch (out) {
        case OUT_UVC_PROBE:
        case OUT_UVC_COMMIT:
            uvc_apply_probe(out == OUT_UVC_COMMIT);
            break;
        case OUT_UVC_PU:
            uvc_pu_set(ep0_pu_cs);
            break;
        case OUT_UAC_MUTE:
            audio_set_mute(uvc_ctrl_buf[0]);
            break;
        case OUT_UAC_VOLUME:
            audio_set_volume((int16_t)LE16(uvc_ctrl_buf));
            break;
    }
}

/* After a bus reset or a new connection: wait for the first SETUP.
 * In the middle of a control transfer the core stays in it. The SETUP then never came in: the host got no answer any
 * more and gave the card up (error -71), until a replug. It takes both, the end of the stage that runs and the stall,
 * which puts the core back to waiting for a SETUP */
static void ep0_recover(void) {
    if (ep0_state != EP0_SETUP) {
        if (ep0_state == EP0_DATA_IN || ep0_state == EP0_DATA_OUT || ep0_state == EP0_STATUS_ACTIVE) dwc3_ep0_stop();
        dwc3_ep0_stall();
    }
    ep0_arm_setup();
}

static void usb_bus_reset(void) {
    /* Returning to SETUP here aborts GET_REPORT without completing its status stage. */
    hid_bus_reset();
    ep7_start_pending = 0u;
    ep5_start_pending = 0u;
    audio_alt = 0u;
    uvc_stream_stop();
    audio_stream_stop();
    dwc3_ep_bulk_in_reset_state();
    dwc3_ep_isoch_in_reset_state();
    dwc3_set_address(0u);
    usb_config_val = 0u;
    ep0_recover();
}

#ifndef USB_HID_TEST /* tests/usb_hid_test.c has its own */
static void handle_dwc3_event(uint32_t ev) {
    /* Bits 15:0 say what happened, 31:16 are the event's parameter */
    uint16_t what = (uint16_t)ev;
    uint16_t parm = (uint16_t)(ev >> 16);
    uint8_t  ev_type;

    if ((uint8_t)what & 1u) {
        /* Device Event */
        ev_type = (uint8_t)(what >> 8) & 0x0Fu;
        if (ev_type == DWC3_DEVT_USBRST) {
            usb_bus_reset();
        } else if (ev_type == DWC3_DEVT_CONNECTDONE) {
            uint16_t mps;
#ifdef BOARD_MS2130S
            host_seen = 1u;
#endif
            usb_is_ss = (((uint8_t)dwc3_reg_read(DWC3_DSTS) & 0x07u) == DWC3_DSTS_SUPERSPEED) ? 1u : 0u;
            mps = usb_is_ss ? 512u : 64u;
            dwc3_ep0_cfg(0, mps, 1);
            dwc3_ep0_cfg(1, mps, 1);
            ep0_recover();
        }
    } else {
        /* Endpoint Event */
        uint8_t ep = ((uint8_t)what >> 1) & 0x1Fu;
        uint8_t cmd_type = (uint8_t)(parm >> 8) & 0x0Fu;     /* EPCMDCMPLT */
        ev_type = (uint8_t)(what >> 6) & 0x0Fu;

        if (ep == DWC3_EP_ISOCH_IN_PHYS) { /* Isoch IN EP 0x82 (UAC Audio) */
            if (ev_type == DWC3_DEPEVT_EPCMDCMPLT) {
                if (cmd_type == (uint8_t)DWC3_DEPCMD_ENDTRANSFER) {
                    dwc3_ep_isoch_in_on_cmd_complete();
                    if (audio_alt == 1u) {
                        if (ep5_start_pending) {
                            ep5_start_pending = 0u;
                            audio_stream_start(ep5_pending_uframe);
                        } else {
                            /* Guarantee DWC3 fires a fresh 16-bit uFrame XFERNOTREADY on next 1 ms poll */
                            dwc3_ep_cmd0(DWC3_EP_ISOCH_IN_PHYS, DWC3_DEPCMD_CLEARSTALL);
                        }
                    } else {
                        ep5_start_pending = 0u;
                    }
                }
            } else if (ev_type == DWC3_DEPEVT_XFERNOTREADY) { /* bits 31:16 = current uFrame */
                if (audio_alt == 1u) {
                    if (dwc3_ep_isoch_in_is_ending()) {
                        ep5_start_pending = 1u;
                        ep5_pending_uframe = parm;
                    } else {
                        audio_on_xfer_not_ready(parm);
                    }
                }
            } else if (ev_type == DWC3_DEPEVT_XFERCOMPLETE) {
                audio_on_xfer_complete();
            }
            return;
        }

        if (ep == DWC3_EP_BULK_IN_PHYS) { /* Bulk IN EP 0x83 (UVC Video) */
            if (ev_type == DWC3_DEPEVT_EPCMDCMPLT) {
                if (cmd_type == (uint8_t)DWC3_DEPCMD_ENDTRANSFER) {
                    dwc3_ep_bulk_in_on_cmd_complete();
                    uvc_on_ep7_cmd_complete();
                    if (ep7_start_pending) {
                        ep7_start_pending = 0u;
                        uvc_stream_start();
                    }
                }
            } else if (ev_type == DWC3_DEPEVT_XFERNOTREADY) {
                if (dwc3_ep_bulk_in_is_ending()) {
                    ep7_start_pending = 1u;
                } else {
                    uvc_stream_start();
                }
            } else if (ev_type == DWC3_DEPEVT_XFERCOMPLETE) {
                uvc_stream_on_xfer_complete();
            }
            return;
        }
        if (ep > 1u) return;

        if (ev_type == DWC3_DEPEVT_XFERCOMPLETE) {
            if (ep0_state == EP0_SETUP && ep == 0u) {
                ep0_setup_armed = 0;
                dwc3_mem_read_bytes(DWC3_DMA_EP0_SETUP, ep0_setup, 8u);
#ifndef BOARD_MS2130S
                if (ep0_hold()) {
                    ep0_state = EP0_HELD;
                    return;
                }
#endif
                ep0_handle_setup();
            } else if (ep0_state == EP0_DATA_IN && ep == 1u) {
                ep0_state = EP0_STATUS3_OUT_WAIT;
            } else if (ep0_state == EP0_DATA_OUT && ep == 0u) {
                ep0_handle_data_out();
                ep0_pending_out = OUT_NONE;
                ep0_state = EP0_STATUS3_IN_WAIT;
            } else if (ep0_state == EP0_STATUS_ACTIVE) {
                ep0_arm_setup();
            }
        } else if (ev_type == DWC3_DEPEVT_XFERNOTREADY
                   && (uint8_t)(what >> 12) == DWC3_DEPEVT_STATUS_CTRL_STS) {
            /* The host waits for the status stage */
            if (ep0_state == ((ep == 0u) ? EP0_STATUS3_OUT_WAIT : EP0_STATUS3_IN_WAIT)) {
                dwc3_ep0_start_trb(ep, DWC3_DMA_EP0_DATA, 0u, DWC3_TRBCTL_CONTROL_STATUS3);
            } else if (ep0_state == EP0_STATUS2_IN_WAIT && ep == 1u) {
                dwc3_ep0_start_trb(1, DWC3_DMA_EP0_DATA, 0u, DWC3_TRBCTL_CONTROL_STATUS2);
            } else {
                return;
            }
            ep0_state = EP0_STATUS_ACTIVE;
        }
    }
}
#endif

#ifndef BOARD_MS2130S
/* Events usb_hid_drain_long() set aside, oldest first. usb_hid_poll() handles them before newer ones */
#define EVT_KEPT_MAX 4u
static __xdata uint32_t evt_kept[EVT_KEPT_MAX];
static __xdata uint8_t evt_kept_n, evt_kept_pos;
#endif

static __bit in_usb_poll;

void usb_hid_init(void) {
    evt_pos = 0;
#ifndef BOARD_MS2130S
    evt_kept_n = evt_kept_pos = 0u;
#endif
    in_usb_poll = 0u;
    ep0_state = EP0_SETUP;
    ep0_setup_armed = 1; /* dwc3_core_init() arms initial SETUP TRB */
    ep0_pending_out = OUT_NONE;
    ep7_start_pending = 0u;
    ep5_start_pending = 0u;
    audio_alt = 0u;
    usb_is_ss = 0;
    usb_config_val = 0;
    hid_init(); /* before dwc3_core_init(): the host reads iSerial during enumeration */
    uvc_init();
    dwc3_core_init();
}

uint8_t usb_hid_audio_alt(void) {
    return audio_alt;
}

uint8_t usb_hid_is_configured(void) {
    return usb_config_val == 1u;
}

#ifdef BOARD_MS2130S
/*
 * A host that has found the card but hasn't configured it within 8 s has given up, or gets no answers:
 * connect anew, which used to take a replug. Three times at most, for a host that never configures it.
 */
#define RETRY_TICKS 80u
#define RETRY_MAX   3u
__xdata uint8_t usb_dbg_retries;                /* new connections since the card was last configured */
__xdata uint8_t usb_dbg_retry_all;              /* ... since the start */
static __xdata uint8_t retry_ticks;

void usb_hid_retry_tick(void) {                 /* ~10 Hz */
    if (usb_config_val) {
        retry_ticks = 0u;
        usb_dbg_retries = 0u;
        host_seen = 0u;         /* a host that takes the configuration away again wants it so */
        return;
    }
    if (!host_seen || usb_dbg_retries >= RETRY_MAX || ++retry_ticks < RETRY_TICKS) return;
    retry_ticks = 0u;
    host_seen = 0u;
    usb_dbg_retries++;
    usb_dbg_retry_all++;
    dwc3_leave();
    usb_hid_init();
}

/*
 * The controller's event buffer holds 64 events. A video start keeps the main loop busy for
 * more than 100 ms, and meanwhile two endpoints can add events about once a millisecond: audio
 * without a transfer, and video whose transfer waits for its first payload. Blocking waits
 * therefore call usb_hid_drain(), which moves the events to a queue and drops those two kinds
 * (it notes the first for usb_hid_drain_start_audio(), nothing uses the second). Before that the card once stopped
 * answering control requests at a video start with audio running.
 */
#define EVQ_LEN 32u
static __xdata uint32_t evq[EVQ_LEN];
static __xdata uint8_t  evq_head, evq_n;
static __xdata uint32_t evq_ev;
static __xdata uint16_t evq_cnt;
__xdata uint8_t  usb_dbg_evt_max;     /* most events found waiting (64 = full) */
__xdata uint8_t  usb_dbg_evq_lost;    /* events dropped because the queue was full */
static __xdata uint16_t ep5_wait_uframe;
static __xdata uint8_t  ep5_rearm_calls;
__xdata uint8_t  usb_dbg_aud_early;   /* audio streams started from inside a video start */
__xdata uint8_t  usb_dbg_aud_nrdy;    /* XFERNOTREADYs drained while audio was not running */
__xdata uint8_t  usb_dbg_aud_rearm;   /* CLEARSTALLs issued from inside a video start to get one */

static uint8_t evt_read(void) {
    evq_cnt = (uint16_t)dwc3_reg_read(DWC3_GEVNTCOUNT0) & 0xFFFCu;
    if ((uint8_t)(evq_cnt >> 2) > usb_dbg_evt_max) usb_dbg_evt_max = (uint8_t)(evq_cnt >> 2);
    if (evq_cnt < 4u) return 0u;
    evq_ev = dwc3_mem_read32((uint16_t)(DWC3_DMA_EVT_BUF + evt_pos));
    evt_pos = (uint8_t)((evt_pos + 4u) & 0xFCu);
    dwc3_reg_write(DWC3_GEVNTCOUNT0, 4uL);
    /* Full: events were lost, perhaps a SETUP, and control transfers would stay dead. Let the
     * watchdog restart the firmware; its record then shows this loop. */
    if ((evq_cnt >= DWC3_DMA_EVT_SIZE - 4u || ((uint16_t)evq_ev & 0x0F01u) == 0x0B01u) && EA) {
        for (;;) { }
    }
    return 1u;
}

void usb_hid_drain(void) {
    uint8_t n;
    for (n = 0u; n < 64u && evt_read(); n++) {
        if (((uint16_t)evq_ev & 0x03FFu)
            == ((DWC3_EP_ISOCH_IN_PHYS << 1) | (DWC3_DEPEVT_XFERNOTREADY << 6))) {
            ep5_wait_uframe = (uint16_t)(evq_ev >> 16);
            ep5_wants_start = 1u;
            if (!audio_is_streaming()) usb_dbg_aud_nrdy++;
            continue;
        }
        if (((uint16_t)evq_ev & 0x83FFu)    /* bit 15: a transfer is active */
            == (0x8000u | (DWC3_EP_BULK_IN_PHYS << 1) | (DWC3_DEPEVT_XFERNOTREADY << 6))) continue;
        if (evq_n == EVQ_LEN) {
            usb_dbg_evq_lost++;
            continue;
        }
        evq[(uint8_t)(evq_head + evq_n) & (EVQ_LEN - 1u)] = evq_ev;
        evq_n++;
    }
}

/* For flash work under a request handler. The queue above keeps what means something. Only while video
 * streams: flash reads also run before the USB core is set up, when its event count means nothing. */
void usb_hid_drain_long(void) {
    if (uvc_is_streaming()) usb_hid_drain();
}

/*
 * For the waits of a video start (~0.5 s). Audio opened together with the video would only start after it,
 * and Linux gives up on a recording after 0.55 s without sound. The XFERNOTREADY that would start it can be
 * missing: the controller did not raise another in 21 such starts until CLEARSTALL asked for one. Nothing on the way here may be in the middle
 * of an endpoint command or use the audio functions.
 */
void usb_hid_drain_start_audio(void) {
    usb_hid_drain();
    if (audio_alt != 1u || audio_is_streaming()) {
        ep5_wants_start = 0u;
        ep5_rearm_calls = 0u;
        return;
    }
    if (dwc3_ep_isoch_in_is_ending()) return;
    if (ep5_wants_start) {      /* perhaps taken by an earlier usb_hid_drain() */
        ep5_wants_start = 0u;
        ep5_rearm_calls = 0u;
        audio_stream_start(ep5_wait_uframe);
        if (audio_is_streaming()) usb_dbg_aud_early++;
    } else if (++ep5_rearm_calls >= 32u) {
        /* No event: ask for a new one, as audio_watchdog_poll() does, which can't run now */
        ep5_rearm_calls = 0u;
        usb_dbg_aud_rearm++;
        dwc3_ep_cmd0(DWC3_EP_ISOCH_IN_PHYS, DWC3_DEPCMD_CLEARSTALL);
    }
}

void usb_hid_poll(void) {
    uint8_t n;
    wd_feed();
    if (in_usb_poll) {
        usb_hid_drain();
        return;
    }
    in_usb_poll = 1u;
    for (n = 0u; n < 64u; n++) {
        if (evq_n) {
            evq_ev = evq[evq_head];
            evq_head = (evq_head + 1u) & (EVQ_LEN - 1u);
            evq_n--;
        } else if (!evt_read()) {
            break;
        }
        handle_dwc3_event(evq_ev);
    }
    /* HID_OP_RELOAD: the host has read the answer. The streams end first (restart_tick) */
    if (hid_reload_now) {
        hid_reload_now = 0u;
        restart_reload();
    }
    /* "restart" or a reload, between two requests, so that none is cut off */
    if (restart_due && ep0_state == EP0_SETUP) {
        if (restart_due == RESTART_DUE_ROM) {
            /* Off the bus for more than a second in all. The host sometimes takes the loss of the link for a
             * broken one and resets it for up to 0.8 s: if the new firmware is back by then, it goes on
             * with the old address and state, and twice nothing got it working again. */
            dwc3_leave();
            restart_go_rom();
        }
        dwc3_stop();
        restart_go();
    }
    in_usb_poll = 0u;
}
#else
/* Most events found waiting (write 0 over HID to restart). The buffer holds 64, but no more than 49 were ever
 * seen, not even after 50 ms without a poll, so a reading in the forties can already be a full one. With
 * events lost USB can be dead until a replug */
__xdata uint8_t usb_dbg_evt_max;
#define EVT_BUF_ENTRIES ((uint8_t)(DWC3_DMA_EVT_SIZE / 4u))
/* Events the drains took, for the loop below. Stops at a full buffer: usb_hid_drain_long() can take more
 * than 255 under one handler, and the loop never has more than a full buffer left to do */
static __xdata uint8_t evt_drained;

static uint8_t evt_waiting(void) {
    uint8_t n = (uint8_t)((uint16_t)dwc3_reg_read(DWC3_GEVNTCOUNT0) >> 2);
    if (n > usb_dbg_evt_max) usb_dbg_evt_max = n;
    return n;
}

static void evt_next(void) {
    evt_pos = (uint8_t)((evt_pos + 4u) & 0xFCu);
    dwc3_reg_write(DWC3_GEVNTCOUNT0, 4uL);
}

/* Take the events out that mean nothing. At one that does: set it aside, if fewer than keep are, else stop */
static void evt_drain(uint8_t keep) {
    uint8_t n;
    uint32_t ev;
    if (!uvc_is_streaming()) return;
    for (n = evt_waiting(); n; n--) {
        ev = dwc3_mem_read32((uint16_t)(DWC3_DMA_EVT_BUF + evt_pos));
        /* Endpoint event (bit 0 = 0), EP 7 (bits 5..1), XFERNOTREADY (bits 9..6). The low byte alone is the
         * same for EPCMDCMPLT */
        if (((uint16_t)ev & 0x03FFu) != ((DWC3_EP_BULK_IN_PHYS << 1) | (DWC3_DEPEVT_XFERNOTREADY << 6))
            || dwc3_ep_bulk_in_is_ending()) {
            if (evt_kept_n >= keep) return;
            evt_kept[evt_kept_n++] = ev;
        }
        evt_next();
        if (evt_drained < EVT_BUF_ENTRIES) evt_drained++;
    }
}

/*
 * For code that keeps the main loop busy for milliseconds. While the CPU-drawn screen streams,
 * EP 7 raises XFERNOTREADY events. (Live video did too, for about every 30 KB payload, and filled the event buffer in
 * 4..8 ms; they are off there now, see bulk_events() in dwc3.c.) They mean nothing then (uvc_stream_start() returns at once). This
 * takes them out up to the first event that does mean something. Unlike usb_hid_poll() it handles nothing,
 * so it can't start or stop a stream or answer a request under the caller, and is safe anywhere.
 */
void usb_hid_drain(void) {
    evt_drain(0u);
}

/*
 * For flash work under a request handler (saving an EDID: checksums, a sector erase, a 256-byte page).
 * usb_hid_drain() stops at the first event that means something, and here one always comes: the host
 * asks for the status stage of the request that is being handled. The EP 7 events then collect behind
 * it and the buffer overflows. So this one sets such events aside in their order for usb_hid_poll() and
 * goes on. With the list full it stops like usb_hid_drain(). Measured: one event set aside per save.
 */
void usb_hid_drain_long(void) {
    evt_drain(EVT_KEPT_MAX);
}

void usb_hid_poll(void) {
    uint8_t n;
    uint32_t ev;
    /* SDCC 8051 functions are non-reentrant: guard against nested calls from event callbacks */
    if (in_usb_poll) return;
    in_usb_poll = 1u;
    n = evt_waiting();
    for (;;) {
        if (evt_kept_pos != evt_kept_n) {
            ev = evt_kept[evt_kept_pos++];   /* older than anything still in the buffer */
        } else {
            evt_kept_pos = evt_kept_n = 0u;
            if (!n) break;
            n--;
            ev = dwc3_mem_read32((uint16_t)(DWC3_DMA_EVT_BUF + evt_pos));
            evt_next();
        }
        evt_drained = 0u;
        handle_dwc3_event(ev);
        n = (evt_drained >= n) ? 0u : (uint8_t)(n - evt_drained);   /* the handler drained these */
    }
    if (ep0_state == EP0_HELD && !ep0_hold()) ep0_handle_setup();
    /* HID_OP_RELOAD: the host has read the answer and that transfer's status stage is through */
    if (hid_reload_now && ep0_state == EP0_SETUP) {
        audio_stream_stop();
        uvc_stream_stop();
        dwc3_bus_clock(0u);                  /* the loader expects the normal clocks */
        /* Off the bus first, as on the MS2130S (above). The loader leaves the USB core as it is, so the host saw a
         * card that went silent, and once the new firmware got no address any more (error -71) until a replug */
        dwc3_leave();
#if CPU_X > 1u
        XREG(REG_CPU_CLK) = 0u;
#endif
        reload_go();
    }
    in_usb_poll = 0u;
}
#endif
