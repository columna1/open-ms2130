/* SPDX-License-Identifier: MIT */
#include "hdmitx.h"
#include "hw.h"
#include "edid.h"
#include "hdmirx.h"
#include "codec.h"
#include "ms2130_regs.h"
#include "settings.h"

/*
 * The HDMI transmitter of the MS2131 and, with the same registers and PHY values, the MS2131S. Its DDC master is laid out like the Synopsys DesignWare HDMI
 * TX "I2CM" block (Linux dw-hdmi: 0x7E00 is 0xFD80 here). Checked on an MS2131 over HID: with
 * stock running, clearing 0xF016 bit 6 or 0xFD1F stopped DDC reads, and clearing 0xFD04 bit 2
 * made 0xFB02 bit 0 read 0 with a monitor connected. No other TX enable affected either.
 */
#define TX_CLK_EN       0xF016u /* bit 6 = DDC / PHY I2C master clock */
#define TX_STAT         0xFB02u /* bit 0 = monitor connected (hot-plug), valid without an input signal */
#define TX_PHY_CONF     0xFD04u /* bit 2 = hot-plug sense enable */
#define TX_INT_MASK     0xFD06u
#define TX_DDC_STAT     0xFD17u /* bit 1 = done, bit 0 = error (NACK) */
#define TX_INT_EN       0xFD1Fu /* 0 = the status bits never set */
#define TX_STAT_CLR     0xFD20u /* bits 3:2 clear TX_DDC_STAT */
#define TX_DDC_SLAVE    0xFD80u /* 7-bit address */
#define TX_DDC_OFFSET   0xFD81u
#define TX_DDC_OP       0xFD84u /* bit 2 = read 8 bytes */
#define TX_DDC_DIV      0xFD87u /* bit 3 = fast mode */
#define TX_DDC_SCL      0xFD8Bu /* SCL high and low time, 16-bit big-endian each */
#define TX_DDC_BUF      0xFDA0u /* 8 bytes */

/* TX PHY I2C master (dw-hdmi: 0x3020 is 0xFDE0 here) */
#define TX_PHY_STAT     0xFD1Cu /* bit 1 = done, bit 0 = error */
#define TX_PHY_REG      0xFDE1u
#define TX_PHY_DATA     0xFDE2u /* 16-bit, high byte first */
#define TX_PHY_OP       0xFDE6u /* 0x10 = write */

#define TX_MODE         0xFB03u /* bit 0 = DVI: no packets */
#define TX_MODE_DVI     0x01u
#define TX_MUTE         0xFB07u /* bit 1 = picture, bit 2 = audio (see blank_apply) */
#define TX_MUTE_VIDEO   0x02u
#define TX_MUTE_AUDIO   0x04u
#define TX_PACKET_EN    0xFB0Eu /* bit 6 = AVI InfoFrame, bit 5 = audio InfoFrame, bit 2 = DRM */
#define TX_PACKET       0xFB09u /* version, type, length */
#define TX_PACKET_DATA  0xFB0Du /* checksum, then the payload, all written here */
#define TX_PACKET_DRM   0x04u   /* TX_PACKET_EN bit for the DRM (HDR) InfoFrame, as libre213x's
                                   notes give it for the MS2131 / MS2131S */

/* The DRM InfoFrame (CTA-861 type 0x87) the receiver got last. Seen on an MS2131: a KDE HDR
 * desktop filled it in and set RX_DRM_EVENT; both stay after HDR is switched off. */
#define RX_DRM_HB       0xE4C0u /* version, length */
#define RX_DRM_PB       0xE4C4u /* PB0 (checksum), PB1 (EOTF), PB2 .. PB26 */
#define RX_DRM_EVENT    0x40u   /* byte 3 of HDMI_PDEC_ISTS: one arrived */
#define RX_CLK_EVENT    0x40u   /* byte 0 of HDMI_ISTS: the TMDS clock changed */
#define CLK_QUIET_TICKS 5u      /* ~0.5 s without another change before the output restarts */
#define DRM_LEN         26u
#define DRM_TICKS       6u      /* ~0.6 s without one = the source stopped sending HDR */

#define HPD_TICKS       3u      /* ~0.3 s stable before a plug or unplug counts */
#define RETRY_TICKS     5u      /* ~0.5 s: some monitors answer late after a hot-plug */
#define READ_TRIES      6u
#define BURST_POLLS     20000u  /* main loop passes; a burst takes ~1 ms */

#define TMDS_MAX_10KHZ  30000u  /* 300 MHz */
#define TMDS_MAX_5MHZ   60u
#define SAD_0           0x09u   /* short audio descriptor: LPCM, 2 channels */
#define SAD_1           0x07u   /* 32 / 44.1 / 48 kHz */
#define SAD_2           0x01u   /* 16-bit */
#define CLK_MAX         52000u  /* 304 MHz in raw CKM counts (375 / 64 kHz) */

#define OUT_OFF         0u
#define OUT_POWERING    1u
#define OUT_ON          2u

static __xdata uint8_t hdmitx_edid[256];
__xdata uint8_t hdmitx_dbg_reads;    /* monitor EDIDs read and passed on since boot */
__xdata uint8_t hdmitx_dbg_errors;   /* failed attempts (NACK, timeout, bad checksum) */
static __xdata uint8_t  tx_monitor;
static __xdata uint8_t  tx_hpd_cnt;
static __xdata uint8_t  tx_reading;  /* an EDID read is in progress */
static __xdata uint8_t  tx_off;      /* offset of the burst in flight */
static __xdata uint8_t  tx_tries;    /* attempts left, 0 = nothing to do */
static __xdata uint8_t  tx_retry;    /* ticks until the next attempt */
static __xdata uint16_t tx_polls;
#ifdef BOARD_MS2131
__xdata uint8_t hdmitx_dbg_led_low;  /* main loop passes that P2.6 read low; LED_LOW_POLLS = it is not an LED */
#endif
__xdata uint8_t hdmitx_dbg_out;      /* OUT_* */
__xdata uint8_t hdmitx_dbg_starts;   /* transmitter starts since boot */
__xdata uint8_t hdmitx_dbg_resyncs;  /* of those, restarts after the source's clock changed */
static void blank_apply(uint8_t starting);
static __xdata uint8_t tx_clk_wait;

static __xdata uint16_t tx_clk;      /* TMDS rate (raw CKM count), colour space, depth and AVI */
static __xdata uint8_t  tx_cs;       /* checksum the transmitter was started with */
static __xdata uint8_t  tx_bpc;
static __xdata uint8_t  tx_avi;

static __xdata uint16_t tx_crc;      /* CRC-16 of the monitor EDID last passed on */
static __xdata uint8_t  tx_sad;      /* hdmitx_limit_edid(): the audio block is written */
#ifdef BOARD_MS2130S
static __xdata uint8_t  tx_420;      /* hdmitx_limit_edid(): bit n = the monitor takes vic_420[n] as 4:2:0 */
static __xdata uint8_t  tx_svds;     /* video modes listed so far, and where vic_420[] are among them (0xFF = not) */
static __xdata uint8_t  tx_svd_at[4];
#endif
static __xdata uint8_t  tx_hdr;      /* 1 = pass the monitor's HDR support on to the source */
static __xdata uint8_t  tx_stale;    /* the EDID passed on was made with the other tx_hdr */
static __xdata uint8_t  tx_dvi;      /* the monitor has no extension block: DVI */
static __xdata uint8_t  tx_held;     /* hdmitx_edid holds the monitor's EDID, limited */
static __xdata uint8_t  tx_drm[DRM_LEN + 1u]; /* PB0..PB26 of the last DRM InfoFrame read */
static __xdata uint8_t  rx_drm_left; /* ticks the last DRM InfoFrame still counts */

/*
 * Register sequences, in the order and with the values the stock firmware uses. Checked over HID on an MS2131: with the transmitter off and these
 * registers wiped, these sequences brought every one of them back to stock's value (1440p60).
 */
static const __code regop_t init_table[] = {
    REG_SET(TX_CLK_EN,         0x40),
    REG_MOD(0xFD02,            0x14, 0x10),
    REG_SET(0xFD05,            0x0F),
    REG_MOD(TX_PHY_CONF,       0x03, 0x05), /* PHY off, hot-plug sense on */
    REG_WR (TX_INT_MASK,       0x55),
    REG_WR (TX_INT_EN,         0x0F),
    REG_WR (TX_DDC_SLAVE,      0x50),
    REG_CLR(TX_DDC_DIV,        0x08),
    REG_WR (TX_DDC_SCL,        0x01),
    REG_WR (TX_DDC_SCL + 1u,   0xE0),
    REG_WR (TX_DDC_SCL + 2u,   0x02),
    REG_WR (TX_DDC_SCL + 3u,   0x34),
    REG_WR (0xFDE0,            0x55), /* PHY I2C address */
    REG_CLR(0xFDE9,            0x08),
    REG_WR (0xFDEB,            0x00), /* PHY I2C clock */
    REG_WR (0xFDEC,            0x60),
    REG_WR (0xFDED,            0x00),
    REG_WR (0xFDEE,            0x70),
    REG_END
};

static const __code regop_t off_table[] = {
    REG_CLR(TX_PACKET_EN,      0x64),
    REG_CLR(0xFD00,            0x05), /* output off */
    REG_CLR(0xFD01,            0x03), /* hold in reset */
    REG_MOD(TX_PHY_CONF,       0x0B, 0x01), /* PHY power-down */
    REG_END
};

static const __code regop_t clock_table[] = {
    REG_SET(0xF005,            0x24), /* transmitter clocks */
    REG_SET(0xF00D,            0x20),
    REG_WR (0xF03D,            0x08), /* video from the HDMI receiver */
    REG_END
};

static const __code regop_t run_ops[] = {
    REG_MOD(TX_PHY_CONF,       0x03, 0x02), /* PHY power-up */
    REG_SET(0xFB70,            0x01),
    REG_SET(0xFB05,            0x01),
    REG_SET(0xFD00,            0x05), /* output on */
    REG_CLR(0xFB30,            0x01),
    REG_CLR(0xFD01,            0x04),
    REG_CLR(0xFD02,            0x03),
    REG_WR (0xFB31,            0x84),
    REG_CLR(0xFB35,            0x30),
    REG_MOD(0xFB32,            0x0F, 0x01),
    REG_SET(0xFD01,            0x03), /* release the reset */
    REG_END                                  /* blank_apply(1u) follows: picture and audio on, or the blank */
};

/* PHY registers: the first four are the same for every mode, the last three depend on the link
 * rate. Numbered as in Linux's dw-hdmi: MSM_CTRL, VLEVCTRL, CKSYMTXCTRL, TXTERM, CPCE_CTRL,
 * CURRCTRL, GMPCTRL. Read back from an MS2131 at ten modes from 31 to 299 MHz. */
static const __code uint8_t phy_regs[7] = { 0x17, 0x0E, 0x09, 0x19, 0x06, 0x10, 0x15 };
static const __code uint16_t phy_fixed[4] = { 0x0006, 0x018C, 0x8039, 0x0003 };
static const __code uint16_t phy_band[4][3] = {
    { 0x01E0, 0x0210, 0x0000 },     /* below 46.25 MHz */
    { 0x0140, 0x0410, 0x0005 },     /* below 92.5 MHz */
    { 0x00A0, 0x0410, 0x000A },     /* below 185 MHz */
    { 0x0000, 0x0210, 0x000F },
};

static void phy_setup(uint16_t clk) {
    uint8_t band, i;
    uint16_t v, n;

    /* Raw counts, 375 / 64 kHz each */
    band = (clk < 7893u) ? 0u : (clk < 15787u) ? 1u : (clk < 31573u) ? 2u : 3u;
    for (i = 0u; i < 7u; i++) {
        v = (i < 4u) ? phy_fixed[i] : phy_band[band][i - 4u];
        XREG(TX_STAT_CLR) = 0x03;
        XREG(TX_PHY_REG) = phy_regs[i];
        XREG(TX_PHY_DATA) = (uint8_t)(v >> 8);
        XREG(TX_PHY_DATA + 1u) = (uint8_t)v;
        XREG(TX_PHY_OP) = 0x10;
        for (n = 2000u; n != 0u && (XREG(TX_PHY_STAT) & 0x03) == 0u; n--) ; /* ~0.1 ms each */
    }
    XREG(TX_STAT_CLR) = 0x03;
}

/* Start a packet: the checksum and the payload go to TX_PACKET_DATA next */
static void packet_begin(uint8_t en, uint8_t type, uint8_t ver, uint8_t len) {
    XREG(TX_PACKET_EN) &= (uint8_t)~en;
    XREG(TX_PACKET) = ver;
    XREG(TX_PACKET + 1u) = type;
    XREG(TX_PACKET + 2u) = len;
}

static uint8_t rx_avi_sum(void) {
    (void)XREG(HDMI_PDEC_AVI_HB);           /* byte 0 latches the word */
    return XREG(HDMI_PDEC_AVI_HB + 2u);
}

/* 1 = the monitor gets DVI: that is what the source sends, or all the monitor takes */
static uint8_t out_dvi(void) {
    return (tx_dvi || hdmirx_is_dvi()) ? 1u : 0u;
}

/* Pass on the source's AVI InfoFrame as it is (payload bytes in order, for the read latch), and
 * send one for 2-channel audio. A DVI source sends none, so the monitor gets DVI too. */
static void send_infoframes(void) {
    uint8_t i;

    tx_avi = rx_avi_sum();
    if (out_dvi()) {
        XREG(TX_PACKET_EN) &= (uint8_t)~0x60;
        XREG(TX_MODE) |= TX_MODE_DVI;
        return;
    }
    XREG(TX_MODE) &= (uint8_t)~TX_MODE_DVI;
    packet_begin(0x40, 0x82, XREG(HDMI_PDEC_AVI_HB) & 0x7F, 13u);
    XREG(TX_PACKET_DATA) = tx_avi;
    for (i = 0u; i < 13u; i++) XREG(TX_PACKET_DATA) = XREG(HDMI_PDEC_AVI_PB + i);
    packet_begin(0x20, 0x84, 1u, 10u);
    XREG(TX_PACKET_DATA) = 0x70;    /* checksum */
    XREG(TX_PACKET_DATA) = 0x01;    /* 2 channels, the rest as in the stream */
    for (i = 0u; i < 9u; i++) XREG(TX_PACKET_DATA) = 0x00;
    XREG(TX_PACKET_EN) |= 0x60;
}

/* The receiver latches a flag when the TMDS clock changes, however briefly */
static uint8_t rx_clk_event(void) {
    if ((XREG(HDMI_ISTS) & RX_CLK_EVENT) == 0u) return 0u;
    dwc_hdmi_write32(HDMI_ICLR, RX_CLK_EVENT);
    return 1u;
}

/* Run the output: one step per tick, so that the PHY gets its 10 ms between off and on */
static void out_tick(void) {
    uint16_t clk = hdmirx_get_clk_raw();
    uint8_t cs = hdmirx_get_colorspace();
    uint8_t bpc = hdmirx_get_bpc();
    uint8_t want = (tx_monitor && hdmirx_is_locked() && clk <= CLK_MAX) ? 1u : 0u;
#ifndef BOARD_MS2130S
    if (cs == HDMI_CS_YCBCR420) want = 0u;            /* not tried there */
#endif

    if (hdmitx_dbg_out != OUT_OFF) {
        /* Input lost, monitor gone, or a new mode (3 MHz covers the jitter of the count) */
        if (!want || cs != tx_cs || bpc != tx_bpc || (uint16_t)(clk - tx_clk + 512u) > 1024u) {
            run_table(off_table);
            hdmitx_dbg_out = OUT_OFF;
        } else if (hdmitx_dbg_out == OUT_POWERING) {
            run_table(run_ops);
            send_infoframes();
            blank_apply(1u);                      /* picture on, or still the blank */
            hdmitx_dbg_out = OUT_ON;
            hdmitx_dbg_starts++;
            (void)rx_clk_event();                 /* whatever came before this start */
            tx_clk_wait = 0u;
        } else if (rx_clk_event() && bpc != 8u) {
            /* Only seen to break with deep colour; at 8-bit a restart would be a blink for nothing.
             * The event is cleared either way, and at 8-bit the checks below still run */
            tx_clk_wait = CLK_QUIET_TICKS;
        } else if (tx_clk_wait != 0u && --tx_clk_wait == 0u) {
            /* The source interrupted its clock without changing the mode (a laptop does when its lid
             * closes) for less than a poll, so the receiver never lost lock. The output runs off that
             * clock and stays broken with 10-bit colour above about 200 MHz (lines, or no picture)
             * until it starts again. */
            run_table(off_table);
            hdmitx_dbg_out = OUT_OFF;
            hdmitx_dbg_resyncs++;
        } else if (rx_avi_sum() != tx_avi || (XREG(TX_MODE) & TX_MODE_DVI) != out_dvi()) {
            send_infoframes(); /* changed, or the first one came after the start */
        }
        return;
    }
    if (!want) return;
    tx_clk = clk;
    tx_cs = cs;
    tx_bpc = bpc;
    run_table(off_table);
    run_table(clock_table);
    /* Colour format in and out of the video path, 2 bits each: 0 = RGB (and 4:2:0), 1 = 4:4:4, 2 = 4:2:2 */
    XREG(0xF03C) = (cs == HDMI_CS_YCBCR422) ? 0x0A : (cs == HDMI_CS_YCBCR444) ? 0x05 : 0x00;
    XREG(0xFB08) = (uint8_t)((XREG(0xFB08) & 0x38) | ((cs == HDMI_CS_YCBCR420) ? 0xC0 : 0x00) | ((bpc == 10u) ? 0x05 : (bpc == 12u) ? 0x06 : 0x00));
    phy_setup(clk);
    XREG(TX_PHY_CONF) &= (uint8_t)~0x03;
    hdmitx_dbg_out = OUT_POWERING;
}

/*
 * HDR: send on the source's DRM InfoFrame (EOTF, mastering display, light levels), without
 * which the monitor shows HDR video washed out. The receiver keeps the last one until unplug,
 * so it only counts while bit 30 keeps coming back (sources send one every frame or two). A
 * read whose checksum fails is skipped, and the last good one stays on. One received before the
 * output (re)started doesn't count: a source may have gone to SDR with the mode change.
 */
static void drm_tick(void) {
    uint8_t i, v, sum, changed;

    (void)XREG(HDMI_PDEC_ISTS);                   /* byte 0 latches the word */
    if (XREG(HDMI_PDEC_ISTS + 3u) & RX_DRM_EVENT) {
        dwc_hdmi_write32(HDMI_PDEC_ICLR, (uint32_t)RX_DRM_EVENT << 24);
        rx_drm_left = DRM_TICKS;
    } else if (rx_drm_left != 0u) {
        rx_drm_left--;
    }
    if (hdmitx_dbg_out != OUT_ON) rx_drm_left = 0u;
    if (rx_drm_left == 0u || (XREG(TX_MODE) & TX_MODE_DVI)) {
        XREG(TX_PACKET_EN) &= (uint8_t)~TX_PACKET_DRM; /* none, or a DVI output */
        return;
    }
    if (XREG(RX_DRM_HB) != 1u || XREG(RX_DRM_HB + 1u) != DRM_LEN) return;
    sum = (uint8_t)(0x87u + 1u + DRM_LEN);
    changed = (XREG(TX_PACKET_EN) & TX_PACKET_DRM) ? 0u : 1u;
    for (i = 0u; i <= DRM_LEN; i++) {
        v = XREG(RX_DRM_PB + i);
        sum = (uint8_t)(sum + v);
        if (v != tx_drm[i]) changed = 1u;
        tx_drm[i] = v;
    }
    if (sum != 0u || !changed) return;
    packet_begin(TX_PACKET_DRM, 0x87, 1u, DRM_LEN);
    for (i = 0u; i <= DRM_LEN; i++) XREG(TX_PACKET_DATA) = tx_drm[i];
    XREG(TX_PACKET_EN) |= TX_PACKET_DRM;
}

void hdmitx_init(void) {
    tx_stale = 0u;                          /* settings_apply() may have set it, but nothing was passed on yet */
    run_table(init_table);
}

uint8_t hdmitx_has_monitor(void) {
    return tx_monitor;
}

#ifdef BOARD_MS2131
/*
 * The LED for a monitor on HDMI OUT is on P2.6, lit by a low pin. On boards with an MS7124 as the audio chip the
 * pin is an input instead: the plug detection of the 3.5 mm output, high with a plug in and low without one.
 * So it is never driven high: dark = an input, which an LED pulls up. If it reads low then, it is not an LED,
 * and is left alone until the next start. Where the codec answers, it is the LED for certain.
 */
#ifndef LED_LOW /* tests/hdmitx_test.c simulates the pin */
__sbit __at(0xA6) LED_OUT;   /* P2.6 */
__sbit __at(0xB6) LED_OUT_D; /* P3.6: 0 = P2.6 is an output */
#define LED_LOW()     do { LED_OUT = 0; LED_OUT_D = 0; } while (0)
#define LED_RELEASE() (LED_OUT_D = 1)
#define LED_LINE()    LED_OUT
#endif
#define LED_LOW_POLLS 250u          /* main loop passes in a row: the LED takes a while to pull the pin up */

void hdmitx_led_poll(void) {
    if (hdmitx_dbg_led_low == LED_LOW_POLLS) return;
    if (tx_monitor) {
        hdmitx_dbg_led_low = 0u;
        LED_LOW();
        return;
    }
    LED_RELEASE();
    if (codec_dbg_present || LED_LINE()) hdmitx_dbg_led_low = 0u;
    else hdmitx_dbg_led_low++;
}
#endif

/*
 * HDR off only takes things out of the EDID, so it needs no monitor: limit the EDID kept from
 * the last read again, or, if failed reads have overwritten that, the one the source has now.
 * Not while a read is filling hdmitx_edid.
 */
static void hdr_off_now(void) {
    if (!tx_held) {
        if (edid_live_source() != EDID_SRC_MONITOR) return; /* nothing of the monitor's is live */
        hdmirx_read_edid(0u, hdmitx_edid, 128u);
        hdmirx_read_edid(128u, &hdmitx_edid[128], 128u);
    }
    if (!hdmitx_limit_edid()) return;
    tx_held = 1u;
    tx_stale = 0u;
    edid_apply_monitor(hdmitx_edid);
}

/* Blank: a solid colour on HDMI OUT in place of the picture. Live only: a card always boots with its
 * output showing. The fill is what the link carries, so the colours are
 * in the format of the source. The fill colour is what the
 * transmitter sends while its picture mute (TX_MUTE_VIDEO) is set: the enable bit alone changes
 * nothing, and the mute alone gives black (checked on an MS2131, Dell G2724D).
 * TX_MUTE_AUDIO is taken to be the audio mute of HDMI OUT, which is NOT checked here: it is only
 * ever set together with the other, where the picture is gone anyway. */
#define TX_FILL_RGB     0xFB10u /* 3 bytes */
#define TX_FILL_EN      0xFB13u /* bit 0 */
static __xdata uint8_t tx_blank;            /* 0 = off, 1 black, 2 white, 3 red, 4 green, 5 blue */
static __xdata uint8_t tx_blank_mute;       /* 1 = no audio either while blanked */
static const __code uint8_t fill_rgb[5][3] = {
    { 0x00, 0x00, 0x00 }, { 0xFF, 0xFF, 0xFF }, { 0xFF, 0x00, 0x00 }, { 0x00, 0xFF, 0x00 }, { 0x00, 0x00, 0xFF }
};
/* The same as Cr, Y, Cb (BT.709). In 4:2:2 the first byte is both Cr and Cb: only black and white are
 * possible, and the colours are shown as black. The same in 4:2:0, where the order is Y, Y, Cb or Cr. */
static const __code uint8_t fill_ycc[5][3] = {
    { 0x80, 0x10, 0x80 }, { 0x80, 0xEB, 0x80 }, { 0xF0, 0x3F, 0x66 }, { 0x1A, 0xAD, 0x2A }, { 0x76, 0x20, 0xF0 }
};

/* starting = 1 from the output start, as its last step: it releases the two mutes (either
 * bit set = black output), or keeps them set for a blank, so that a restart of the output never shows
 * a live frame in between. An output that is off or still powering up keeps its mutes as they are:
 * the start comes through here again. */
static void blank_apply(uint8_t starting) {
    uint8_t m, i, c;

    if (tx_blank) {
        c = tx_blank - 1u;
        if ((tx_cs == HDMI_CS_YCBCR422 || tx_cs == HDMI_CS_YCBCR420) && c > 1u) c = 0u;
        for (i = 0u; i < 3u; i++) XREG(TX_FILL_RGB + i) = (tx_cs == HDMI_CS_RGB) ? fill_rgb[c][i] : fill_ycc[c][i];
        if (tx_cs == HDMI_CS_YCBCR420) XREG(TX_FILL_RGB) = fill_ycc[c][1];
        XREG(TX_FILL_EN) |= 0x01;
    } else {
        XREG(TX_FILL_EN) &= (uint8_t)~0x01;
    }
    if (!starting && hdmitx_dbg_out != OUT_ON) return;
    m = XREG(TX_MUTE) & (uint8_t)~(TX_MUTE_VIDEO | TX_MUTE_AUDIO);
    if (tx_blank) m |= tx_blank_mute ? (TX_MUTE_VIDEO | TX_MUTE_AUDIO) : TX_MUTE_VIDEO;
    XREG(TX_MUTE) = m;
}

void hdmitx_set_blank(uint8_t colour, uint8_t mute) {
    tx_blank = (colour > 5u) ? 1u : colour;
    tx_blank_mute = (tx_blank && mute) ? 1u : 0u;
    blank_apply(0u);
}

void hdmitx_set_hdr(uint8_t on) {
    on = on ? 1u : 0u;
    if (on != tx_hdr) {
        tx_hdr = on;
        tx_stale = 1u;
    }
    if (!tx_stale || tx_reading) return; /* a read in progress ends with the new setting */
    if (!on) hdr_off_now();
    if (tx_stale && tx_monitor) {
        /* Read the monitor's EDID again and pass it on, though it's the same monitor. Without
         * one, hdr on stays stale until the next read; sending the setting again tries again. */
        tx_tries = READ_TRIES;
        tx_retry = 1u;
    }
}

uint8_t hdmitx_get_hdr(void) {
    return tx_hdr;
}

static void start_burst(void) {
    XREG(TX_STAT_CLR) = 0x0C;
    XREG(TX_DDC_OFFSET) = tx_off;
    XREG(TX_DDC_OP) = 0x04;
    tx_polls = 0u;
}

void hdmitx_tick(void) {
    uint8_t now = XREG(TX_STAT) & 0x01;

    if (now == tx_monitor) {
        tx_hpd_cnt = 0u;
    } else if (++tx_hpd_cnt >= HPD_TICKS) {
        tx_hpd_cnt = 0u;
        tx_monitor = now;
        tx_reading = 0u;
        /* Unplugged: keep the last EDID (as stock does), so the source and a running capture
         * don't see a hot-plug when a monitor is switched off */
        tx_tries = now ? READ_TRIES : 0u;
        tx_retry = 1u;
    }
    if (tx_tries && !tx_reading && --tx_retry == 0u) {
        tx_tries--;
        tx_off = 0u;
        tx_held = 0u;
        tx_reading = 1u;
        start_burst();
    }
    out_tick();
    drm_tick();
}

static uint8_t checksums_ok(void) {
    uint8_t i = 0u, s0 = 0u, s1 = 0u;
    do {
        s0 = (uint8_t)(s0 + hdmitx_edid[i]);
        s1 = (uint8_t)(s1 + hdmitx_edid[(uint8_t)(i + 128u)]);
    } while (++i < 128u);
    return (s0 == 0u && (s1 == 0u || hdmitx_edid[126] == 0u)) ? 1u : 0u;
}

void hdmitx_poll(void) {
    uint8_t st, i;

    if (!tx_reading) return;
    st = XREG(TX_DDC_STAT) & 0x03;
    if (st == 0u && ++tx_polls < BURST_POLLS) return;

    if (st == 0x02u) {
        for (i = 0u; i < 8u; i++) hdmitx_edid[(uint8_t)(tx_off + i)] = XREG(TX_DDC_BUF + i);
        tx_off += 8u;
        if (tx_off != 0u) {
            start_burst();
            return;
        }
        if (checksums_ok()) {
            uint16_t crc = settings_crc16(0xFFFFu, hdmitx_edid, 255u);
            tx_reading = 0u;
            tx_tries = 0u;
            tx_dvi = hdmitx_edid[126] ? 0u : 1u;
            if (!hdmitx_limit_edid()) return;
            tx_held = 1u;
            /* Same monitor again (e.g. it woke up): don't make the source reconnect */
            if (crc != tx_crc || tx_stale || edid_live_source() != EDID_SRC_MONITOR) {
                tx_crc = crc;
                tx_stale = 0u;
                hdmitx_dbg_reads++;
                edid_apply_monitor(hdmitx_edid);
            }
            return;
        }
    }
    XREG(TX_STAT_CLR) = 0x0C;
    hdmitx_dbg_errors++;
    tx_reading = 0u;
    tx_retry = RETRY_TICKS;
    if (tx_stale && !tx_hdr) hdr_off_now(); /* hdr off came during this read: don't wait for a good one */
}

/* Detailed timing above 300 MHz: lower its pixel clock, which keeps the size and divides the
 * refresh rate (1440p144 becomes 1440p72, 4K60 becomes 4K30) */
static void limit_dtd(uint8_t at) {
    uint16_t clk = hdmitx_edid[at] | ((uint16_t)hdmitx_edid[(uint8_t)(at + 1u)] << 8);
    while (clk > TMDS_MAX_10KHZ) clk >>= 1;
    hdmitx_edid[at] = (uint8_t)clk;
    hdmitx_edid[(uint8_t)(at + 1u)] = (uint8_t)(clk >> 8);
}

/* CTA-861 modes that need more than 300 MHz */
static uint8_t vic_too_fast(uint8_t v) {
    if (v >= 129u && v <= 192u) return 0u;          /* VIC 1..64 with the "native" flag */
    if (v >= 114u) return 1u;                       /* 4K48, 4K100/120, 5K, 8K */
    if (v == 91u || v == 92u) return 1u;            /* 2560x1080p100/120 */
    return (v >= 96u && v <= 107u && (uint8_t)(v - 96u) % 5u < 2u) ? 1u : 0u; /* 4K50/60 */
}

#ifdef BOARD_MS2130S
/* 3840x2160 and 4096x2160 at 60 and 50 Hz, as in the built-in EDID */
static const __code uint8_t vic_420[4] = { 97u, 96u, 102u, 101u };

/* What the monitor takes as 4:2:0: video data block (tag 2), or extended tag 14 = modes only as 4:2:0,
 * 15 = map of the listed modes that can also be 4:2:0 (no map = all) */
/* The capability map only counts after the video data block it refers to. With the map first, 4K60 is not offered. */
static void note_420(uint8_t kind, uint8_t p, uint8_t n) {
    uint8_t i, k, at;

    for (k = 0u; k < 4u; k++) {
        if (kind == 15u) {
            at = tx_svd_at[k];
            if (at == 0xFFu) continue;
            i = (uint8_t)(at >> 3) + 1u;
            if (n == 1u || (i < n && (hdmitx_edid[(uint8_t)(p + i)] & (uint8_t)(1u << (at & 7u))))) tx_420 |= (uint8_t)(1u << k);
            continue;
        }
        for (i = (kind == 14u) ? 1u : 0u; i < n; i++) {
            if (hdmitx_edid[(uint8_t)(p + i)] != vic_420[k]) continue;
            if (kind == 14u) tx_420 |= (uint8_t)(1u << k);
            else tx_svd_at[k] = (uint8_t)(tx_svds + i);
        }
    }
    if (kind == 2u) tx_svds += n;
}
#endif

/*
 * Data block at r (n payload bytes): edit it, and return the payload bytes to keep or 0xFF to
 * drop the block.
 *   - audio: one block with one format, 2-channel LPCM at 32 / 44.1 / 48 kHz, 16-bit, as the
 *     built-in EDID has: what the capture side takes. The basic audio flag alone isn't enough
 *     for every source (Linux on Intel graphics sends no sound without a format listed).
 *   - speakers: dropped, 2 channels need no speaker list
 *   - 4:2:0 modes (MS2131S): 4K60 and 4K50 fit into 300 MHz as 4:2:0. hdmitx_limit_edid() lists them again
 *   - HDMI 2.x, VRR and Dolby Vision blocks: beyond the 300 MHz link or the capture side
 *   - HDR static metadata and 10-bit deep colour: only with hdmitx_set_hdr(1). The transmitter
 *     then passes on the source's DRM InfoFrame, but the capture gets the HDR video as it is
 *     (washed out), so it's off by default and dropped as stock does. HDR10+ / Dolby Vision
 *     blocks are always dropped.
 */
static uint8_t limit_block(uint8_t r, uint8_t n) {
    uint8_t tag = hdmitx_edid[r] >> 5;
    uint8_t p = (uint8_t)(r + 1u), i, k;

    if (tag == 1u && n >= 3u && !tx_sad) {
        hdmitx_edid[p] = SAD_0;
        hdmitx_edid[(uint8_t)(p + 1u)] = SAD_1;
        hdmitx_edid[(uint8_t)(p + 2u)] = SAD_2;
        tx_sad = 1u;
        return 3u;
    }
#ifdef BOARD_MS2130S
    if (tag == 2u) note_420(2u, p, n);
    if (tag == 7u && n && (hdmitx_edid[p] == 14u || hdmitx_edid[p] == 15u)) note_420(hdmitx_edid[p], p, n);
#endif
    if (tag == 2u) {
        for (i = 0u, k = 0u; i < n; i++) {
            uint8_t v = hdmitx_edid[(uint8_t)(p + i)];
            if (!vic_too_fast(v)) hdmitx_edid[(uint8_t)(p + k++)] = v;
        }
        return k ? k : 0xFFu;                      /* none left: no empty block */
    }
    if (tag == 3u && n >= 5u && hdmitx_edid[p] == 0x03 && hdmitx_edid[(uint8_t)(p + 1u)] == 0x0C) {
        /* Deep colour: none, or with HDR on 10-bit (DC_30, DC_Y444 for 4:4:4), as HDR10 wants.
         * The 300 MHz cap below keeps a source at 8 bits where 10 needs more (1440p60). */
        if (n >= 6u) hdmitx_edid[(uint8_t)(p + 5u)] &= tx_hdr ? 0x9F : 0x87;
        if (n >= 7u && hdmitx_edid[(uint8_t)(p + 6u)] > TMDS_MAX_5MHZ) hdmitx_edid[(uint8_t)(p + 6u)] = TMDS_MAX_5MHZ;
        return n;
    }
    if (tag == 7u && (hdmitx_edid[p] == 0u || hdmitx_edid[p] == 5u)) return n; /* video capability, colorimetry */
    if (tag == 7u && hdmitx_edid[p] == 6u && tx_hdr) return n;                  /* HDR static metadata */
    return 0xFFu;
}

/* Extension block for a monitor whose own we don't have: a DVI monitor, or the CTA block comes after the
 * two blocks we read. Without one the source sends DVI and no sound, so the capture would be silent too.
 * hdmitx_limit_edid() adds the audio block. */
static const __code uint8_t plain_cta[] = {
    0x02, 0x03, 4u + 8u + 3u, 0xC0,             /* basic audio, IT timings underscanned, RGB only */
    0x67, 0x03, 0x0C, 0x00, 0x10, 0x00, 0x00, 165u / 5u, /* HDMI 1.4, 165 MHz: single link DVI */
    0xE2, 0x00, 0x4A                            /* RGB range selectable, underscanned */
};

/* Data blocks end at d, the timings after them at w: move the timings up for n more bytes. 0 = no room */
static uint8_t make_room(uint8_t d, uint8_t w, uint8_t n) {
    if (w > (uint8_t)(255u - n)) return 0u;
    for (; w > d; w--) hdmitx_edid[(uint8_t)(w - 1u + n)] = hdmitx_edid[(uint8_t)(w - 1u)];
    return 1u;
}

uint8_t hdmitx_limit_edid(void) {
    uint8_t r, w, i, n, k, end, d;

    if (hdmitx_edid[0] != 0x00 || hdmitx_edid[1] != 0xFF || hdmitx_edid[7] != 0x00) return 0u;
    for (i = 54u; i < 126u; i += 18u) limit_dtd(i);

    end = (uint8_t)(128u + hdmitx_edid[130]);
    if (hdmitx_edid[126] == 0u || hdmitx_edid[128] != 0x02 || end < 132u || end == 255u) {
        for (i = 0u; i < 128u; i++) hdmitx_edid[(uint8_t)(128u + i)] = (i < sizeof(plain_cta)) ? plain_cta[i] : 0u;
        end = (uint8_t)(128u + sizeof(plain_cta));
        /* A source keeps to 165 MHz for a DVI display, but not for an HDMI one: the block has to say so */
        if (!tx_dvi) hdmitx_edid[139] = TMDS_MAX_5MHZ;
    }
    hdmitx_edid[126] = 1u;
    hdmitx_edid[131] |= 0x40; /* basic audio, for the capture and the 3.5 mm jack */

    /* Both lists only ever shrink, so they can be packed in place */
    tx_sad = 0u;
#ifdef BOARD_MS2130S
    tx_420 = 0u;
    tx_svds = 0u;
    for (i = 0u; i < 4u; i++) tx_svd_at[i] = 0xFFu;
#endif
    for (r = 132u, w = 132u; r < end; r = (uint8_t)(r + n + 1u)) {
        n = hdmitx_edid[r] & 0x1F;
        if (n >= (uint8_t)(end - r)) break;
        k = limit_block(r, n);
        if (k == 0xFFu) continue;
        hdmitx_edid[w++] = (uint8_t)((hdmitx_edid[r] & 0xE0) | k);
        for (i = 1u; i <= k; i++) hdmitx_edid[w++] = hdmitx_edid[(uint8_t)(r + i)];
    }
    d = w;
    for (r = end; r <= 237u && (hdmitx_edid[r] | hdmitx_edid[(uint8_t)(r + 1u)]) != 0u; r += 18u) {
        limit_dtd(r);
        for (i = 0u; i < 18u; i++) hdmitx_edid[w++] = hdmitx_edid[(uint8_t)(r + i)];
    }
    if (!tx_sad && make_room(d, w, 4u)) {
        /* A monitor without an audio block (no speakers): add the one above after the others,
         * moving the timings up. If they fill the block, the basic audio flag has to do. */
        hdmitx_edid[d] = 0x23;
        hdmitx_edid[(uint8_t)(d + 1u)] = SAD_0;
        hdmitx_edid[(uint8_t)(d + 2u)] = SAD_1;
        hdmitx_edid[(uint8_t)(d + 3u)] = SAD_2;
        d += 4u;
        w += 4u;
    }
#ifdef BOARD_MS2130S
    for (i = 0u, n = 0u; i < 4u; i++) n += (tx_420 >> i) & 1u;
    if (n && make_room(d, w, n + 2u)) {
        w += n + 2u;
        hdmitx_edid[d++] = 0xE1u + n;
        hdmitx_edid[d++] = 14u;
        for (i = 0u; i < 4u; i++) if (tx_420 & (uint8_t)(1u << i)) hdmitx_edid[d++] = vic_420[i];
    }
#endif
    hdmitx_edid[130] = (uint8_t)(d - 128u);
    while (w < 255u) hdmitx_edid[w++] = 0u;
    return 1u;
}
