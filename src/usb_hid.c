#include "usb_hid.h"
#include "dwc3.h"
#include "ms2130_regs.h"
#include "spi_flash.h"

/*
 * Stage 0 USB 2.0/3.0 + ms213x_flash-compatible HID bootloader/handler.
 *
 * Enumerates as VID 0x345F PID 0x2130 with HID vendor interface on IF 4 so
 * stock ms213x_flash and ms2130_reg work out of the box over USB.
 */

/* --- USB Descriptors (stored in 8051 CODE flash) --- */

static const __code uint8_t desc_dev_usb2[18] = {
    18, 0x01,       /* bLength, DEVICE */
    0x00, 0x02,     /* bcdUSB 2.00 */
    0x00, 0x00, 0x00,
    64,             /* bMaxPacketSize0 = 64 */
    0x5F, 0x34,     /* idVendor  = 0x345F */
    0x30, 0x21,     /* idProduct = 0x2130 */
    0x00, 0x21,     /* bcdDevice */
    1, 2, 3,        /* iManufacturer, iProduct, iSerialNumber */
    1               /* bNumConfigurations */
};

static const __code uint8_t desc_dev_usb3[18] = {
    18, 0x01,       /* bLength, DEVICE */
    0x00, 0x03,     /* bcdUSB 3.00 */
    0x00, 0x00, 0x00,
    9,              /* bMaxPacketSize0 = 2^9 = 512 */
    0x5F, 0x34,     /* idVendor  = 0x345F */
    0x30, 0x21,     /* idProduct = 0x2130 */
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

/* Minimal 24-byte HID Vendor Feature Report Descriptor (Report ID 1, 8 bytes) */
static const __code uint8_t desc_hid_report[24] = {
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

/*
 * Configuration Descriptor (63 bytes):
 *   IF 0..3: placeholder vendor interfaces (0 endpoints) so HID sits on IF 4
 *   IF 4:    HID Vendor interface (ms213x_flash / ms2130_reg target)
 */
static const __code uint8_t desc_config[63] = {
    /* Configuration Descriptor (9 B); bMaxPower=62 (496mA @ USB3 8mA units) */
    9, 0x02, 63, 0, 5, 1, 0, 0x80, 62,
    /* IF 0..3: minimal placeholders (4 x 9 = 36 B) */
    9, 0x04, 0, 0, 0, 0xFF, 0x00, 0x00, 0,
    9, 0x04, 1, 0, 0, 0xFF, 0x00, 0x00, 0,
    9, 0x04, 2, 0, 0, 0xFF, 0x00, 0x00, 0,
    9, 0x04, 3, 0, 0, 0xFF, 0x00, 0x00, 0,
    /* IF 4: HID Interface (9 B) */
    9, 0x04, 4, 0, 0, 0x03, 0x00, 0x00, 0,
    /* HID Descriptor (9 B) */
    9, 0x21, 0x11, 0x01, 0x00, 1, 0x22, sizeof(desc_hid_report), 0
};

static const __code uint8_t desc_str0[4] = { 4, 0x03, 0x09, 0x04 };
static const __code uint8_t desc_str1[24] = {
    24, 0x03,
    'o',0,'p',0,'e',0,'n',0,'-',0,'m',0,'s',0,'2',0,'1',0,'3',0,'0',0
};
static const __code uint8_t desc_str2[32] = {
    32, 0x03,
    'M',0,'S',0,'2',0,'1',0,'3',0,'0',0,' ',0,'S',0,'t',0,'a',0,'g',0,'e',0,'0',0,' ',0,' ',0
};
static const __code uint8_t desc_str3[18] = {
    18, 0x03,
    '0',0,'0',0,'0',0,'0',0,'0',0,'0',0,'0',0,'1',0
};

/* --- HID Protocol State (ms213x_flash & ms2130_reg compatible) --- */

static __xdata uint8_t flash_page_buf[SPI_PAGE_SIZE];
static __xdata uint8_t hid_resp_buf[8];
static __xdata uint8_t hid_cmd_buf[8];
static __xdata uint32_t flash_write_addr = 0;
static __xdata uint16_t flash_write_len = 0;
static __xdata uint16_t flash_write_pos = 0;

/* --- DWC3 Event Ring & EP0 State --- */

enum {
    EP0_SETUP = 0,
    EP0_DATA_IN,
    EP0_DATA_OUT,
    EP0_STATUS2_IN_WAIT,
    EP0_STATUS3_OUT_WAIT,
    EP0_STATUS3_IN_WAIT,
    EP0_STATUS_ACTIVE
};

static __xdata uint8_t evt_pos = 0;
static __xdata uint8_t ep0_state = EP0_SETUP;
static __xdata uint8_t ep0_setup_armed = 0;
static __xdata uint8_t ep0_pending_hid_set = 0;
static __xdata uint8_t usb_is_ss = 0;
static __xdata uint8_t usb_config_val = 0;
static __xdata uint8_t setup_pkt[8];

static uint8_t read_sfr_by_addr(uint8_t addr) {
    switch (addr) {
        case 0xA0: return P2;
        case 0xB0: return P3;
        case 0xC7: return SPI_CTRL2;
        case 0xC8: return SPICON;
        case 0xCA: return SPICFG;
        default:   return 0x00;
    }
}

static void write_sfr_by_addr(uint8_t addr, uint8_t val) {
    switch (addr) {
        case 0xA0: P2 = val; break;
        case 0xB0: P3 = val; break;
        case 0xC7: SPI_CTRL2 = val; break;
        case 0xC8: SPICON = val; break;
        case 0xCA: SPICFG = val; break;
        default:   break;
    }
}

void usb_hid_handle_set_report(const __xdata uint8_t *cmd) {
    uint8_t op = cmd[0];
    uint16_t addr16;
    uint32_t addr24;
    uint16_t len;

    switch (op) {
        case 0xB5: /* Read XDATA: B5 hi lo -> resp[3] */
            addr16 = ((uint16_t)cmd[1] << 8) | cmd[2];
            hid_resp_buf[0] = 0xB5;
            hid_resp_buf[1] = cmd[1];
            hid_resp_buf[2] = cmd[2];
            hid_resp_buf[3] = xdata_read(addr16);
            break;

        case 0xB6: /* Write XDATA: B6 hi lo val */
            addr16 = ((uint16_t)cmd[1] << 8) | cmd[2];
            xdata_write(addr16, cmd[3]);
            break;

        case 0xC5: /* Read SFR: C5 sfr -> resp[2] */
            hid_resp_buf[0] = 0xC5;
            hid_resp_buf[1] = cmd[1];
            hid_resp_buf[2] = read_sfr_by_addr(cmd[1]);
            break;

        case 0xC6: /* Write SFR: C6 sfr val */
            write_sfr_by_addr(cmd[1], cmd[2]);
            break;

        case 0xF7: /* Read SPI flash */
            if (cmd[1] == 0x01) {
                addr24 = ((uint32_t)cmd[2] << 16) | ((uint32_t)cmd[3] << 8) | cmd[4];
                len = ((uint16_t)cmd[5] << 8) | cmd[6];
                if (len > SPI_PAGE_SIZE) len = SPI_PAGE_SIZE;
                spi_flash_read(addr24, flash_page_buf, len);
            } else if (cmd[1] == 0x00) {
                uint16_t off = ((uint16_t)cmd[5] << 8) | cmd[6];
                for (uint8_t i = 0; i < 8; i++) {
                    hid_resp_buf[i] = (off + i < SPI_PAGE_SIZE) ? flash_page_buf[off + i] : 0xFF;
                }
            }
            break;

        case 0xF8: /* Write SPI flash */
            if (cmd[1] == 0x01) {
                flash_write_addr = ((uint32_t)cmd[2] << 16) | ((uint32_t)cmd[3] << 8) | cmd[4];
                flash_write_len = ((uint16_t)cmd[5] << 8) | cmd[6];
                if (flash_write_len > SPI_PAGE_SIZE) flash_write_len = SPI_PAGE_SIZE;
                flash_write_pos = 0;
            } else if (cmd[1] == 0x00) {
                for (uint8_t i = 0; i < 6 && flash_write_pos < flash_write_len; i++) {
                    flash_page_buf[flash_write_pos++] = cmd[2 + i];
                }
                if (flash_write_len > 0 && flash_write_pos >= flash_write_len) {
                    spi_flash_write_page(flash_write_addr, flash_page_buf, flash_write_len);
                    flash_write_len = 0;
                }
            }
            break;

        case 0xFE: /* Chip-erase SPI flash */
            spi_flash_chip_erase();
            break;

        default:
            break;
    }
}

void usb_hid_handle_get_report(__xdata uint8_t *resp) {
    for (uint8_t i = 0; i < 8; i++) {
        resp[i] = hid_resp_buf[i];
    }
}

static void ep0_arm_setup(void) {
    ep0_state = EP0_SETUP;
    ep0_pending_hid_set = 0;
    if (!ep0_setup_armed) {
        ep0_setup_armed = 1;
        dwc3_ep0_start_trb(0, DWC3_DMA_EP0_SETUP, 8u, DWC3_TRBCTL_CONTROL_SETUP);
    }
}

static void ep0_send_code(const __code uint8_t *src, uint16_t len, uint16_t wLength) {
    if (len > wLength) len = wLength;
    if (len > DWC3_DMA_EP0_MAXLEN) len = DWC3_DMA_EP0_MAXLEN;
    /* Copy from CODE to DWC3 DMA RAM in 4-byte LE words */
    uint16_t i = 0;
    while (i < len) {
        uint32_t w = 0;
        for (uint8_t b = 0; b < 4; b++) {
            uint8_t v = (i + b < len) ? src[i + b] : 0u;
            w |= ((uint32_t)v << (b * 8u));
        }
        dwc3_mem_write32((uint16_t)(DWC3_DMA_EP0_DATA + i), w);
        i += 4;
    }
    ep0_state = EP0_DATA_IN;
    dwc3_ep0_start_trb(1, DWC3_DMA_EP0_DATA, len, DWC3_TRBCTL_CONTROL_DATA);
}

static void ep0_send_xdata(const __xdata uint8_t *src, uint16_t len, uint16_t wLength) {
    if (len > wLength) len = wLength;
    if (len > DWC3_DMA_EP0_MAXLEN) len = DWC3_DMA_EP0_MAXLEN;
    dwc3_mem_write_bytes(DWC3_DMA_EP0_DATA, src, len);
    ep0_state = EP0_DATA_IN;
    dwc3_ep0_start_trb(1, DWC3_DMA_EP0_DATA, len, DWC3_TRBCTL_CONTROL_DATA);
}

static void ep0_handle_setup(void) {
    uint8_t bmReq = setup_pkt[0];
    uint8_t bReq  = setup_pkt[1];
    uint16_t wVal = ((uint16_t)setup_pkt[3] << 8) | setup_pkt[2];
    uint16_t wLen = ((uint16_t)setup_pkt[7] << 8) | setup_pkt[6];

    /* --- Standard Device/Interface Requests --- */
    if ((bmReq & 0x60u) == 0x00u) {
        switch (bReq) {
            case 0x06: { /* GET_DESCRIPTOR */
                uint8_t dtype = (uint8_t)(wVal >> 8);
                uint8_t didx  = (uint8_t)(wVal & 0xFFu);
                if (dtype == 0x01) {
                    if (usb_is_ss) ep0_send_code(desc_dev_usb3, sizeof(desc_dev_usb3), wLen);
                    else           ep0_send_code(desc_dev_usb2, sizeof(desc_dev_usb2), wLen);
                    return;
                } else if (dtype == 0x02) {
                    ep0_send_code(desc_config, sizeof(desc_config), wLen);
                    return;
                } else if (dtype == 0x0F) { /* BOS (USB 3.0) */
                    ep0_send_code(desc_bos, sizeof(desc_bos), wLen);
                    return;
                } else if (dtype == 0x03) { /* STRING */
                    if (didx == 0)      ep0_send_code(desc_str0, sizeof(desc_str0), wLen);
                    else if (didx == 1) ep0_send_code(desc_str1, sizeof(desc_str1), wLen);
                    else if (didx == 2) ep0_send_code(desc_str2, sizeof(desc_str2), wLen);
                    else if (didx == 3) ep0_send_code(desc_str3, sizeof(desc_str3), wLen);
                    else goto stall;
                    return;
                } else if (dtype == 0x22) { /* HID Report Descriptor */
                    ep0_send_code(desc_hid_report, sizeof(desc_hid_report), wLen);
                    return;
                }
                goto stall;
            }
            case 0x05: /* SET_ADDRESS */
                dwc3_set_address((uint8_t)(wVal & 0x7Fu));
                ep0_state = EP0_STATUS2_IN_WAIT;
                return;
            case 0x09: /* SET_CONFIGURATION */
                usb_config_val = (uint8_t)(wVal & 0xFFu);
                ep0_state = EP0_STATUS2_IN_WAIT;
                return;
            case 0x08: /* GET_CONFIGURATION */
                hid_cmd_buf[0] = usb_config_val;
                ep0_send_xdata(hid_cmd_buf, 1, wLen);
                return;
            case 0x00: /* GET_STATUS */
                hid_cmd_buf[0] = 0;
                hid_cmd_buf[1] = 0;
                ep0_send_xdata(hid_cmd_buf, 2, wLen);
                return;
            case 0x01: /* CLEAR_FEATURE */
            case 0x03: /* SET_FEATURE */
            case 0x0B: /* SET_INTERFACE */
            case 0x31: /* SET_ISOCH_DELAY (USB 3.0) */
                ep0_state = EP0_STATUS2_IN_WAIT;
                return;
            case 0x30: /* SET_SEL (USB 3.0, 6-byte OUT data stage) */
                ep0_pending_hid_set = 0;
                ep0_state = EP0_DATA_OUT;
                /* DWC3 EP0-OUT DATA TRB BUFSIZ must be a multiple of EP0 MPS */
                dwc3_ep0_start_trb(0, DWC3_DMA_EP0_DATA, usb_is_ss ? 512u : 64u, DWC3_TRBCTL_CONTROL_DATA);
                return;
            default:
                goto stall;
        }
    }

    /* --- HID Class Requests (Interface 4) --- */
    if ((bmReq & 0x60u) == 0x20u) {
        if (bReq == 0x01 && (bmReq & 0x80u)) { /* HID GET_REPORT */
            usb_hid_handle_get_report(hid_cmd_buf);
            ep0_send_xdata(hid_cmd_buf, 8u, wLen);
            return;
        }
        if (bReq == 0x09 && !(bmReq & 0x80u)) { /* HID SET_REPORT */
            ep0_pending_hid_set = 1;
            ep0_state = EP0_DATA_OUT;
            /* DWC3 EP0-OUT DATA TRB BUFSIZ must be a multiple of EP0 MPS */
            dwc3_ep0_start_trb(0, DWC3_DMA_EP0_DATA, usb_is_ss ? 512u : 64u, DWC3_TRBCTL_CONTROL_DATA);
            return;
        }
        if (bReq == 0x0A || bReq == 0x0B) { /* SET_IDLE / SET_PROTOCOL */
            ep0_state = EP0_STATUS2_IN_WAIT;
            return;
        }
    }

stall:
    dwc3_ep0_stall();
    ep0_arm_setup();
}

static void handle_dwc3_event(uint32_t ev) {
    if (ev & 1uL) {
        /* Device Event */
        uint8_t ev_type = (uint8_t)((ev >> 8) & 0x0Fu);
        if (ev_type == 1u) { /* USBRST */
            dwc3_set_address(0u);
            usb_config_val = 0u;
            ep0_arm_setup();
        } else if (ev_type == 2u) { /* CONNECTDONE */
            uint8_t speed = (uint8_t)(dwc3_reg_read(DWC3_DSTS) & 0x07u);
            uint16_t mps = (speed == 4u) ? 512u : 64u;
            usb_is_ss = (speed == 4u) ? 1u : 0u;
            dwc3_ep0_cfg(0, mps, 1);
            dwc3_ep0_cfg(1, mps, 1);
            ep0_arm_setup();
        }
    } else {
        /* Endpoint Event */
        uint8_t ep = (uint8_t)((ev >> 1) & 0x1Fu);
        uint8_t ev_type = (uint8_t)((ev >> 6) & 0x0Fu);
        uint8_t ev_status = (uint8_t)((ev >> 12) & 0x0Fu);

        if (ep > 1u) return;

        if (ev_type == 1u) { /* XFERCOMPLETE */
            if (ep0_state == EP0_SETUP && ep == 0u) {
                ep0_setup_armed = 0;
                dwc3_mem_read_bytes(DWC3_DMA_EP0_SETUP, setup_pkt, 8u);
                ep0_handle_setup();
            } else if (ep0_state == EP0_DATA_IN && ep == 1u) {
                ep0_state = EP0_STATUS3_OUT_WAIT;
            } else if (ep0_state == EP0_DATA_OUT && ep == 0u) {
                if (ep0_pending_hid_set) {
                    dwc3_mem_read_bytes(DWC3_DMA_EP0_DATA, hid_cmd_buf, 8u);
                    usb_hid_handle_set_report(hid_cmd_buf);
                    ep0_pending_hid_set = 0;
                }
                ep0_state = EP0_STATUS3_IN_WAIT;
            } else if (ep0_state == EP0_STATUS_ACTIVE) {
                ep0_arm_setup();
            }
        } else if (ev_type == 3u) { /* XFERNOTREADY */
            if (ev_status == 2u) { /* Control Status stage requested */
                if (ep0_state == EP0_STATUS2_IN_WAIT && ep == 1u) {
                    ep0_state = EP0_STATUS_ACTIVE;
                    dwc3_ep0_start_trb(1, DWC3_DMA_EP0_DATA, 0u, DWC3_TRBCTL_CONTROL_STATUS2);
                } else if (ep0_state == EP0_STATUS3_OUT_WAIT && ep == 0u) {
                    ep0_state = EP0_STATUS_ACTIVE;
                    dwc3_ep0_start_trb(0, DWC3_DMA_EP0_DATA, 0u, DWC3_TRBCTL_CONTROL_STATUS3);
                } else if (ep0_state == EP0_STATUS3_IN_WAIT && ep == 1u) {
                    ep0_state = EP0_STATUS_ACTIVE;
                    dwc3_ep0_start_trb(1, DWC3_DMA_EP0_DATA, 0u, DWC3_TRBCTL_CONTROL_STATUS3);
                }
            }
        }
    }
}

void usb_hid_init(void) {
    evt_pos = 0;
    ep0_state = EP0_SETUP;
    ep0_setup_armed = 1; /* dwc3_core_init() arms initial SETUP TRB */
    ep0_pending_hid_set = 0;
    usb_is_ss = 0;
    usb_config_val = 0;
    dwc3_core_init();
}

void usb_hid_poll(void) {
    uint32_t cnt = dwc3_reg_read(DWC3_GEVNTCOUNT0) & 0xFFFCuL;
    while (cnt >= 4uL) {
        uint32_t ev = dwc3_mem_read32((uint16_t)(DWC3_DMA_EVT_BUF + evt_pos));
        evt_pos = (uint8_t)((evt_pos + 4u) & 0xFCu);
        dwc3_reg_write(DWC3_GEVNTCOUNT0, 4uL);
        handle_dwc3_event(ev);
        cnt -= 4uL;
    }
}
