/* SPDX-License-Identifier: MIT */
#include "hdmitx.h"
#include "hw.h"
#include "edid.h"
#include "hdmirx.h"
#include "ms2130_regs.h"
#include "settings.h"

/*
 * The MS2131's HDMI transmitter. Its DDC master is laid out like the Synopsys DesignWare HDMI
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

#define TX_PACKET_EN    0xFB0Eu /* bit 6 = AVI InfoFrame, bit 5 = audio InfoFrame, bit 2 = DRM */
#define TX_PACKET       0xFB09u /* version, type, length */
#define TX_PACKET_DATA  0xFB0Du /* checksum, then the payload, all written here */
#define TX_PACKET_DRM   0x04u   /* TX_PACKET_EN bit for the DRM (HDR) InfoFrame, as libre213x's
                                   notes give it for the MS2131 / MS2131S */

/* The DRM InfoFrame (CTA-861 type 0x87) the receiver got last. Seen on an MS2131: a KDE HDR
 * desktop filled it in and set RX_PKT_STS bit 30; both stay after HDR is switched off. */
#define RX_DRM_HB       0xE4C0u /* version, length */
#define RX_DRM_PB       0xE4C4u /* PB0 (checksum), PB1 (EOTF), PB2 .. PB26 */
#define RX_PKT_STS      0xEF80u /* packet decoder interrupt status, bit 30 = DRM InfoFrame */
#define RX_PKT_CLR      0xEF88u /* write 1 to clear */
#define RX_EVT_STS      0xEFE0u /* receiver interrupt status, bit 6 = the TMDS clock changed */
#define RX_EVT_CLR      0xEFE8u /* write 1 to clear */
#define RX_EVT_CLK      0x40u
#define CLK_QUIET_TICKS 5u      /* ~0.5 s without another change before the output restarts */
#define DRM_LEN         26u
#define DRM_TICKS       6u      /* ~0.6 s without one = the source stopped sending HDR */

/* TEST (LLDV): the Dolby Vision VSIF (CTA-861 type 0x81, OUI 00-D0-46), passed on like the DRM
 * InfoFrame. Receiver side as EvoSems measured it on an MS2130S (#32): the OUI (PB1..PB3), the
 * checksum (PB0) and the length (bits 4:0) at 0xE3E0, PB4.. from 0xE368, RX_PKT_STS bit 15 set
 * while fresh ones arrive; the registers keep the last one after the source stops. Transmitter
 * side from libre213x's notes: a vendor InfoFrame goes through the same packet window, enabled by
 * 0xFB0F bit 0. Checked on an MS2131 with a Vizio P65-F1: a Dolby one sent this way switches the TV
 * to Dolby Vision, and the TV stays there when the InfoFrame just stops. An HDMI 1.4 one in its
 * place takes it back to normal, so that is sent for a while before the slot goes off. */
#define RX_VSI_HB       0xE3E0u /* OUI, checksum, length */
#define RX_VSI_PB       0xE368u /* PB4 .. PB27 */
#define TX_VSIF_EN      0xFB0Fu /* bit 0 */
#define VSIF_MAX        27u
#define VSIF_OFF_TICKS  30u     /* ~3 s of the HDMI 1.4 one after Dolby Vision ends */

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

__xdata uint8_t hdmitx_edid[256];
__xdata uint8_t hdmitx_dbg_reads;
__xdata uint8_t hdmitx_dbg_errors;

static __xdata uint8_t  tx_monitor;
static __xdata uint8_t  tx_hpd_cnt;
static __xdata uint8_t  tx_reading;  /* an EDID read is in progress */
static __xdata uint8_t  tx_off;      /* offset of the burst in flight */
static __xdata uint8_t  tx_tries;    /* attempts left, 0 = nothing to do */
static __xdata uint8_t  tx_retry;    /* ticks until the next attempt */
static __xdata uint16_t tx_polls;
__xdata uint8_t hdmitx_dbg_out;
__xdata uint8_t hdmitx_dbg_starts;
__xdata uint8_t hdmitx_dbg_resyncs;
static __xdata uint8_t tx_clk_wait;

static __xdata uint16_t tx_clk;      /* TMDS rate (raw CKM count), colour space, depth and AVI */
static __xdata uint8_t  tx_cs;       /* checksum the transmitter was started with */
static __xdata uint8_t  tx_bpc;
static __xdata uint8_t  tx_avi;

static __xdata uint16_t tx_crc;      /* CRC-16 of the monitor EDID last passed on */
static __xdata uint8_t  tx_sad;      /* hdmitx_limit_edid(): the audio block is written */
static __xdata uint8_t  tx_hdr;      /* 1 = pass the monitor's HDR support on to the source */
static __xdata uint8_t  tx_stale;    /* the EDID passed on was made with the other tx_hdr */
static __xdata uint8_t  tx_held;     /* hdmitx_edid holds the monitor's EDID, limited */
static __xdata uint8_t  tx_drm[DRM_LEN + 1u]; /* PB0..PB26 of the last DRM InfoFrame read */
static __xdata uint8_t  rx_drm_left; /* ticks the last DRM InfoFrame still counts */
static __xdata uint8_t  tx_vsif[VSIF_MAX + 1u]; /* PB0..PB27 of the last Dolby VSIF read */
static __xdata uint8_t  rx_vsif_left;
static __xdata uint8_t  tx_vsif_off; /* ticks the HDMI 1.4 VSIF still has to go out; full = Dolby is on */

/*
 * Register sequences. From the order and the values the
 * stock firmware uses. Checked over HID on an MS2131: with the transmitter off and these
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
    REG_CLR(TX_VSIF_EN,        0x01),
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
    REG_CLR(0xFB07,            0x02), /* picture on: either bit set = black output */
    REG_CLR(0xFB07,            0x04),
    REG_END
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

/* Pass on the source's AVI InfoFrame as it is (payload bytes in order, for the read latch), and
 * send one for 2-channel audio. A DVI source sends none, so the monitor gets DVI too. */
static void send_infoframes(void) {
    uint8_t i, ver = XREG(HDMI_PDEC_AVI_HB) & 0x7F;

    tx_avi = XREG(HDMI_PDEC_AVI_HB + 2u);
    if (ver == 0u) {
        XREG(TX_PACKET_EN) &= (uint8_t)~0x60;
        XREG(0xFB03) |= 0x01;
        return;
    }
    XREG(0xFB03) &= (uint8_t)~0x01;
    packet_begin(0x40, 0x82, ver, 13u);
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
    if ((XREG(RX_EVT_STS) & RX_EVT_CLK) == 0u) return 0u;
    XREG(RX_EVT_CLR) = RX_EVT_CLK;
    XREG(RX_EVT_CLR + 1u) = 0u;
    XREG(RX_EVT_CLR + 2u) = 0u;
    XREG(RX_EVT_CLR + 3u) = 0u;                   /* the last byte writes the word */
    return 1u;
}

/* Run the output: one step per tick, so that the PHY gets its 10 ms between off and on */
static void out_tick(void) {
    uint16_t clk = hdmirx_get_clk_raw();
    uint8_t cs = hdmirx_get_colorspace();
    uint8_t bpc = hdmirx_get_bpc();
    uint8_t want = (tx_monitor && hdmirx_is_locked() && clk <= CLK_MAX) ? 1u : 0u;

    if (hdmitx_dbg_out != OUT_OFF) {
        /* Input lost, monitor gone, or a new mode (3 MHz covers the jitter of the count) */
        if (!want || cs != tx_cs || bpc != tx_bpc || (uint16_t)(clk - tx_clk + 512u) > 1024u) {
            run_table(off_table);
            hdmitx_dbg_out = OUT_OFF;
        } else if (hdmitx_dbg_out == OUT_POWERING) {
            run_table(run_ops);
            send_infoframes();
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
        } else if (XREG(HDMI_PDEC_AVI_HB) != 0u
                   && (XREG(HDMI_PDEC_AVI_HB + 2u) != tx_avi || (XREG(0xFB03) & 0x01))) {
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
    /* Colour format in and out of the video path, 2 bits each: 0 = RGB, 1 = 4:4:4, 2 = 4:2:2.
     * 4:2:0 goes through as RGB: two pixels per clock on the same three channels (checked with
     * 4K60 at 297 MHz) */
    XREG(0xF03C) = (cs == HDMI_CS_YCBCR422) ? 0x0A : (cs == HDMI_CS_YCBCR444) ? 0x05 : 0x00;
    XREG(0xFB08) = (uint8_t)((XREG(0xFB08) & 0xF8) | ((bpc == 10u) ? 0x05 : (bpc == 12u) ? 0x06 : 0x00));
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
/* 1 = a packet of this kind came in since the last look (RX_PKT_STS byte i, bit); clears it */
static uint8_t rx_fresh(uint8_t i, uint8_t bit) {
    uint8_t k;

    (void)XREG(RX_PKT_STS);                       /* byte 0 latches the word */
    if (!(XREG(RX_PKT_STS + i) & bit)) return 0u;
    for (k = 0u; k < 4u; k++) XREG(RX_PKT_CLR + k) = (k == i) ? bit : 0u; /* the last byte writes the word */
    return 1u;
}

static void drm_tick(void) {
    uint8_t i, v, sum, changed;

    if (rx_fresh(3u, 0x40u)) {
        rx_drm_left = DRM_TICKS;
    } else if (rx_drm_left != 0u) {
        rx_drm_left--;
    }
    if (hdmitx_dbg_out != OUT_ON) rx_drm_left = 0u;
    if (rx_drm_left == 0u || (XREG(0xFB03) & 0x01)) {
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

static void vsif_begin(uint8_t len) {
    XREG(TX_VSIF_EN) &= (uint8_t)~0x01u;
    XREG(TX_PACKET) = 1u;
    XREG(TX_PACKET + 1u) = 0x81u;
    XREG(TX_PACKET + 2u) = len;
}

/* HDMI 1.4 VSIF without a video format: checksum, OUI 00-0C-03, 0 */
static const __code uint8_t vsif_plain[5] = { 0x6B, 0x03, 0x0C, 0x00, 0x00 };

/* No Dolby Vision (any more): the plain VSIF for a while if the monitor was told Dolby, then none.
 * It waits for the output, as the source often changes the mode at the same moment. */
static void vsif_end(void) {
    uint8_t i;

    if (tx_vsif_off == 0u || hdmitx_dbg_out != OUT_ON || (XREG(0xFB03) & 0x01)) {
        XREG(TX_VSIF_EN) &= (uint8_t)~0x01u;      /* done, no output, or a DVI one */
        return;
    }
    if (tx_vsif_off == VSIF_OFF_TICKS || !(XREG(TX_VSIF_EN) & 0x01u)) {
        vsif_begin(4u);
        for (i = 0u; i < 5u; i++) XREG(TX_PACKET_DATA) = vsif_plain[i];
        XREG(TX_VSIF_EN) |= 0x01u;
    }
    tx_vsif_off--;
}

/* TEST (LLDV): the same for a Dolby Vision VSIF. Only a fresh Dolby one keeps it going: the
 * receiver has one VSIF slot, so another vendor's (HDMI 1.4, HDMI Forum) can be in it for a while,
 * and then the last Dolby one stays on. */
static void vsif_tick(void) {
    uint8_t i, v, sum, changed, len = XREG(RX_VSI_HB + 4u) & 0x1Fu;
    uint8_t dolby = (len >= 4u && len <= VSIF_MAX && XREG(RX_VSI_HB) == 0x46u && XREG(RX_VSI_HB + 1u) == 0xD0u
                     && XREG(RX_VSI_HB + 2u) == 0x00u) ? 1u : 0u;

    if (rx_fresh(1u, 0x80u) && dolby) {
        rx_vsif_left = DRM_TICKS;
    } else if (rx_vsif_left != 0u) {
        rx_vsif_left--;
    }
    if (hdmitx_dbg_out != OUT_ON) rx_vsif_left = 0u;
    if (rx_vsif_left == 0u || (XREG(0xFB03) & 0x01)) {
        vsif_end();
        return;
    }
    if (!dolby) return;
    sum = (uint8_t)(0x81u + 1u + len);
    changed = ((XREG(TX_VSIF_EN) & 0x01u) && tx_vsif_off == VSIF_OFF_TICKS) ? 0u : 1u;
    (void)XREG(RX_VSI_HB);                        /* the checksum below is byte 3: load the latch */
    for (i = 0u; i <= len; i++) {
        v = (i == 0u) ? XREG(RX_VSI_HB + 3u) : (i < 4u) ? XREG(RX_VSI_HB + i - 1u) : XREG(RX_VSI_PB + i - 4u);
        sum = (uint8_t)(sum + v);
        if (v != tx_vsif[i]) changed = 1u;
        tx_vsif[i] = v;
    }
    if (sum != 0u || !changed) return;
    vsif_begin(len);
    for (i = 0u; i <= len; i++) XREG(TX_PACKET_DATA) = tx_vsif[i];
    XREG(TX_VSIF_EN) |= 0x01u;
    tx_vsif_off = VSIF_OFF_TICKS;
}

void hdmitx_init(void) {
    tx_monitor = 0u;
    tx_hpd_cnt = 0u;
    tx_reading = 0u;
    tx_tries = 0u;
    tx_stale = 0u;
    tx_held = 0u;
    hdmitx_dbg_reads = 0u;
    hdmitx_dbg_errors = 0u;

    hdmitx_dbg_out = OUT_OFF;
    hdmitx_dbg_starts = 0u;
    hdmitx_dbg_resyncs = 0u;
    tx_clk_wait = 0u;
    rx_vsif_left = 0u;
    tx_vsif_off = 0u;
    run_table(init_table);
}

uint8_t hdmitx_has_monitor(void) {
    return tx_monitor;
}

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
    vsif_tick();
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

/*
 * Data block at r (n payload bytes): edit it, and return the payload bytes to keep or 0xFF to
 * drop the block.
 *   - audio: one block with one format, 2-channel LPCM at 32 / 44.1 / 48 kHz, 16-bit, as the
 *     built-in EDID has: what the capture side takes. The basic audio flag alone isn't enough
 *     for every source (Linux on Intel graphics sends no sound without a format listed).
 *   - speakers: dropped, 2 channels need no speaker list
 *   - HDMI 2.x, 4:2:0, VRR and Dolby Vision blocks: beyond the 300 MHz link or the capture side
 *   - HDR static metadata and 10-bit deep colour: only with hdmitx_set_hdr(1). The transmitter
 *     then passes on the source's DRM InfoFrame, but the capture gets the HDR video as it is
 *     (washed out), so it's off by default and dropped as stock does. HDR10+ blocks are always
 *     dropped.
 *   - TEST (LLDV): the Dolby Vision block goes through with hdr on too, so a source can pick
 *     low-latency Dolby Vision, and the output passes the Dolby InfoFrame on (vsif_tick()).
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
    if (tag == 2u) {
        for (i = 0u, k = 0u; i < n; i++) {
            uint8_t v = hdmitx_edid[(uint8_t)(p + i)];
            if (!vic_too_fast(v)) hdmitx_edid[(uint8_t)(p + k++)] = v;
        }
        return k;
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
    if (tag == 7u && hdmitx_edid[p] == 1u && n >= 4u && tx_hdr && hdmitx_edid[(uint8_t)(p + 1u)] == 0x46
        && hdmitx_edid[(uint8_t)(p + 2u)] == 0xD0 && hdmitx_edid[(uint8_t)(p + 3u)] == 0x00) return n; /* Dolby Vision */
    return 0xFFu;
}

uint8_t hdmitx_limit_edid(void) {
    uint8_t r, w, i, n, k, end, d;

    if (hdmitx_edid[0] != 0x00 || hdmitx_edid[1] != 0xFF || hdmitx_edid[7] != 0x00) return 0u;
    for (i = 54u; i < 126u; i += 18u) limit_dtd(i);

    end = (uint8_t)(128u + hdmitx_edid[130]);
    if (hdmitx_edid[126] == 0u || hdmitx_edid[128] != 0x02 || end < 132u || end == 255u) {
        hdmitx_edid[126] = 0u; /* DVI monitor, or an extension we don't know: base block only */
        return 1u;
    }
    hdmitx_edid[126] = 1u;
    hdmitx_edid[131] |= 0x40; /* basic audio, for the capture and the 3.5 mm jack */

    /* Both lists only ever shrink, so they can be packed in place */
    tx_sad = 0u;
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
    if (!tx_sad && w <= 251u) {
        /* A monitor without an audio block (no speakers): add the one above after the others,
         * moving the timings up. If they fill the block, the basic audio flag has to do. */
        for (r = w; r > d; r--) hdmitx_edid[(uint8_t)(r + 3u)] = hdmitx_edid[(uint8_t)(r - 1u)];
        hdmitx_edid[d] = 0x23;
        hdmitx_edid[(uint8_t)(d + 1u)] = SAD_0;
        hdmitx_edid[(uint8_t)(d + 2u)] = SAD_1;
        hdmitx_edid[(uint8_t)(d + 3u)] = SAD_2;
        d += 4u;
        w += 4u;
    }
    hdmitx_edid[130] = (uint8_t)(d - 128u);
    while (w < 255u) hdmitx_edid[w++] = 0u;
    return 1u;
}
