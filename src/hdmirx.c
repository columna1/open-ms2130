/* SPDX-License-Identifier: MIT */
#include "hdmirx.h"
#include "ms2130_regs.h"
#include "hw.h"
#include "video.h"
#include "audio.h"
#include "uvc.h"
#include "usb_hid.h"
#include "dwc3.h"
#ifdef BOARD_MS2130S
#include "flash_update.h"
#include "restart.h"
#endif
#ifdef HAS_HDMI_OUT
#include "hdmitx.h"
#endif
#ifdef HAS_CODEC
#include "codec.h"
#endif

/*
 * Clean open-source 256-byte EDID 1.3 + CEA-861 Extension:
 *   - Preferred DTD: 1920x1080 @ 60 Hz (148.50 MHz)
 *   - Second DTD:    2560x1440 @ 60 Hz CVT-RB (241.50 MHz)
 *   - Extension DTDs: 1280x720 @ 120 Hz (148.50 MHz), 3840x2160 @ 30 Hz (297.00 MHz),
 *                     2560x1440 @ 30 Hz CVT-RB (120.75 MHz)
 *   - Standard/Est:  720x400 @ 70 Hz (VGA text), 640x480, 800x600, 1024x768, 1280x720, 1280x800, 1280x1024, 1440x900, 1600x900
 *   - CEA-861 VICs:  16* (1080p60), 4 (720p60), 47 (720p120), 31 (1080p50), 19 (720p50),
 *                    34 (1080p30), 32 (1080p24), 2/3 (480p60), 17 (576p50), 1 (640x480p60),
 *                    95/94/93 (4K30/25/24, the CTA equivalents of the HDMI VICs)
 *   - VCDB:          QS = 1 (RGB quantization range selectable) so sources state the range in
 *                    the AVI InfoFrame Q bits instead of leaving them at "default"; CE + IT underscan
 *   - Audio:         2ch LPCM 32 / 44.1 / 48 kHz 16-bit
 *   - HDMI 1.4 VSDB: IEEE OUI 00-0C-03, Max TMDS 300 MHz, HDMI VIC 1/2/3 (4K30/25/24)
 */
static const __code uint8_t open_ms2130_edid[] = {
    /* --- Block 0: EDID 1.3 (128 bytes) --- */
    0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, /* Header */
    0x3D, 0xB3, 0x30, 0x21,                         /* Mfg PNP ID "OMS" (unregistered), Prod 0x2130 */
    0x01, 0x00, 0x00, 0x00,                         /* Serial 1 */
    0x01, 0x24,                                     /* Week 1, Year 2026 */
    0x01, 0x03,                                     /* EDID 1.3 */
    0x80, 0x3C, 0x22, 0x78, 0x0E,                   /* Digital, 60x34 cm, gamma 2.2, sRGB default */
    0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54, /* sRGB chromaticity */
    0xA1, 0x08, 0x00,                               /* 720x400 @ 70 Hz, 640x480/800x600/1024x768 @ 60 Hz */
    0xD1, 0xC0, 0x81, 0xC0, 0x81, 0x00, 0xA9, 0xC0, /* Standard: 1920x1080, 1280x720, 1280x800, 1600x900 @ 60 */
    0x95, 0x00, 0x81, 0x80,                         /* Standard: 1440x900, 1280x1024 @ 60 */
#ifdef BOARD_MS2130S
    0x81, 0x40, 0xD1, 0x00,                         /* Standard: 1280x960, 1920x1200 @ 60 */
#else
    0x01, 0x01, 0x01, 0x01,
#endif
    /* DTD #1: 1920x1080 @ 60 Hz (148.50 MHz, 2200x1125) */
    0x02, 0x3A, 0x80, 0x18, 0x71, 0x38, 0x2D, 0x40,
    0x58, 0x2C, 0x45, 0x00, 0x58, 0x54, 0x21, 0x00, 0x00, 0x1E,
    /* DTD #2: 2560x1440 @ 60 Hz CVT-RB (241.50 MHz, 2720x1481) */
    0x56, 0x5E, 0x00, 0xA0, 0xA0, 0xA0, 0x29, 0x50,
    0x30, 0x20, 0x35, 0x00, 0x58, 0x54, 0x21, 0x00, 0x00, 0x1A,
    /* Monitor Name Descriptor: "open-ms2130" */
    0x00, 0x00, 0x00, 0xFC, 0x00, 'o','p','e','n','-','m','s','2','1','3','0', 0x0A, 0x20,
    /* Monitor Range Limits: 24-120 Hz V, 15-135 kHz H, 300 MHz max */
    0x00, 0x00, 0x00, 0xFD, 0x00, 0x18, 0x78, 0x0F, 0x87, 0x1E, 0x00, 0x0A, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20,
    0x01, /* 1 Extension block */
    0x00, /* Checksum placeholder (computed on upload) */

#ifdef BOARD_MS2130S
    /* --- Block 1: CEA-861 Extension: every video timing of the stock EDID, and this firmware's --- */
    0x02, 0x03, 0x3D, 0xF1, /* CEA rev 3, DTD offset 61, underscan, YCbCr444/422 + Basic Audio */
    /* Video Data Block (25 bytes: VIC 16*, 4, 63 (1080p120), 47, 31, 19, 34, 33, 32, 62, 61, 60, 5 and 20
     * (1080i), 2, 3, 17, 1, 95, 94, 93, 100 and 98 (4096x2160 at 30 and 24),
     * 90 (2560x1080)) */
    0x58, 0x90, 0x04, 0x3F, 0x2F, 0x1F, 0x13, 0x22, 0x21, 0x20, 0x3E, 0x3D, 0x3C, 0x05, 0x14,
    0x02, 0x03, 0x11, 0x01, 0x5F, 0x5E, 0x5D, 0x64, 0x62, 0x5A,
    /* Video Capability Data Block (3 bytes: QS = 1, CE + IT always underscanned) */
    0xE2, 0x00, 0x4A,
    /* Audio Data Block (4 bytes: 2ch LPCM 32/44.1/48 kHz 16-bit) */
    0x23, 0x09, 0x07, 0x01,
    /* Speaker Allocation (4 bytes: FL/FR) */
    0x83, 0x01, 0x00, 0x00,
    /* HDMI 1.4 VSDB (15 bytes: PA 1.0.0.0, Max TMDS = 300 MHz, HDMI VIC 1 to 4: 4K30/25/24, 4096x2160p24) */
    0x6E, 0x03, 0x0C, 0x00, 0x10, 0x00, 0x00, 0x3C, 0x20, 0x00, 0x80, 0x01, 0x02, 0x03, 0x04,
    /* YCbCr 4:2:0 Video Data Block (6 bytes: 3840x2160 and 4096x2160 at 60 and 50, 297 MHz TMDS) */
    0xE5, 0x0E, 0x61, 0x60, 0x66, 0x65,
    /* DTD #3: 3840x2160 @ 30 Hz (297.00 MHz, 4400x2250) */
    0x04, 0x74, 0x00, 0x30, 0xF2, 0x70, 0x5A, 0x80,
    0xB0, 0x58, 0x8A, 0x00, 0x58, 0x54, 0x21, 0x00, 0x00, 0x1E,
    /* DTD #4: 2560x1440 @ 50 Hz (256.25 MHz, 3456x1484, as stock) */
    0x19, 0x64, 0x00, 0x80, 0xA3, 0xA0, 0x2C, 0x50,
    0xB0, 0x10, 0x35, 0x10, 0x58, 0x54, 0x21, 0x00, 0x00, 0x18,
    /* DTD #5: 2560x1440 @ 30 Hz CVT-RB (120.75 MHz, 2720x1481: DTD #2 at half the clock) */
    0x2B, 0x2F, 0x00, 0xA0, 0xA0, 0xA0, 0x29, 0x50,
    0x30, 0x20, 0x35, 0x00, 0x58, 0x54, 0x21, 0x00, 0x00, 0x1A,
    /* Not stored: padding to 127 bytes (12 bytes of 0) + checksum. hdmirx_load_edid() supplies both. */
#else
    /* --- Block 1: CEA-861 Extension (128 bytes) --- */
    0x02, 0x03, 0x2C, 0xF1, /* CEA rev 3, DTD offset 44 (0x2C), underscan, YCbCr444/422 + Basic Audio */
    /* Video Data Block (15 bytes: VIC 16*, 4, 47, 31, 19, 34, 32, 2, 3, 17, 1, 95, 94, 93) */
    0x4E, 0x90, 0x04, 0x2F, 0x1F, 0x13, 0x22, 0x20, 0x02, 0x03, 0x11, 0x01, 0x5F, 0x5E, 0x5D,
    /* Video Capability Data Block (3 bytes: QS = 1, CE + IT always underscanned) */
    0xE2, 0x00, 0x4A,
    /* Audio Data Block (4 bytes: 2ch LPCM 32/44.1/48 kHz 16-bit) */
    0x23, 0x09, 0x07, 0x01,
    /* Speaker Allocation (4 bytes: FL/FR) */
    0x83, 0x01, 0x00, 0x00,
    /* HDMI 1.4 VSDB (14 bytes: OUI 00-0C-03, PA 1.0.0.0, Max TMDS = 300 MHz, 4K30/25/24) */
    0x6D, 0x03, 0x0C, 0x00, 0x10, 0x00, 0x00, 0x3C, 0x20, 0x00, 0x60, 0x01, 0x02, 0x03,
    /* DTD #3: 1280x720 @ 120 Hz (148.50 MHz, 1650x750) */
    0x02, 0x3A, 0x00, 0x72, 0x51, 0xD0, 0x1E, 0x20,
    0x6E, 0x28, 0x55, 0x00, 0x58, 0x54, 0x21, 0x00, 0x00, 0x1E,
    /* DTD #4: 3840x2160 @ 30 Hz (297.00 MHz, 4400x2250) */
    0x04, 0x74, 0x00, 0x30, 0xF2, 0x70, 0x5A, 0x80,
    0xB0, 0x58, 0x8A, 0x00, 0x58, 0x54, 0x21, 0x00, 0x00, 0x1E,
    /* DTD #5: 2560x1440 @ 30 Hz CVT-RB (120.75 MHz, 2720x1481: DTD #2 at half the clock) */
    0x2B, 0x2F, 0x00, 0xA0, 0xA0, 0xA0, 0x29, 0x50,
    0x30, 0x20, 0x35, 0x00, 0x58, 0x54, 0x21, 0x00, 0x00, 0x1A,
    /* Not stored: padding to 127 bytes (29 bytes of 0) + checksum. hdmirx_load_edid() supplies both. */
#endif
};

void dwc_hdmi_write32(uint16_t addr, uint32_t val) {
    XREG32(addr) = val;     /* the last (high) byte writes the word */
}

uint32_t dwc_hdmi_read32(uint16_t addr) {
    return XREG32(addr);    /* the first (low) byte latches the word */
}

void dwc_hdmi_mod32(uint16_t addr, uint32_t mask, uint32_t val) {
    uint32_t r = dwc_hdmi_read32(addr);
    r = (r & ~mask) | (val & mask);
    dwc_hdmi_write32(addr, r);
}

/* A step is ~4 ms (as the HDMI PHY sequences were tuned with). With one poll per step the event buffer
 * overflowed during a PHY relock, see usb_hid_drain() */
void delay_ms_approx(uint8_t ms) {
    uint8_t k;
    uint16_t i;
    usb_hid_poll();
    while (ms--) {
        for (k = 4u; k; k--) {
            i = 2000u;
#if CPU_X > 1u
            /* Before every loop, because the USB poll can start the first stream, which changes the clock. Not in
             * the loop: every pass would take several times as long */
            if (cpu_x != 1u) i = 2000u * CPU_X;
#endif
            do {
                __asm nop __endasm;
            } while (--i);
            usb_hid_poll();
        }
    }
}

/* HPD policy (see hdmirx.h). Not reset by hdmirx_init(): settings_apply() sets it first. */
__xdata uint8_t hdmi_dbg_hpd_policy;  /* HDMI_HPD_ALWAYS / HDMI_HPD_ON_STREAM */
__xdata uint8_t hdmi_dbg_hpd_level;   /* HPD as driven now (1 = high) */
__xdata uint8_t hdmi_dbg_hpd_idle;    /* polls since the last UVC/UAC stream (on-stream policy) */
__xdata uint8_t hdmi_dbg_hpd_raises;  /* policy-driven HPD rises since boot */

void hdmirx_set_hpd(uint8_t high) {
    hdmi_dbg_hpd_level = high ? 1u : 0u;
    if (high) {
        XREG(0xF063) |= 0x08;
        dwc_hdmi_mod32(HDMI_SETUP_CTRL, 0x00000001uL, 0x00000001uL);
    } else {
        XREG(0xF063) &= (uint8_t)~0x08;
        dwc_hdmi_mod32(HDMI_SETUP_CTRL, 0x00000001uL, 0x00000000uL);
    }
}

/*
 * Write a 256-byte EDID (src, or the built-in one if NULL) to the DDC EDID RAM
 * 0xF900..0xF9FF, recomputing both block checksums. The RAM reads back 0xFF and ignores
 * writes unless EDID_RAM_CPU hands it to the CPU; while that bit is set the DDC slave
 * can't serve it, so callers hold HPD low around it.
 */
static void hdmirx_load_edid(const __xdata uint8_t *src) {
    uint8_t i = 0u, sum = 0u, b;

    XREG(REG_EDID_RAM_CTRL) |= EDID_RAM_CPU;
    do {
        if (src) b = src[i];
        else     b = (i < sizeof(open_ms2130_edid)) ? open_ms2130_edid[i] : 0u;
        if ((i & 0x7Fu) == 0x7Fu) b = (uint8_t)(0u - sum); /* last byte of a block: its checksum */
        XREG(REG_EDID_RAM_BASE + i) = b;
        sum += b;                                          /* 0 again after the checksum */
    } while (++i);
    XREG(REG_EDID_RAM_CTRL) &= (uint8_t)~EDID_RAM_CPU;
}

/* Polls (~100 ms each) that HPD stays low after a live EDID change. HDMI needs >= 100 ms
 * for the source to see an unplug; longer covers slow sources. */
#define EDID_HPD_LOW_POLLS 6u

/* Debug state for ms2130_reg vidstat (see docs/DEVELOPMENT.md) */
__xdata uint8_t hdmi_dbg_hpd_hold;    /* polls left before HPD goes high again (0 = idle) */
__xdata uint8_t hdmi_dbg_edid_loads;  /* live EDID reloads since boot */

void hdmirx_set_edid(const __xdata uint8_t *src) {
    hdmirx_set_hpd(0u);
    hdmirx_load_edid(src);
    hdmi_dbg_edid_loads++;
    hdmi_dbg_hpd_hold = EDID_HPD_LOW_POLLS; /* hdmirx_poll() raises HPD again */
}

/* HPD should be high: always, or (on-stream policy) while a UVC or UAC stream is open */
static uint8_t hdmirx_hpd_wanted(void) {
#ifdef HAS_HDMI_OUT
    if (hdmitx_has_monitor()) return 1u; /* loop-through needs the source without a stream too */
#endif
    return (hdmi_dbg_hpd_policy != HDMI_HPD_ON_STREAM || uvc_is_streaming() || audio_is_streaming())
           ? 1u : 0u;
}

void hdmirx_set_hpd_policy(uint8_t policy) {
    hdmi_dbg_hpd_policy = policy ? HDMI_HPD_ON_STREAM : HDMI_HPD_ALWAYS;
    hdmi_dbg_hpd_idle = 0u; /* a switch to on-stream while idle drops HPD after the full delay */
}

uint8_t hdmirx_get_hpd_policy(void) {
    return hdmi_dbg_hpd_policy;
}

uint8_t hdmirx_get_hpd_level(void) {
    return hdmi_dbg_hpd_level;
}

/* Polls (~100 ms each) with no stream before the on-stream policy drops HPD. Stock waits
 * ~3 s too; it keeps HPD up across the stop/start of a format or resolution switch, so the
 * source doesn't re-modeset (~1 s) on every switch. */
#define HPD_IDLE_DROP_POLLS 30u

/* Run from hdmirx_poll(): ends the live-EDID HPD pulse and applies the HPD policy */
static void hdmirx_hpd_poll(void) {
    if (hdmi_dbg_hpd_hold) {
        /* End of the HPD low pulse after a live EDID change: the source re-reads the EDID.
         * Under the on-stream policy with no stream open HPD just stays low. */
        if (--hdmi_dbg_hpd_hold == 0u && hdmirx_hpd_wanted()) hdmirx_set_hpd(1u);
        hdmi_dbg_hpd_idle = 0u;
    } else if (hdmirx_hpd_wanted()) {
        hdmi_dbg_hpd_idle = 0u;
        if (!hdmi_dbg_hpd_level) {
            hdmirx_set_hpd(1u);
            hdmi_dbg_hpd_raises++;
        }
    } else if (hdmi_dbg_hpd_level && ++hdmi_dbg_hpd_idle >= HPD_IDLE_DROP_POLLS) {
        /* The source drops TMDS; hdmirx_poll() then unlocks after its usual debounce */
        hdmi_dbg_hpd_idle = 0u;
        hdmirx_set_hpd(0u);
    }
}

void hdmirx_read_edid(uint8_t off, __xdata uint8_t *dst, uint8_t n) {
    XREG(REG_EDID_RAM_CTRL) |= EDID_RAM_CPU;
    while (n--) *dst++ = XREG(REG_EDID_RAM_BASE + off++);
    XREG(REG_EDID_RAM_CTRL) &= (uint8_t)~EDID_RAM_CPU;
}

uint8_t hdmirx_hpd_pending(void) {
    return hdmi_dbg_hpd_hold;
}

/* Configure HDMI RX TMDS PHY/PLL wrapper (0xFC00..0xFC3B) */
static const __code regop_t phy_init_table[] = {
    REG_WR (0xFC22, 0x00),
    REG_WR (0xFC23, 0x03),
    REG_WR (0xFC21, 0x0A),
    REG_CLR(0xFC3B, 0x01),
    REG_SET(0xF061, 0x04),
    REG_SET(0xF063, 0x02),
    REG_SET(0xF061, 0x08),
    REG_MOD(0xF061, 0x03, 0x01),
    REG_END
};

#ifdef BOARD_MS2130S
/* 1 once a PHY transaction has failed or timed out since the last (re)initialization */
__xdata uint8_t hdmi_dbg_phy_err;

/* Completion is ISTS bits 30:28 (1 = done), cleared through ICLR. Bounded: a dead PHY must
 * not keep the CPU away from USB, so later transactions are skipped after a failure. */
static uint8_t dwc_phy_i2c_op(uint8_t op) {
    uint16_t polls;
    uint8_t st = 0u;
    if (hdmi_dbg_phy_err) return 0u;
    dwc_hdmi_write32(HDMI_PHY_I2C_OP, (uint32_t)op);
    for (polls = 0u; polls < 2000u && st == 0u; polls++)
        st = (uint8_t)(dwc_hdmi_read32(HDMI_ISTS) >> 28) & 7u;
    dwc_hdmi_write32(HDMI_ICLR, (uint32_t)HDMI_ISTS3_I2CMP << 24);
    if (st != 1u) hdmi_dbg_phy_err = 1u;
    return st == 1u;
}

static uint16_t dwc_phy_i2c_read(uint8_t reg) {
    dwc_hdmi_write32(HDMI_PHY_I2C_ADDR, (uint32_t)reg);
    if (!dwc_phy_i2c_op(2u)) return 0u;
    return (uint16_t)dwc_hdmi_read32(HDMI_PHY_I2C_DATAO);
}

static void dwc_phy_i2c_write(uint8_t reg, uint16_t val) {
    dwc_hdmi_write32(HDMI_PHY_I2C_ADDR, (uint32_t)reg);
    dwc_hdmi_write32(HDMI_PHY_I2C_DATAI, (uint32_t)val);
    dwc_phy_i2c_op(1u);
}

static void dwc_phy_i2c_mod(uint8_t reg, uint16_t mask, uint16_t val) {
    uint16_t cur = dwc_phy_i2c_read(reg);
    dwc_phy_i2c_write(reg, (uint16_t)((cur & (uint16_t)~mask) | (val & mask)));
}
#else
/* Write a PHY register and wait until the transfer is over, as stock does (~1 ms; the limit is
 * several times that). A fixed wait that was a little too short lost or mixed up writes that
 * followed each other directly (issue #48). */
#define PHY_I2C_POLLS 8192u

static void dwc_phy_i2c_write(uint8_t reg, uint16_t val) {
    uint16_t n = PHY_I2C_POLLS;

    dwc_hdmi_write32(HDMI_PHY_I2C_ADDR, (uint32_t)reg);
    dwc_hdmi_write32(HDMI_PHY_I2C_DATAI, (uint32_t)val);
    dwc_hdmi_write32(HDMI_ICLR, (uint32_t)HDMI_ISTS3_I2CMP << 24);
    dwc_hdmi_write32(HDMI_PHY_I2C_OP, 0x00000001uL); /* WR_OPERATION */
    do {
        (void)XREG(HDMI_ISTS);               /* byte 0 latches the word */
    } while (!(XREG(HDMI_ISTS + 3u) & HDMI_ISTS3_I2CMP) && --n);
    usb_hid_drain();                         /* up to nine writes in a row */
}

#endif

#ifndef BOARD_MS2130S
static void dwc_phy_i2c_write_rst(uint8_t reg, uint16_t val) {
    dwc_hdmi_write32(HDMI_PHY_I2C_CTRL, 0x00000042uL);
    delay_ms_approx(1u);
    dwc_phy_i2c_write(reg, val);
    dwc_hdmi_write32(HDMI_PHY_I2C_CTRL, 0x00000040uL);
}

static uint8_t hdmirx_clk_band(uint16_t clk_rate) {
    /* TMDS PLL VCO post-divider bands: < 50 MHz (0), 50..100 MHz (1), >= 100 MHz (2) */
    if (clk_rate < 8533u)  return 0u;
    if (clk_rate < 17067u) return 1u;
    return 2u;
}

/* Synopsys Gen3 PHY MPLL + CH0/1/2 CDR & EQ init. Also the only known way to un-wedge the
 * RX audio FIFO once it is wedged (see audio_poll_rate()). */
static void hdmirx_phy_cdr_init(void) {
    dwc_phy_i2c_write_rst(0x08u, 0x0020u);
    dwc_phy_i2c_write_rst(0x31u, 0x001Fu);
    dwc_phy_i2c_write_rst(0x51u, 0x001Fu);
    dwc_phy_i2c_write_rst(0x71u, 0x001Fu);
    delay_ms_approx(20u);
}

/* Pulse the DMI (video output) soft reset: bit 15 */
static void hdmirx_dmi_reset(void) {
    dwc_hdmi_write32(HDMI_DMI_DISABLE_IF, HDMI_DMI_RESET);
    delay_ms_approx(2u);
    dwc_hdmi_write32(HDMI_DMI_DISABLE_IF, HDMI_DMI_RUN);
}
#endif

static __bit hdmi_locked;
static __xdata uint8_t  hdmi_dc = 0xFFu;      /* PHY colour depth programmed (0 = 8 .. 3 = 16-bit), 0xFF = none */
static __xdata uint8_t  hdmi_dc_polls;    /* consecutive polls with a different deep-colour mode */
static __xdata uint16_t hdmi_lock_clk;    /* CKM TMDS rate the PHY was last locked at */
static __xdata uint8_t  hdmi_clk_polls;   /* consecutive polls with the rate > 1/16 away from it */
#ifndef BOARD_MS2130S
static __xdata uint8_t  hdmi_settle_polls; /* > 0: polls until the follow-up relock (see hdmirx_poll) */
#endif
#define HDMI_SETTLE_POLLS 25u                 /* ~2.5 s */
static __xdata uint8_t  hdmi_stable_cnt;
static __xdata uint8_t  hdmi_unlock_cnt;
static __xdata uint16_t hdmi_poll_div;
/* The 10 Hz poll comes after that much USB time (125 us units), or after that many passes: longer even with the
 * shortest ones */
#ifdef BOARD_MS2130S
#define HDMI_POLL_UFRAMES 800u                /* and 8 passes for its parts */
#define HDMI_POLL_PASSES 4000u
#else
#define HDMI_POLL_UFRAMES 832u
#define HDMI_POLL_PASSES (8000u * CPU_X)
#endif
static __xdata uint16_t hdmi_poll_uf;     /* DSTS.SOFFN at the last poll */
static __xdata uint16_t hdmi_last_w;
static __xdata uint16_t hdmi_last_h;
static __xdata uint16_t hdmi_raw_w;       /* hdmi_last_w as the register had it: TMDS clocks */
#ifndef BOARD_MS2130S
#define HDMI_ILACE_POLLS 5u               /* ~0.5 s */
static __xdata uint8_t hdmi_ilace;        /* the last answer of hdmirx_is_interlaced(), the scaler is set up for it */
static __xdata uint8_t hdmi_ilace_polls;  /* polls in a row that found another one */
#endif
static __xdata uint8_t  hdmi_last_cs;
static __xdata uint8_t  hdmi_last_full;
#ifndef BOARD_MS2130S
static __xdata uint8_t  hdmi_last_band;
static __xdata uint32_t hdmi_frame_ticks;
static __xdata uint32_t hdmi_cand_ticks;
static __xdata uint8_t  hdmi_ticks_stable;
#endif
static __xdata uint8_t  hdmi_has_5v;      /* telemetry: last polled +5V detect */
static __xdata uint8_t  hdmi_clk_stable;  /* telemetry: last polled CKM stable bit */
static __xdata uint16_t hdmi_clk_rate;    /* telemetry: last polled CKM TMDS rate (raw) */
#ifndef BOARD_MS2130S
__xdata uint8_t hdmi_dbg_bad_size;        /* consecutive locked polls with an unsupported size */
#define HDMI_BAD_SIZE_POLLS 5u                /* ~0.5 s: longer than a source's mode-switch blanking */

/* Link watchdog: see hdmirx_link_stalled() */
#define HDMI_AVI_POLLS 10u                    /* ~1 s without an AVI InfoFrame */
#define HDMI_AVI_TRIES 3u
__xdata uint8_t hdmi_avi_seen;
__xdata uint8_t hdmi_dbg_stalls;
static __xdata uint8_t  hdmi_avi_ok;      /* the source has sent AVI InfoFrames since the lock */
static __xdata uint8_t  hdmi_avi_polls;   /* polls without one */
static __xdata uint8_t  hdmi_avi_tries;   /* relocks since the last one */
#define HDMI_DVI_POLLS 3u
#else
/* The bit is steady on the S. Two polls, as many as a lock takes: the first picture has the right colours */
#define HDMI_DVI_POLLS 2u
#endif
static __xdata uint8_t  hdmi_dvi_polls;   /* polls without one in which the receiver saw DVI; HDMI_DVI_POLLS = a DVI source */

/* Clock but no frames: see hdmirx_watch_frames() */
#define HDMI_DEAD_POLLS 40u                   /* ~4 s without a sign of a frame */
#define HDMI_LIVE_MOVES 3u
#ifndef BOARD_MS2130S
__xdata uint8_t hdmi_dbg_no_frames;       /* 1 = locked to a clock that brings no frames (OUT OF RANGE) */
static __xdata uint8_t  hdmi_dead_polls;
static __xdata uint8_t  hdmi_moves;
static __xdata uint32_t hdmi_md_last[3];
#endif

uint32_t hdmirx_get_frame_ticks_now(void) {
    uint32_t t = dwc_hdmi_read32(HDMI_MD_FRAME_TICKS);
    if (t < HDMI_FRAME_TICKS_MIN || t > HDMI_FRAME_TICKS_MAX) {
        return 0uL;
    }
    return t;
}

#ifndef BOARD_MS2130S
#define WATCH_TRIES 3u
static __xdata uint8_t hdmi_watch_left;   /* see hdmirx_watch() */
#endif
/* New input mode: the size is read again. Forget the old frame period, so an unmeasurable new one (outside 20..240 Hz)
 * reads as unknown instead of keeping the previous mode's rate */
static void hdmirx_forget_mode(void) {
    hdmi_last_w = 0u;
    hdmi_last_h = 0u;
    hdmi_raw_w = 0u;
#ifndef BOARD_MS2130S
    hdmi_watch_left = WATCH_TRIES;
    hdmi_frame_ticks = 0uL;
    hdmi_cand_ticks = 0uL;
    hdmi_ticks_stable = 0u;
#endif
}

#ifndef BOARD_MS2130S
/* A frame period counts from the second poll on, or at once after a lock (first = 1, hdmirx_forget_mode() has run) */
static void hdmirx_poll_framerate(uint8_t first) {
    uint32_t t = hdmirx_get_frame_ticks_now();
    if (t == 0uL) return;

    if (u32_abs_diff(t, hdmi_cand_ticks) <= 24uL) {
        hdmi_ticks_stable = 2u;
    } else {
        hdmi_cand_ticks = t;
        hdmi_ticks_stable = first ? 2u : 1u;
    }
    if (hdmi_ticks_stable >= 2u && u32_abs_diff(t, hdmi_frame_ticks) >= 24uL) {
        hdmi_frame_ticks = t;
        video_update_framerate();
        uvc_on_input_changed();
    }
}
#endif

/*
 * AVI InfoFrame (0xE3A4 = PB1..PB4): colour space Y1:Y0 (PB1 bits 6:5), RGB quantization
 * Q1:Q0 (PB3 bits 3:2) and VIC (PB4). Sets hdmi_dbg_avi_* and returns the colour space.
 */
__xdata uint8_t hdmi_dbg_avi_q;    /* raw AVI Q1:Q0 (0 default, 1 limited, 2 full; 0xFF = DVI, no AVI) */
__xdata uint8_t hdmi_dbg_avi_vic;  /* AVI VIC (0 = IT / PC timing) */

uint8_t hdmirx_is_dvi(void) {
    /* The InfoFrame registers still hold the last HDMI source's, or nothing yet */
    return (hdmi_dvi_polls >= HDMI_DVI_POLLS || !(XREG(HDMI_PDEC_AVI_HB) & 0x7Fu)) ? 1u : 0u;
}

static uint8_t hdmirx_read_avi(void) {
    uint32_t pb;
    /* DVI sources transmit no AVI InfoFrames -> RGB (full range, PC convention) */
    if (hdmirx_is_dvi()) {
        hdmi_dbg_avi_q = 0xFFu;
        hdmi_dbg_avi_vic = 0u;
        return HDMI_CS_RGB;
    }
    pb = dwc_hdmi_read32(HDMI_PDEC_AVI_PB);
    hdmi_dbg_avi_q = ((uint8_t)(pb >> 16) >> 2) & 0x03u;
    hdmi_dbg_avi_vic = (uint8_t)(pb >> 24) & 0x7Fu;
    return ((uint8_t)pb >> 5) & 0x03u;
}

/*
 * RGB quantization range of the input (CTA-861): an explicit Q wins; with Q = 0 (default,
 * what sources send unless the EDID sets QS) CE timings (any VIC except 1 = 640x480) are
 * limited range and IT timings (VIC 0, DVI) are full range.
 */
static uint8_t hdmirx_rgb_full_range(void) {
    if (hdmi_dbg_avi_q == 0xFFu) return 1u;
    if (hdmi_dbg_avi_q == 1u) return 0u;
    if (hdmi_dbg_avi_q == 2u) return 1u;
    return (hdmi_dbg_avi_vic > 1u) ? 0u : 1u;
}

static void hdmirx_update_colorspace(uint8_t force) {
    uint8_t cs = hdmirx_read_avi();
    uint8_t full = (cs == HDMI_CS_RGB) ? hdmirx_rgb_full_range() : 0u;
    if (force || cs != hdmi_last_cs || full != hdmi_last_full) {
        hdmi_last_cs = cs;
        hdmi_last_full = full;
        video_set_input_colorspace(cs, full);
    }
}

/* Set-up of the controller: the bits in mask of each 32-bit register get the value */
typedef struct { uint16_t reg; uint32_t mask, val; } rx_op_t;
static const __code rx_op_t rx_init_table[] = {
    { HDMI_MODE_RECOVER,   0xFFFFFFFFuL,       0x0112FFF0uL },
    { HDMI_CKM_EVLTM,      0xFFFFFFFFuL,       0xFFFF0800uL },
#ifdef BOARD_MS2130S
    { HDMI_SYNC_CTRL,      0xFFFFFFFFuL,       0x30150020uL },
    { HDMI_ERROR_PROTECT,  0xFFFFFFFFuL,       0x00003F18uL },
#else
    { HDMI_SYNC_CTRL,      0xFFFFFFFFuL,       0x30110000uL },
#endif
    { HDMI_VM_CFG_CH2,     0xFF000000uL,       0x11000000uL },
    { HDMI_PDEC_CTRL,      0xFFFFFFFFuL,       0x0000223AuL },
    { HDMI_PDEC_ASP_CTRL,  0xFFFFFFFFuL,       0x00000A92uL },
#ifdef BOARD_MS2130S
    { HDMI_AUD_FIFO_CTRL,  0x00020000uL,       0x00020000uL },
#endif
    { HDMI_MD_HCTRL1,      0x0000001CuL,       0x00000014uL },
    { HDMI_AUD_SAO_CTRL,   0x00000060uL,       0x00000000uL },
    { HDMI_AUD_MUTE_CTRL,  HDMI_AUD_MUTE_MASK, 0x00000000uL },
    { HDMI_CKM_F,          0x0000003CuL,       0x00000008uL },
    { HDMI_MD_VCTRL,       0x00000FFFuL,       0x00000FFFuL },
    { HDMI_DMI_SW_RST,     0x00000001uL,       0x00000001uL },
    /* enable DMI clocks & keep active-high disable bits 0..4 cleared */
#ifdef BOARD_MS2130S
    { HDMI_DMI_DISABLE_IF, 0x00005F10uL,       HDMI_DMI_RUN },
#else
    { HDMI_DMI_DISABLE_IF, 0x00005F1FuL,       HDMI_DMI_RUN },
#endif
    { 0u, 0uL, 0uL }
};

static void hdmirx_core_setup(void) {
    const __code rx_op_t *t;
    for (t = rx_init_table; t->reg != 0u; t++) dwc_hdmi_mod32(t->reg, t->mask, t->val);
}

/* PHY registers 0x27..0x2D */
static void hdmirx_phy_setup(void) {
    static const __code uint16_t v[7] = { 0x1394, 0x24DA, 0x1291, 0x324A, 0x0002, 0x0100, 0x0000 };
    for (uint8_t i = 0u; i < 7u; i++) dwc_phy_i2c_write(0x27u + i, v[i]);
}

#ifdef BOARD_MS2130S
/*
 * MS2130S receiver setup, in the order of the stock firmware (docs/MS2130S.md). The HDMI
 * core matches the MS2130 one. The receiver clock is channel 3 of the S clock block
 * (0xD1C0) instead of the 0xFC00 PLL, 0xE240 bit 17 has to be set, and the core needs a
 * soft reset (bit 4) after the PHY setup.
 */
#define S_RX_CLK(reg) XREG(0xD1C0u + (reg))

__xdata uint8_t hdmi_dbg_rx_clk;   /* 0xD1D6 after setup: 7 = locked */

static void hdmirx_s_clock_init(void) {
    uint8_t polls;

    REG_CLK_USB0 |= 0x20;
    REG_PLL_GATE |= 0x3F;
    S_RX_CLK(1u) &= (uint8_t)~0x40;
    S_RX_CLK(0u) |= 0x07;
    REG_PLL_GATE &= (uint8_t)~0x08;
    S_RX_CLK(1u) &= (uint8_t)~0x02;
    S_RX_CLK(8u) = 0x35;
    S_RX_CLK(9u) = 0x55;
    S_RX_CLK(10u) = 0x55;
    S_RX_CLK(11u) = 0x05;
    S_RX_CLK(7u) |= 0x01;
    S_RX_CLK(0u) = (S_RX_CLK(0u) & 0x0F) | 0x10;
    S_RX_CLK(3u) = 0x20;
    S_RX_CLK(5u) = 0x02;
    S_RX_CLK(7u) &= (uint8_t)~0x20;
    S_RX_CLK(15u) = 0x00;
    S_RX_CLK(0u) &= (uint8_t)~0x07;
    delay_ms_approx(2u);
    REG_PLL_GATE |= 0x08;
    S_RX_CLK(1u) |= 0x02;
    S_RX_CLK(16u) = 0x01;
    /* Stock carries on after 100 polls without a lock as well */
    for (polls = 0u; polls < 100u; polls++) {
        hdmi_dbg_rx_clk = S_RX_CLK(22u);
        if ((hdmi_dbg_rx_clk & 0x07u) == 0x07u) break;
        delay_ms_approx(1u);
    }
}

#define S_EQ_DEFAULT 0x111Fu     /* equalizer setting, as stock: no errors from 640x480p60 to 2160p30 */

static void hdmirx_s_set_channels(uint16_t v) {
    dwc_phy_i2c_write(0x31u, v);
    dwc_phy_i2c_write(0x51u, v);
    dwc_phy_i2c_write(0x71u, v);
}

static void hdmirx_s_core_init(void) {
    hdmi_dbg_phy_err = 0u;
    hdmirx_s_clock_init();

    dwc_hdmi_write32(HDMI_CORE_SW_RST, 1uL);
    run_table(phy_init_table);
    hdmirx_core_setup();
    XREG(0xF060) |= 0x03;
    XREG(0xF065) |= 0x08;

    dwc_hdmi_write32(0xE2E0u, 0x0018001AuL); /* PHY I2C timing for the 24 MHz reference */
    dwc_hdmi_write32(HDMI_PHY_I2C_CTRL, 0x00000052uL);
    dwc_hdmi_write32(HDMI_ICLR, (uint32_t)HDMI_ISTS3_I2CMP << 24); /* a hang can leave a completion behind, and every read would be one late */
    delay_ms_approx(2u);
    dwc_phy_i2c_mod(0x0Du, 0x0002u, 0x0002u);
    dwc_phy_i2c_write(0x02u, 0x2260u);
    hdmirx_phy_setup();
    dwc_phy_i2c_write(0x08u, 0x0020u);
    dwc_phy_i2c_mod(0x32u, 0x0007u, 0x0004u);
    dwc_phy_i2c_mod(0x52u, 0x0007u, 0x0004u);
    dwc_phy_i2c_mod(0x72u, 0x0007u, 0x0004u);
    dwc_hdmi_write32(HDMI_PHY_I2C_CTRL, 0x00000050uL);
    hdmirx_s_set_channels(S_EQ_DEFAULT);
    dwc_hdmi_write32(HDMI_PHY_FS_HCNT, 0uL);
    dwc_hdmi_mod32(HDMI_VIDEO_CTRL, HDMI_VIDEO_MUTE_MASK, HDMI_VIDEO_AVMUTE);
    dwc_hdmi_write32(HDMI_CORE_SW_RST, 0x10uL);

    XREG(0xF015) &= (uint8_t)~0x01;
    XREG(0xF014) = 0x33;
    XREG(0xF003) |= 0x40;
    REG_CLK_USB1 |= 0x40;
}
#endif

void hdmirx_init(const __xdata uint8_t *edid) {
    hdmi_locked = 0u;
    hdmi_dbg_hpd_hold = 0u;
    hdmi_dbg_edid_loads = 0u;
    hdmi_stable_cnt = 0u;
    hdmi_unlock_cnt = 0u;
    hdmi_poll_div = 0u;
    hdmi_last_cs = HDMI_CS_RGB;
    hdmi_last_full = 0u;
    hdmi_dbg_avi_q = 0u;
    hdmi_dbg_avi_vic = 0u;
    hdmirx_forget_mode();

#ifdef BOARD_MS2130S
    /* Only changes are passed on: without this a limited range source at the first lock kept the
     * full range conversion that video_s.c starts with (washed out, white 217 instead of 235) */
    video_set_input_colorspace(HDMI_CS_RGB, 0u);
    hdmirx_s_core_init();
#else
    hdmi_last_band = 0xFFu;
    /* 1. Enable HDMI RX clocks & DDC wrapper */
    run_table(phy_init_table);
    XREG(0xF060) |= 0x03;
    XREG(0xF065) |= 0x08;

    /* 2. Synopsys DWC HDMI RX controller init */
    hdmirx_core_setup();

    /* 3. Synopsys HDMI RX PHY Gen3 I2C init */
    dwc_hdmi_write32(HDMI_PHY_I2C_CTRL, 0x00000042uL);
    delay_ms_approx(2u);
    /* Without bit 1 the PHY often finds no clock below ~50 MHz (480p) when
     * hdmirx_phy_cdr_init() restarts it (issue #48) */
    dwc_phy_i2c_write(0x0Du, 0x0002u);
    dwc_phy_i2c_write(0x02u, 0x2260u);
    hdmirx_phy_setup();
    dwc_hdmi_write32(HDMI_PHY_I2C_CTRL, 0x00000040uL);
#endif

    /* 4. Upload the EDID (saved custom one or built-in) and assert HPD high so source transmits */
    hdmirx_set_hpd(0u);
    hdmirx_load_edid(edid);
    delay_ms_approx(20u);
    /* On-stream policy: stays low until the first UVC/UAC stream (hdmirx_hpd_poll()) */
    hdmi_dbg_hpd_idle = 0u;
    hdmi_dbg_hpd_raises = 0u;
    if (hdmirx_hpd_wanted()) hdmirx_set_hpd(1u);
}

/*
 * Deep colour (HDMI 1.4 10/12/16-bit, signalled in the GCP's CD field): the TMDS clock runs
 * 1.25 / 1.5 / 2x the pixel clock and pixels are packed across characters. The controller
 * decodes the GCP (HDMI_STS bits 31:28) but the Gen3 PHY has to be told the depth, in
 * PHY_SYSTEM_CONFIG (0x03) bits 6:5 (0 = 8, 1 = 10, 2 = 12, 3 = 16-bit; Synopsys e405 PHY
 * layout). With it left at 8-bit the picture was green noise; set, the controller unpacks
 * the pixels and the front end gets the normal pixel stream (0xF618 = real width). Neither
 * stock nor this firmware advertises DC_30/DC_36, but a splitter forwarding a TV's EDID can
 * make a source send it.
 */
static uint8_t hdmirx_read_dc(void) {
    uint8_t m = (uint8_t)(dwc_hdmi_read32(HDMI_STS) >> 24) >> 4;
    return (m >= 5u && m <= 7u) ? (uint8_t)(m - 4u) : 0u; /* 0 / 4 = no GCP / 24 bpp */
}

/* The deep-colour mode for the next lock */
static void hdmirx_dc_take(void) {
    hdmi_dc = hdmirx_read_dc();
    hdmi_dc_polls = 0u;
}

/* Program the PHY for it. Part of every lock: changing 0x03 alone on a live link decodes too, but the CDR/EQ
 * then keeps whatever it trained on at the old rate. */
static void hdmirx_dc_apply(void) {
    /* 0x03 reads 0x0100 after reset in every mode seen (bit 8 only) */
    dwc_phy_i2c_write(0x03u, (uint16_t)(0x0100u | ((uint16_t)hdmi_dc << 5)));
}

#ifndef BOARD_MS2130S
static void hdmirx_phy_tmds_lock(uint8_t band) {
    /* 1. Lock TMDS analog PHY PLL (0xFC00..0xFC10), audio FIFO in reset until audio_on_hdmi_lock() */
    audio_rx_pll_lock(band);

    /* 2. Enable Synopsys Gen3 PHY MPLL + CH0/1/2 CDR & EQ */
    hdmirx_phy_cdr_init();

    /* 3. Unmute HDMI/DVI live video, ensure HDMI_MISC_CTRL bit 31 is clear,
     *    & pulse DMI soft reset (HDMI_DMI_DISABLE_IF bit 15) */
    dwc_hdmi_mod32(HDMI_VIDEO_CTRL, HDMI_VIDEO_MUTE_MASK, HDMI_VIDEO_UNMUTE);
    dwc_hdmi_mod32(HDMI_MISC_CTRL, 0x80000000uL, 0x00000000uL);
    hdmirx_dmi_reset();

    /* 4. Colour depth, and what hdmirx_clk_moved() compares with */
    hdmirx_dc_take();
    hdmirx_dc_apply();
    hdmi_lock_clk = hdmi_clk_rate;
    hdmi_clk_polls = 0u;
}
#endif

/* TMDS clock count -> pixels for the current deep-colour mode */
static uint16_t hdmirx_dc_to_px(uint16_t v) {
    switch (hdmi_dc) {
        case 1u: return v - (v + 4u) / 5u;       /* v * 4 / 5 and v * 2 / 3, exact for every count up to 65531 */
        case 2u: return v - (v + 2u) / 3u;
        case 3u: return (uint16_t)(v >> 1);
        default: return v;
    }
}

uint8_t hdmirx_get_bpc(void) {
    switch (hdmi_dc) {
        case 1u: return 10u;
        case 2u: return 12u;
        case 3u: return 16u;
        default: return 8u;
    }
}

#ifndef BOARD_MS2130S
uint16_t hdmirx_get_pixclk_raw(void) {
    return hdmirx_dc_to_px(hdmi_clk_rate);
}
#endif

uint8_t hdmirx_get_input_size(__xdata uint16_t *w, __xdata uint16_t *h) {
    uint16_t iw = hdmirx_dc_to_px(XREG16(HDMI_MD_HACT_PX));
    uint16_t ih = XREG16(HDMI_MD_VAL);
#ifdef BOARD_MS2130S
    if (hdmi_last_cs == HDMI_CS_YCBCR420) iw <<= 1;     /* two pixels per clock */
#else
    if (hdmi_dbg_no_frames) return 0u;
#endif
    if (!hdmi_locked || iw < 320u || iw > 4096u || ih < 240u || ih > 2160u) {
        return 0u;
    }
    *w = iw;
    *h = ih;
    return 1u;
}

/* TMDS errors per channel since the last DMI reset (including recovery without a new PHY lock).
 * 0x7FFF = that many or more, 0xFFFF = no count */
void hdmirx_get_link_errors(__xdata uint16_t *e) {
    uint8_t i;
    e[0] = (uint16_t)(dwc_hdmi_read32(HDMI_ERR_CH0) >> 16);
    LE32(&e[1]) = dwc_hdmi_read32(HDMI_ERR_CH12);
    for (i = 3u; i; i--, e++) {
        if (*e & 0x8000u) *e &= 0x7FFFu;
        else *e = 0xFFFFu;
    }
}

void hdmirx_get_raw_size(__xdata uint16_t *w, __xdata uint16_t *h) {
    *w = hdmirx_dc_to_px(XREG16(HDMI_MD_HACT_PX));
    *h = XREG16(HDMI_MD_VAL);
}

uint16_t hdmirx_get_input_htot(void) {
    /* Upper half of the 32-bit word at 0xE14C: byte reads of it return 0 */
    return hdmirx_dc_to_px((uint16_t)(dwc_hdmi_read32(HDMI_MD_HTOT - 2u) >> 16));
}

uint8_t hdmirx_is_interlaced(void) {
    uint8_t ilace = XREG(HDMI_MD_STS) & HDMI_MD_STS_ILACE;
#ifndef BOARD_MS2130S
    hdmi_ilace = ilace;
#endif
    return ilace;
}

uint16_t hdmirx_get_input_vtot(void) {
    return XREG16(HDMI_MD_VTL);
}

#ifndef BOARD_MS2130S
uint8_t hdmirx_input_unsupported(void) {
    return (hdmi_locked && hdmi_dbg_bad_size >= HDMI_BAD_SIZE_POLLS) ? 1u : 0u;
}
#endif

/* 1 once the TMDS clock has sat > 1/16 (6 %) away from the rate the PHY was locked at for two
 * polls. A source can change its clock within a band without dropping the link for long
 * enough to unlock (deep-colour switches: 1080p60 12-bit -> 8-bit is 222.7 -> 148.5 MHz). */
static uint8_t hdmirx_clk_moved(void) {
    uint16_t d = (hdmi_clk_rate > hdmi_lock_clk) ? (uint16_t)(hdmi_clk_rate - hdmi_lock_clk)
                                                 : (uint16_t)(hdmi_lock_clk - hdmi_clk_rate);
    if (d <= (uint16_t)(hdmi_lock_clk >> 4)) {
        hdmi_clk_polls = 0u;
        return 0u;
    }
    return (++hdmi_clk_polls >= 2u) ? 1u : 0u;
}

/* Polls in a row with another colour depth before the link is set up again. On the MS2130S the first ones after a
 * lock can still be without a General Control Packet */
#ifdef BOARD_MS2130S
#define HDMI_DC_POLLS 3u
#else
#define HDMI_DC_POLLS 2u
#endif
/* The same for the colour depth: 1 once it has differed for HDMI_DC_POLLS polls */
static uint8_t hdmirx_dc_changed(void) {
    if (hdmirx_read_dc() == hdmi_dc) hdmi_dc_polls = 0u;
    else hdmi_dc_polls++;
    return hdmi_dc_polls >= HDMI_DC_POLLS;
}

/* +5V, clock stable and TMDS rate. 1 = there is a clock to lock to */
static uint8_t hdmirx_poll_clock(void) {
    static __xdata uint32_t v;
    hdmi_has_5v = ((uint8_t)(dwc_hdmi_read32(HDMI_SETUP_CTRL) >> 24) & 0x0Fu) ? 1u : 0u;
    v = dwc_hdmi_read32(HDMI_CKM_RESULT);
    hdmi_clk_stable = ((uint8_t)(v >> 16) >> 1) & 1u;
    hdmi_clk_rate = (uint16_t)v;
    return hdmi_has_5v && hdmi_clk_stable && hdmi_clk_rate > HDMI_CLK_RAW_MIN;
}

/* A source that changes its mode says AVMUTE first (General Control Packet), 0.1 to 0.5 s before the
 * new signal. What an Xbox Series X sent then, going from 2160p60 4:2:0 to 1080p RGB, was shown as
 * green. The new signal can also start between two of the 10 Hz polls and ran on with the old setup: on an
 * MS2130 about 8 frames of noise and of the new picture in the wrong size.
 * So look at one of these registers every few passes and output black at the first sign, until the new
 * mode is set up. */
#define MUTE_HOLD         6u        /* polls the picture stays black after the mute: a new signal shows by then */
#define NEW_MODE_HOLD     2u        /* polls after another size, without timing or without a clock: with 1, the first frames could tear */
#define MUTE_MAX         30u        /* polls (3 s); a source that never ends the mute is shown anyway */
__xdata uint8_t hdmi_dbg_watch_hits;   /* times it did that */
__xdata uint8_t hdmi_dbg_watch_why;    /* last reason: 1 no timing, 2 size, 3 colour format, 4 AVMUTE, 5 clock */
static __xdata uint8_t hdmi_blank;         /* polls until the picture is shown again */
static __xdata uint8_t hdmi_mute_polls;

static uint8_t hdmirx_muted(void) {
    return ((uint8_t)dwc_hdmi_read32(HDMI_PDEC_GCP) & 0x02u) ? 1u : 0u;
}

/* One part per call */
static uint8_t hdmirx_input_wrong(void) {
    static __xdata uint8_t part;
    if (part == 0u) {
        part = 1u;
        if ((dwc_hdmi_read32(HDMI_MD_STS) & HDMI_MD_STS_READY) != HDMI_MD_STS_READY) return 1u;
    } else if (part == 1u) {
        part = 2u;
        if (XREG16(HDMI_MD_HACT_PX) != hdmi_raw_w || XREG16(HDMI_MD_VAL) != hdmi_last_h) return 2u;
    } else if (part == 2u) {
        part = 3u;
        if (hdmirx_read_avi() != hdmi_last_cs) return 3u;
#ifndef BOARD_MS2130S
    } else if (part == 3u) {
        part = 4u;
        (void)XREG(HDMI_CKM_RESULT);                /* byte 0 latches the word */
        if (!(XREG(HDMI_CKM_RESULT + 2u) & 0x02u)) return 5u;
#endif
    } else {
        part = 0u;
        if (hdmi_mute_polls < MUTE_MAX && hdmirx_muted()) return 4u;
    }
    return 0u;
}

/* Between two polls: black at the first sign of another input. Returns the reason, 0 = none.
 * On the MS2130 and MS2131 the poll itself takes an input without all of its timing bits, and one whose clock was
 * unstable for a moment. So these two reasons count WATCH_TRIES times per mode: they must not keep it black */
static uint8_t hdmirx_watch(void) {
    uint8_t why;
    if (!hdmi_locked || hdmi_blank || !video_is_live()) return 0u;
    why = hdmirx_input_wrong();
    if (!why) return 0u;
#ifndef BOARD_MS2130S
    if (why == 1u || why == 5u) {
        if (!hdmi_watch_left) return 0u;
        hdmi_watch_left--;
    }
#endif
    hdmi_dbg_watch_why = why;
    hdmi_dbg_watch_hits++;
    hdmi_blank = (why == 4u) ? MUTE_HOLD : (why == 3u) ? 1u : NEW_MODE_HOLD;
    video_blank(1u);
    return why;
}

/* 10 Hz, with an input that is set up */
static void hdmirx_blank_tick(void) {
    if (!hdmirx_muted()) {
        hdmi_mute_polls = 0u;
    } else if (hdmi_mute_polls < MUTE_MAX) {
        hdmi_mute_polls++;
        if (hdmi_blank) hdmi_blank = (hdmi_mute_polls < MUTE_MAX) ? MUTE_HOLD : 1u;
    }
    if (hdmi_blank && --hdmi_blank == 0u) video_blank(0u);
}

#ifdef BOARD_MS2130S
#define S_RX_WAIT   0u   /* no usable TMDS clock */
#define S_RX_TIMING 1u   /* link programmed, waiting for the mode detector */
#define S_RX_READY  2u   /* locked */
#define S_READY_POLLS   2u   /* same size this many polls in a row */
#define S_TIMING_POLLS 10u   /* ~1 s without timing or with link errors: next equalizer setting */
#define S_RETRY_POLLS  25u   /* 2.5 to 5 s between rounds while there is a clock but no timing */

__xdata uint8_t  hdmi_dbg_rx_state;     /* S_RX_* */
__xdata uint8_t  hdmi_dbg_acquires;     /* link setups since boot */
__xdata uint8_t  hdmi_dbg_eq;           /* index into the equalizer settings */
__xdata uint16_t hdmi_dbg_link_err[3];  /* character errors per lane in the last poll, 0xFFFF = no data */
static __xdata uint8_t hdmi_s_bad;      /* polls in a row without timing / with link errors */
static __xdata uint8_t hdmi_s_tries;    /* equalizer settings tried on this signal */

static const __code uint16_t s_eq[3] = { S_EQ_DEFAULT, 0x211Fu, 0x001Fu };

/* Restart the decoder and its error counters. Toggle only the reset bit: on the S 0xE800
 * bit 4 enables the counters, and a value without it, as the MS2130 builds wrote it once, stops them. */
static void hdmirx_s_decoder_reset(void) {
    dwc_hdmi_mod32(HDMI_DMI_DISABLE_IF, 0x00008000uL, 0x00008000uL);
    dwc_hdmi_mod32(HDMI_DMI_DISABLE_IF, 0x00008000uL, 0uL);
}

static void hdmirx_s_acquire(void) {
    /* PHY channel setup differs above 200 MHz TMDS */
    uint16_t v = (hdmi_clk_rate > 34125u) ? 0x4445u : 0x4444u;

    /* Before the reset, which forgets the last General Control Packet. Read after it, the mode was always
     * 8 bit, the next packet said otherwise, and a 10 or 12-bit link was set up again without end. */
    hdmirx_dc_take();
    hdmi_dbg_phy_err = 0u;
    dwc_hdmi_mod32(HDMI_MISC_CTRL, 0x00000002uL, 0uL);
    dwc_hdmi_write32(HDMI_CORE_SW_RST, 0x100uL);
    dwc_phy_i2c_write(0x32u, v);
    dwc_phy_i2c_write(0x52u, v);
    dwc_phy_i2c_write(0x72u, v);
    hdmirx_s_set_channels(s_eq[hdmi_dbg_eq]);
    dwc_hdmi_write32(HDMI_PHY_FS_HCNT, 0uL);
    hdmirx_dc_apply();
    dwc_hdmi_mod32(HDMI_VIDEO_CTRL, HDMI_VIDEO_MUTE_MASK, HDMI_VIDEO_UNMUTE);
    hdmirx_s_decoder_reset();

    hdmi_lock_clk = hdmi_clk_rate;
    hdmi_clk_polls = 0u;
    hdmi_locked = 0u;
    hdmi_stable_cnt = 0u;
    hdmi_s_bad = 0u;
    hdmi_last_w = 0u;
    hdmi_last_h = 0u;
    hdmi_dbg_rx_state = S_RX_TIMING;
    hdmi_dbg_acquires++;
}

/* Signal lost: hold the video output and put the PHY back to its idle setup */
static void hdmirx_s_stop(void) {
    hdmi_dbg_phy_err = 0u;
    dwc_hdmi_mod32(HDMI_VIDEO_CTRL, HDMI_VIDEO_MUTE_MASK, HDMI_VIDEO_AVMUTE);
    dwc_hdmi_write32(HDMI_CORE_SW_RST, 4uL);
    dwc_phy_i2c_write(0x03u, 0x0100u);
    dwc_hdmi_write32(HDMI_PHY_I2C_CTRL, 0x00000052uL);
    dwc_hdmi_write32(HDMI_PHY_I2C_CTRL, 0x00000050uL);
    hdmirx_s_set_channels(S_EQ_DEFAULT);
    dwc_hdmi_write32(HDMI_PHY_FS_HCNT, 0uL);

    hdmi_dbg_rx_state = S_RX_WAIT;
    hdmi_dbg_eq = 0u;
    hdmi_s_tries = 0u;
    hdmi_locked = 0u;
    hdmi_stable_cnt = 0u;
    hdmi_unlock_cnt = 0u;
    hdmi_dc = 0xFFu;
    hdmi_last_cs = HDMI_CS_RGB;
    hdmi_last_full = 0u;
    /* Only changes are passed on: without this an RGB signal after a YCbCr one kept the old input
     * format (after 4:2:0 green, twice as wide) */
    video_set_input_colorspace(HDMI_CS_RGB, 0u);
}

/* Character error counters (bit 15 = valid), restarted after errors like stock does */
static uint8_t hdmirx_s_link_errors(void) {
    uint8_t bad;
    hdmirx_get_link_errors(hdmi_dbg_link_err);
    bad = (hdmi_dbg_link_err[0] | hdmi_dbg_link_err[1] | hdmi_dbg_link_err[2]) != 0u;
    if (bad) hdmirx_s_decoder_reset();
    return bad;
}

static void hdmirx_s_poll(void) {
    uint16_t w, h;
    uint8_t ready, errors;

    hdmirx_hpd_poll();

    if (!hdmirx_poll_clock()) {
        hdmi_stable_cnt = 0u;
        hdmi_locked = 0u;    /* the timing registers keep the old mode */
        if (hdmi_dbg_rx_state != S_RX_WAIT && ++hdmi_unlock_cnt >= 2u) hdmirx_s_stop();
        return;
    }
    hdmi_unlock_cnt = 0u;

    if (hdmi_dbg_rx_state == S_RX_WAIT) {
        if (++hdmi_stable_cnt >= 2u) hdmirx_s_acquire();
        return;
    }
    if (hdmirx_clk_moved() || hdmirx_dc_changed()) {
        hdmi_dbg_eq = 0u;
        hdmi_s_tries = 0u;
        hdmirx_s_acquire();
        return;
    }

    (void)XREG(HDMI_PDEC_STS);               /* byte 0 latches the word */
    if (!(XREG(HDMI_PDEC_STS + 3u) & 0x10u)) hdmi_dvi_polls = 0u;
    else if (hdmi_dvi_polls < HDMI_DVI_POLLS) hdmi_dvi_polls++;

    ready = ((dwc_hdmi_read32(HDMI_MD_STS) & HDMI_MD_STS_READY) == HDMI_MD_STS_READY) ? 1u : 0u;
    errors = hdmirx_s_link_errors();
    hdmirx_get_raw_size(&w, &h);
    if (!ready || w < 50u || h < 50u) {
        hdmi_locked = 0u;
        hdmi_stable_cnt = 0u;
        hdmi_dbg_rx_state = S_RX_TIMING;
    } else {
        if (w != hdmi_last_w || h != hdmi_last_h) {
            hdmi_last_w = w;
            hdmi_raw_w = XREG16(HDMI_MD_HACT_PX);
            hdmi_last_h = h;
            hdmi_stable_cnt = 0u;
            hdmi_locked = 0u;
            hdmi_dbg_rx_state = S_RX_TIMING;
        }
        if (hdmi_stable_cnt < S_READY_POLLS && ++hdmi_stable_cnt == S_READY_POLLS) {
            hdmi_dbg_rx_state = S_RX_READY;
            hdmi_locked = 1u;
        }
    }

    /* Try each equalizer setting once per signal, then stay on the default. Without timing there is
     * no picture to disturb, so keep trying: a source can take longer than these attempts, and the
     * decoder was seen to stay without timing on a stable clock. */
    if (ready && (!errors || hdmi_s_tries >= 3u)) {
        /* Back after a second or more: a new signal, the earlier search says nothing about it */
        if (hdmi_s_tries >= 3u && hdmi_s_bad >= S_TIMING_POLLS) hdmi_s_tries = 0u;
        hdmi_s_bad = 0u;
    } else if (hdmi_s_tries >= 3u) {
        if (++hdmi_s_bad >= S_RETRY_POLLS) {
            hdmi_dbg_eq = 0u;               /* a new round, so it can't end on a bad setting */
            hdmi_s_tries = 0u;
            hdmirx_s_acquire();     /* clears hdmi_s_bad */
        }
    } else if (++hdmi_s_bad >= S_TIMING_POLLS) {
        hdmi_s_tries++;
        hdmi_dbg_eq = (hdmi_s_tries < 3u) ? hdmi_s_tries : 0u;
        hdmirx_s_acquire();
    }
}

static __xdata uint8_t hdmi_s_told;    /* lock state the video stream knows about */

/* The poll takes about 2 ms. When a USB event came in during that time and had to wait, the
 * controller often skipped a 1 ms audio packet. So do one part per main loop pass, with
 * usb_hid_poll() in between. */
static __xdata uint8_t hdmi_poll_step;
__xdata uint16_t hdmi_dbg_poll_skip;  /* writable: bit n leaves out part n (1..8) */

static __xdata uint16_t hdmi_stall_uf;

void hdmirx_poll(void) {
    static __xdata uint8_t pass;
    uint16_t uf;
    /* Also between the parts below, so that a stall ends soon enough for the recording program */
    if ((++pass & 3u) == 0u) {
        uf = dwc3_uframe();
        if (((uf - hdmi_stall_uf) & 0x3FFFu) >= 160u) {   /* 20 ms */
            hdmi_stall_uf = uf;
            audio_stall_poll();
        }
    }
    if ((pass & 7u) == 1u && !hdmi_poll_step) {
        uint8_t why = hdmirx_watch();
        if (why && why != 4u) {         /* poll now */
            hdmi_poll_div = 0u;
            hdmi_poll_uf = dwc3_uframe();
            hdmi_poll_step = 1u;
        }
    }
    if (hdmi_dbg_poll_skip && hdmi_poll_step && (hdmi_dbg_poll_skip & (1u << hdmi_poll_step))) {
        hdmi_poll_step = (hdmi_poll_step == 8u) ? 0u : hdmi_poll_step + 1u;
        return;
    }
    switch (hdmi_poll_step) {
    case 1u:
        flash_trial_tick(usb_hid_is_configured());
        usb_hid_retry_tick();
        restart_tick();
        hdmirx_s_poll();
        break;
    case 2u:
        /* Also before the lock is announced, so that the first picture has the right format */
        if (hdmi_stable_cnt == 0u || hdmi_dbg_rx_state == S_RX_WAIT) break;
        /* 4:2:0 has two pixels per clock and its own setup, but the same timing registers whether the
         * AVI InfoFrame is in yet or not (4K60 started as 1920x2160 RGB). A change to or from it is a
         * new input: stop the picture first, take the format over at the next poll. */
        if (hdmi_locked && (hdmirx_read_avi() == HDMI_CS_YCBCR420) != (hdmi_last_cs == HDMI_CS_YCBCR420)) {
            hdmi_locked = 0u;
            hdmi_stable_cnt = 0u;
            hdmi_dbg_rx_state = S_RX_TIMING;
            break;
        }
        hdmirx_update_colorspace(0u);
        break;
    case 3u:
        if (!hdmi_locked) hdmi_blank = 0u;      /* the next start shows the picture */
        hdmirx_blank_tick();
        if (hdmi_locked == hdmi_s_told) break;
        hdmi_s_told = hdmi_locked;
        if (hdmi_locked) {
            audio_on_hdmi_lock();
            uvc_on_hdmi_locked();
        } else {
            audio_on_hdmi_unlock();
            uvc_on_hdmi_unlocked();
        }
        hdmi_poll_step = 5u;
        return;
    case 4u:
        if (hdmi_locked && audio_poll_rate()) audio_on_hdmi_lock();
        break;
    case 5u:
        audio_clock_poll(0u);
        break;
    case 6u:
        audio_clock_poll(1u);
        break;
    case 7u:
        audio_clock_poll(2u);
        break;
    case 8u:
        audio_clock_poll(3u);
        audio_watchdog_poll();
        uvc_stall_poll();
        hdmi_poll_step = 0u;
        return;
    default:
        break;
    }
    if (hdmi_poll_step) {
        hdmi_poll_step++;
        return;
    }
    /* ~10 Hz, by loop count or USB frame time (as on the MS2130 below) */
    if (++hdmi_poll_div < HDMI_POLL_PASSES) {
        /* a pass can take many ms under constant control requests, so look at the time often */
        if ((hdmi_poll_div & 7u) != 0u) return;
        if (((dwc3_uframe() - hdmi_poll_uf) & 0x3FFFu) < HDMI_POLL_UFRAMES) return;
    }
    hdmi_poll_div = 0u;
    hdmi_poll_uf = dwc3_uframe();
#ifdef HAS_HDMI_OUT
    hdmitx_tick();
#endif
#ifdef HAS_CODEC
    codec_tick();
#endif

    hdmi_poll_step = 1u;
}
#else
static void hdmirx_forget_frames(void) {
    hdmi_dbg_no_frames = 0u;
    hdmi_dead_polls = 0u;
    hdmi_moves = 0u;
}

/* The CKM can say stable when nothing can be decoded. Above 340 MHz HDMI 2.0 sources send a quarter of
 * the bit rate as the clock, so 4K60 at 594 MHz looks like 1080p60 (148.5 MHz). The size, frame period
 * and AVI registers then keep the values of the last mode and the SDRAM its last picture.
 * With frames coming in, 0xE160 (frame period), 0xE15C and bit 12 of 0xE0BC move between two values:
 * in 1 %, 30..40 % and 10..15 % of the reads (Xbox, 1080p60); without, all three stand still. One
 * InfoFrame or HDMI_LIVE_MOVES moves (DVI has no InfoFrames; one or two can come from a relock) are
 * a sign of life. After HDMI_DEAD_POLLS without one the input counts as unsupported, and the PHY is
 * locked again every HDMI_DEAD_POLLS: the source may come back at the same clock.
 * Returns 1 = relock. */
static const __code uint16_t rx_frame_regs[3] = { HDMI_MD_FRAME_TICKS, 0xE15Cu, HDMI_STS };

static uint8_t hdmirx_watch_frames(uint8_t avi) {
    static __xdata uint32_t v;
    uint8_t i, moved = 0u;

    for (i = 0u; i < 3u; i++) {
        v = dwc_hdmi_read32(rx_frame_regs[i]);
        if (v != hdmi_md_last[i]) {
            hdmi_md_last[i] = v;
            moved = 1u;
        }
    }
    hdmi_moves += moved;
    if (avi || hdmi_moves >= HDMI_LIVE_MOVES) {
        hdmirx_forget_frames();
        return 0u;
    }
    if (++hdmi_dead_polls < HDMI_DEAD_POLLS) return 0u;
    hdmi_dead_polls = 0u;
    hdmi_moves = 0u;
    hdmi_dbg_no_frames = 1u;
    return 1u;
}

/* 1 = relock: InfoFrames came in, and now none has for ~1 s although the clock is there.
 * A source that interrupts its signal and comes back at the same TMDS clock in less than the
 * unlock debounce (Pi 5 at 4K24, RGB <-> 4:2:2: half of the switches) can leave the PHY without
 * data: the clock counter says stable, the packet and timing registers keep their last values, and
 * it stays so until the clock goes away. A relock brings it back. Not without an end: a source
 * may have switched to DVI, which has no InfoFrames.
 * The genlock clears the same flag while it runs and tells us through
 * hdmi_avi_seen. It looks far more often than this does, so the flag is only cleared here when
 * the genlock isn't running. */
static uint8_t hdmirx_link_stalled(void) {
    uint8_t seen = hdmi_avi_seen || gl_avi_event();

    hdmi_avi_seen = 0u;
    if (hdmirx_watch_frames(seen)) return 1u;
    if (seen) {
        hdmi_avi_ok = 1u;
        hdmi_avi_polls = 0u;
        hdmi_avi_tries = 0u;
        hdmi_dvi_polls = 0u;
        return 0u;
    }
    /* The bit alone says too little: it is also set for ~60 ms after an HDMI source comes back, and with a DVI
     * source it drops for ~30 ms about once a second */
    (void)XREG(HDMI_PDEC_STS);               /* byte 0 latches the word */
    if ((XREG(HDMI_PDEC_STS + 3u) & 0x10u) && hdmi_dvi_polls < HDMI_DVI_POLLS) hdmi_dvi_polls++;
    if (!hdmi_avi_ok || hdmi_avi_tries >= HDMI_AVI_TRIES || ++hdmi_avi_polls < HDMI_AVI_POLLS) return 0u;
    hdmi_avi_polls = 0u;
    hdmi_avi_tries++;
    hdmi_dbg_stalls++;
    return 1u;
}

void hdmirx_poll(void) {
    static __xdata uint8_t pass;
    if (!(++pass & 3u) && !hdmi_dbg_no_frames) (void)hdmirx_watch();
    /* Run at ~10 Hz inside main loop so USB polling stays ultra-responsive: every 104 ms of USB
     * (micro)frames (DSTS.SOFFN, 125 us). Not 100 ms, which is three 30 fps frames: the poll then met
     * the output VSYNC again and again in some streams, and the genlock saw those VSYNCs late. The
     * number of passes only decides while USB is suspended and SOFFN stands still; the length of a
     * pass depends on the code and on what is streaming. */
    if (++hdmi_poll_div < HDMI_POLL_PASSES) {
        if ((hdmi_poll_div & 63u) != 0u) return;
        if (((dwc3_uframe() - hdmi_poll_uf) & 0x3FFFu) < HDMI_POLL_UFRAMES) return;
    }
    hdmi_poll_div = 0u;
    hdmi_poll_uf = dwc3_uframe();

    hdmirx_hpd_poll();
#ifdef BOARD_MS2131
    hdmitx_tick();
    codec_tick();
#endif

    /* Check video-to-USB bridge & audio Isoch EP watchdogs */
    video_watchdog_poll();
    video_stats_poll();
    video_genlock_poll();                    /* this poll takes ~1.5 ms: don't keep the genlock waiting */
    audio_watchdog_poll();
    video_genlock_poll();

    if (hdmirx_poll_clock()) {
        uint8_t band = hdmirx_clk_band(hdmi_clk_rate);
        hdmi_unlock_cnt = 0u;
        if (!hdmi_locked) {
            /* Debounce 2 consecutive stable polls (~200 ms) before locking PHY on hot-plug */
            if (++hdmi_stable_cnt < 2u) return;
            hdmi_stable_cnt = 0u;
            hdmi_last_band = band;
            hdmirx_phy_tmds_lock(band);
            hdmi_settle_polls = 0u;
            hdmi_locked = 1u;
            hdmirx_forget_frames();
            hdmi_avi_ok = 0u;
            hdmi_avi_polls = 0u;
            hdmi_dvi_polls = 0u;
            hdmi_avi_tries = 0u;
            hdmi_dbg_bad_size = 0u;
            hdmirx_forget_mode();
            /* Switch from hardware test pattern to live HDMI input & apply AVI CSC */
            hdmirx_update_colorspace(1u);
            hdmirx_poll_framerate(1u);
            hdmi_blank = 0u;
            video_blank(0u);
            /* Release HDMI RX audio FIFO & configure ASRC for detected sample rate */
            audio_on_hdmi_lock();
            /* Hand over UVC stream from NO SIGNAL -> live HDMI at clean frame boundary */
            uvc_on_hdmi_locked();
        } else if (band != hdmi_last_band || hdmirx_clk_moved() || hdmirx_dc_changed()) {
            /* Source switched across TMDS PLL frequency bands (e.g. 1080p -> 480p / 720p),
             * moved its clock within one, or changed its deep-colour mode (e.g. 1080p60
             * 8 <-> 12-bit): relock the PHY. The size compare on the next poll redoes the
             * scaler (widths are in pixels).
             * With deep colour before or after, relock once more ~2.5 s later: right after a
             * 12 -> 8-bit switch (Pi 5) the relock left the link with a fixed set of wrong
             * pixels in every frame in ~1 of 4 switches (2 to ~5000 bytes, until the next
             * relock). A relock ~3 s after the switch cleared 15/15 of them, so the source
             * isn't settled when the first one runs. 8-bit clock moves (1080p90 -> 60) were
             * clean without it. The follow-up is a forced band change, through this path. */
            uint8_t was_dc = (band == hdmi_last_band) ? hdmi_dc : 0u;
            hdmirx_forget_mode();
            hdmirx_phy_tmds_lock(band);
            hdmi_settle_polls = (band == hdmi_last_band && (was_dc | hdmi_dc) != 0u) ? HDMI_SETTLE_POLLS : 0u;
            hdmi_last_band = band;
            audio_on_hdmi_lock();
        } else {
            uint16_t iw, ih;
            uint8_t size_ok;
            if (hdmi_settle_polls != 0u && --hdmi_settle_polls == 0u) {
                hdmi_last_band = 0xFFu; /* follow-up relock on the next poll */
            }
            if (hdmirx_link_stalled()) hdmi_last_band = 0xFFu; /* the same */
            size_ok = hdmirx_get_input_size(&iw, &ih);
            /* Unsupported size (e.g. 5120x1440, 256x240) or no frames: OUT OF RANGE once it persists */
            if (!size_ok) {
                if (hdmi_dbg_bad_size < 0xFFu && ++hdmi_dbg_bad_size == HDMI_BAD_SIZE_POLLS) {
                    hdmirx_forget_mode();
                    uvc_on_input_changed();
                }
            } else if (hdmi_dbg_bad_size) {
                if (hdmi_dbg_bad_size >= HDMI_BAD_SIZE_POLLS) uvc_on_input_changed();
                hdmi_dbg_bad_size = 0u;
            }
            /* Interlaced or not was read wrong or too early: set up the scaler again */
            if ((XREG(HDMI_MD_STS) & HDMI_MD_STS_ILACE) == hdmi_ilace) hdmi_ilace_polls = 0u;
            else if (++hdmi_ilace_polls >= HDMI_ILACE_POLLS) hdmi_last_w = 0u;
            if (size_ok && (iw != hdmi_last_w || ih != hdmi_last_h)) {
                /* Reprogram the scaler before trusting 0xF618 below: it counts active pixels
                 * after the programmed pre-scaler input config (0xF604 / 0xF038 bit 5), so a
                 * stale 4K30 / 1440p setup (2:1) made a 720 px input read 360. The DMI check
                 * then never passed, the scaler was never updated and the rate/audio polls
                 * below never ran (4K30 -> 480p/576p/640x480: wrong scaler, silent audio). */
                hdmirx_forget_mode();
                hdmi_last_w = iw;
                hdmi_raw_w = XREG16(HDMI_MD_HACT_PX);
                hdmi_last_h = ih;
                hdmi_ilace_polls = 0u;
                (void)hdmirx_is_interlaced();
                video_input_resized();
                audio_on_hdmi_lock();
            } else if (!hdmi_dbg_no_frames) { /* the registers below are stale without frames */
                /* 0xF618 reads 0x0001 while the pipeline is gated if no stream has run since
                 * boot, so only trust it ungated. Before, the gated-from-boot case re-pulsed
                 * the DMI forever and never got to the polls below: no audio rate tracking
                 * (44.1 kHz played at the 48 kHz ratio), no FIFO overflow recovery (silent
                 * UAC) and no AVI updates until the first video stream. */
                if (!video_is_gated() && XREG(REG_IN_ACTIVE_PX_H) < 0x02u) {
                    /* Video active pixel count (0xF618) not locked yet -> re-pulse DMI reset */
                    hdmirx_dmi_reset();
                } else {
                    video_genlock_poll();
                    hdmirx_update_colorspace(0u);
                    video_genlock_poll();
                    hdmirx_poll_framerate(0u);
                }
                video_genlock_poll();
                if (size_ok) hdmirx_blank_tick();       /* else OUT OF RANGE comes soon */
                /* Audio doesn't depend on the video DMI */
                if (audio_poll_rate()) {
                    hdmirx_phy_cdr_init();
                    audio_on_hdmi_lock();
                }
            }
        }
    } else {
        hdmi_stable_cnt = 0u;
        if (hdmi_locked) {
            /* Debounce ~1.2 s (12 polls) before declaring NO SIGNAL so brief HDMI
             * resolution-switch blanking never tears down EP 7 / NO SIGNAL mid-stream. */
            if (++hdmi_unlock_cnt < 12u) return;
            hdmi_unlock_cnt = 0u;
            /* HDMI signal lost / unplugged -> mute audio & switch cleanly to no-signal pattern */
            hdmi_locked = 0u;
            hdmirx_forget_frames();
            hdmi_dbg_bad_size = 0u;
            hdmi_last_cs = HDMI_CS_RGB;
            hdmi_last_band = 0xFFu;
            hdmi_dc = 0xFFu;
            hdmi_settle_polls = 0u;
            hdmirx_forget_mode();
            hdmi_last_full = 0u;
            video_set_input_colorspace(HDMI_CS_RGB, 0u);
            audio_on_hdmi_unlock();
            dwc_hdmi_mod32(HDMI_VIDEO_CTRL, HDMI_VIDEO_MUTE_MASK, HDMI_VIDEO_AVMUTE);
            video_update_scaler(); /* Restore 1:1 scaler for test pattern */
            video_pattern_update();
            /* Switch UVC stream from live HDMI -> animated NO SIGNAL screen */
            uvc_on_hdmi_unlocked();
        }
    }
}
#endif

uint8_t hdmirx_is_locked(void) {
    return hdmi_locked;
}

uint8_t hdmirx_get_colorspace(void) {
    return hdmi_last_cs;
}

uint8_t hdmirx_get_rgb_full_range(void) {
    return hdmi_last_full;
}

uint32_t hdmirx_get_frame_ticks(void) {
    if (!hdmi_locked) return 0uL;
#ifndef BOARD_MS2130S
    if (hdmi_frame_ticks != 0uL) return hdmi_frame_ticks;
#endif
    return hdmirx_get_frame_ticks_now();
}

uint8_t hdmirx_has_5v(void) {
    return hdmi_has_5v;
}

uint8_t hdmirx_clk_is_stable(void) {
    return hdmi_clk_stable;
}

uint16_t hdmirx_get_clk_raw(void) {
    return hdmi_clk_rate;
}
