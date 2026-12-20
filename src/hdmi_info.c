/* SPDX-License-Identifier: MIT */
#include "hdmirx.h"
#include "ms2130_regs.h"

/*
 * AVI InfoFrame (0xE3A4 = PB1..PB4): colour space Y1:Y0 (PB1 bits 6:5), RGB quantization
 * Q1:Q0 (PB3 bits 3:2) and VIC (PB4). Sets hdmi_dbg_avi_* and returns the colour space.
 */
__xdata uint8_t hdmi_dbg_avi_q;    /* raw AVI Q1:Q0 (0 default, 1 limited, 2 full; 0xFF = DVI, no AVI) */
__xdata uint8_t hdmi_dbg_avi_vic;  /* AVI VIC (0 = IT / PC timing) */

uint8_t hdmirx_read_avi(void) {
    uint32_t pb;
    uint32_t hb = dwc_hdmi_read32(HDMI_PDEC_AVI_HB);
    /* DVI sources transmit no AVI InfoFrames -> RGB (full range, PC convention) */
    if ((hb & 0x00001FFFuL) == 0uL) {
        hdmi_dbg_avi_q = 0xFFu;
        hdmi_dbg_avi_vic = 0u;
        return HDMI_CS_RGB;
    }
    pb = dwc_hdmi_read32(HDMI_PDEC_AVI_PB);
    hdmi_dbg_avi_q = (uint8_t)((pb >> 18) & 0x03uL);
    hdmi_dbg_avi_vic = (uint8_t)((pb >> 24) & 0x7FuL);
    return (uint8_t)((pb >> 5) & 0x03uL);
}

/*
 * RGB quantization range of the input (CTA-861): an explicit Q wins; with Q = 0 (default,
 * what sources send unless the EDID sets QS) CE timings (any VIC except 1 = 640x480) are
 * limited range and IT timings (VIC 0, DVI) are full range.
 */
uint8_t hdmirx_rgb_full_range(void) {
    if (hdmi_dbg_avi_q == 0xFFu) return 1u;
    if (hdmi_dbg_avi_q == 1u) return 0u;
    if (hdmi_dbg_avi_q == 2u) return 1u;
    return (hdmi_dbg_avi_vic > 1u) ? 0u : 1u;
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
uint8_t hdmirx_read_dc(void) {
    uint8_t m = (uint8_t)(dwc_hdmi_read32(HDMI_STS) >> 28);
    return (m >= 5u && m <= 7u) ? (uint8_t)(m - 4u) : 0u; /* 0 / 4 = no GCP / 24 bpp */
}
