/* SPDX-License-Identifier: MIT */
#include "audio.h"
#include "dwc3.h"
#include "usb_hid.h"
#include "ms2130_regs.h"

#define XREG(addr) (*((volatile __xdata uint8_t *)(addr)))

static __xdata uint8_t  audio_muted = 0;
static __xdata uint8_t  audio_streaming = 0;
static __xdata uint32_t audio_last_rate = 48000uL;
static __xdata uint8_t  audio_vol_db = 0u;      /* attenuation in dB, 0..40 */
static __xdata uint8_t  aud_wedge_ticks = 0u;
static __xdata uint8_t  aud_recover_holdoff = 0u;
static __xdata uint8_t  aud_health = 0u;
__xdata uint8_t aud_dbg_recovers = 0u;          /* RX audio FIFO wedge recoveries */

/* 0xF0A3 gain for 0..40 dB attenuation: round(256 * 10^(-dB/20)), 0 dB = 0xFF (unity) */
static const __code uint8_t audio_vol_gain[41] = {
    255, 228, 203, 181, 162, 144, 128, 114, 102, 91,
    81, 72, 64, 57, 51, 46, 41, 36, 32, 29,
    26, 23, 20, 18, 16, 14, 13, 11, 10, 9,
    8, 7, 6, 6, 5, 5, 4, 4, 3, 3, 3
};

static uint32_t read_hdmi32(uint16_t addr) {
    return ((uint32_t)XREG(addr + 0u))
         | ((uint32_t)XREG(addr + 1u) << 8)
         | ((uint32_t)XREG(addr + 2u) << 16)
         | ((uint32_t)XREG(addr + 3u) << 24);
}

static void write_hdmi32(uint16_t addr, uint32_t val) {
    XREG(addr + 0u) = (uint8_t)(val & 0xFFu);
    XREG(addr + 1u) = (uint8_t)((val >> 8) & 0xFFu);
    XREG(addr + 2u) = (uint8_t)((val >> 16) & 0xFFu);
    XREG(addr + 3u) = (uint8_t)((val >> 24) & 0xFFu);
}

static void mod_hdmi32(uint16_t addr, uint32_t mask, uint32_t val) {
    uint32_t r = read_hdmi32(addr);
    r = (r & ~mask) | (val & mask);
    write_hdmi32(addr, r);
}

static void delay_ms_approx(uint8_t ms) {
    while (ms--) {
        usb_hid_poll();
        for (uint16_t i = 0; i < 4000u; i++) {
            __asm nop __endasm;
        }
    }
}

/*
 * Program MS2130 hardware audio resampler (0xF841..0xF847).
 * Writes input rate (e.g. 48,000 Hz = 0x00BB80) to 0xF842..0xF844 and
 * 192,000 (0x02EE00 = 48 kHz * 4 B/frame) to 0xF845..0xF847.
 */
static void audio_asrc_configure(uint32_t in_rate_hz) {
    const uint32_t out_rate = 192000uL; /* 0x02EE00 = 48 kHz * 4 B/frame */

    XREG(REG_ASRC_IN_RATE + 0u) = (uint8_t)(in_rate_hz & 0xFFu);
    XREG(REG_ASRC_IN_RATE + 1u) = (uint8_t)((in_rate_hz >> 8) & 0xFFu);
    XREG(REG_ASRC_IN_RATE + 2u) = (uint8_t)((in_rate_hz >> 16) & 0xFFu);

    XREG(REG_ASRC_OUT_RATE + 0u) = (uint8_t)(out_rate & 0xFFu);
    XREG(REG_ASRC_OUT_RATE + 1u) = (uint8_t)((out_rate >> 8) & 0xFFu);
    XREG(REG_ASRC_OUT_RATE + 2u) = (uint8_t)((out_rate >> 16) & 0xFFu);

    if (in_rate_hz == out_rate) {
        XREG(REG_ASRC_CTRL) |= 0x08u; /* bypass */
    } else {
        XREG(REG_ASRC_CTRL) = (XREG(REG_ASRC_CTRL) | 0x01u) & (uint8_t)~0x08u; /* ASRC active */
    }
}

static uint32_t audio_detect_hdmi_rate(void) {
    uint32_t cts = read_hdmi32(HDMI_PDEC_ACR_CTS) & 0x000FFFFFuL;
    uint32_t n   = read_hdmi32(HDMI_PDEC_ACR_N) & 0x000FFFFFuL;
    uint32_t ckm = read_hdmi32(HDMI_CKM_RESULT);
    uint32_t clk_rate = ckm & 0xFFFFuL;
    uint32_t tmds_khz;
    uint32_t cts_div16;
    uint32_t fs_hz;

    if (cts < 1000uL || n < 100uL || clk_rate < 800uL) {
        return 48000uL;
    }

    /*
     * Overflow-safe 32-bit HDMI ACR formula:
     *   tmds_khz = (clk_rate * 375) >> 6        (<= 300,000)
     *   fs_hz = (tmds_khz * 1000 * N) / (128 * CTS)
     *         = (((tmds_khz * 125) / (CTS >> 4)) * N) >> 8
     */
    tmds_khz  = (clk_rate * 375uL) >> 6;
    cts_div16 = cts >> 4;
    fs_hz     = (((tmds_khz * 125uL) / cts_div16) * n) >> 8;

    if (fs_hz < 38000uL)       return 32000uL;
    else if (fs_hz < 46000uL)  return 44100uL;
    else if (fs_hz < 68000uL)  return 48000uL;
    else if (fs_hz < 92000uL)  return 88200uL;
    else if (fs_hz < 136000uL) return 96000uL;
    else if (fs_hz < 184000uL) return 176400uL;
    else                       return 192000uL;
}

void audio_init(void) {
    audio_muted = 0u;
    audio_streaming = 0u;

    /* 1. Initialize MS2130 audio I2S/FIFO bridge (0xF0A0..0xF0B6) */
    XREG(0xF0B1) |= 0xF3;
    XREG(0xF0B2)  = 0x0F;
    XREG(0xF0B3)  = 0x00;
    XREG(0xF0B4)  = 0xFF;
    XREG(0xF0B5)  = 0x1F;
    XREG(0xF0B6)  = 0xDF;
    XREG(0xF0B1) &= (uint8_t)~0x02;
    XREG(0xF0B0) |= 0x01;

    XREG(0xF0A0)  = 0x09;
    XREG(0xF0A1)  = 0x80;
    XREG(0xF0A2)  = 0x08;  /* bit 3 must stay set (0 = silent) */
    XREG(REG_AUD_GAIN) = audio_vol_gain[audio_vol_db]; /* 0xFF = unity, 0 = silent */
    XREG(0xF0A4)  = 0x08;
    XREG(0xF0A5)  = 0x00;

    /* 2. Enable audio clocks & HDMI->USB audio routing */
    XREG(0xF00D) |= 0x04;
    XREG(0xF061) |= 0x40;
    XREG(0xF098) |= 0x11;
    XREG(0xF084)  = 0x40;
    XREG(0xF085)  = 0x71;
    XREG(0xF086)  = 0x02;

    /* 3. Stop hardware audio packetizer and zero ping-pong SRAM 0xF000..0xF3FF */
    XREG(REG_AUD_PKT_CTRL) = AUD_PKT_STOP;
    for (uint16_t off = 0; off < 0x0400u; off += 4u) {
        dwc3_mem_write32((uint16_t)(DWC3_DMA_AUDIO_BUF + off), 0uL);
    }

    /* 4. Configure default 48 kHz HDMI audio -> 48 kHz UAC ASRC */
    audio_asrc_configure(48000uL);
}

void audio_on_hdmi_lock(void) {
    uint32_t rate;

    /* Mute HDMI RX audio during FIFO reset pulse to prevent clicks/pops on mode switches.
     * Keep the MS2130 ASRC (0xF841), I2S bridge (0xF0B1), and 0xF100 packetizer running
     * continuously so DWC3 Isoch IN EP 5 never starves or loses TRB ring phase. */
    mod_hdmi32(HDMI_AUD_MUTE_CTRL, HDMI_AUD_MUTE_MASK, HDMI_AUD_MUTE_MASK);

    /* Pulse HDMI RX audio FIFO reset & enable audio wrapper clock */
    mod_hdmi32(HDMI_AUD_FIFO_CTRL, 0x00000001uL, 0x00000001uL);
    XREG(0xFC3B) &= (uint8_t)~0x01;
    delay_ms_approx(2u);
    mod_hdmi32(HDMI_AUD_FIFO_CTRL, 0x00000001uL, 0x00000000uL);
    XREG(0xFC3B) |= 0x01;

    /* Detect HDMI ACR sample rate & update ASRC only if the rate actually changed */
    rate = audio_detect_hdmi_rate();
    if (rate != audio_last_rate) {
        audio_last_rate = rate;
        audio_asrc_configure(rate);
    }

    /* Cleanly tear down EP 5 + 0xF100 so DWC3 re-arms with a fresh TRB ring & uframe
     * on the next XFERNOTREADY (~1 ms later), preventing silent 0-byte Isoch stalls
     * after cross-band TMDS PHY relocks (e.g. 1080p <-> 480p). */
    if (audio_streaming) {
        audio_stream_stop();
    }

    /* Release the RX mute bits again (UAC mute is the 0xF0A3 gain, see audio_set_mute) */
    mod_hdmi32(HDMI_AUD_MUTE_CTRL, HDMI_AUD_MUTE_MASK, 0x00000000uL);
}

void audio_on_hdmi_unlock(void) {
    /* Mute HDMI RX audio output while no signal so there is no static/noise */
    mod_hdmi32(HDMI_AUD_MUTE_CTRL, HDMI_AUD_MUTE_MASK, HDMI_AUD_MUTE_MASK);
}

uint8_t audio_poll_rate(void) {
    uint32_t rate = audio_detect_hdmi_rate();
    uint16_t fill;
    uint8_t  sts;

    if (rate != audio_last_rate) {
        audio_last_rate = rate;
        audio_asrc_configure(rate);
    }
    if (aud_recover_holdoff) aud_recover_holdoff--;
    fill = (uint16_t)(read_hdmi32(HDMI_AUD_FIFO_FILL) & 0xFFFFuL);
    sts  = XREG(HDMI_AUD_FIFO_STS);
    aud_health = (rate > 48000uL) ? 0x02u : 0u;

    /* If HDMI RX audio FIFO latched full/overflowed (e.g. cold boot into 480p),
     * pulse FIFO reset cleanly so audio recovers automatically within ~100 ms. */
    if (fill >= 0x01F0u) {
        aud_wedge_ticks = 0u;
        audio_on_hdmi_lock();
        return 0u;
    }

    /*
     * Wedged RX audio FIFO: sample packets arrive (PDEC_AUD_STS bit 7) but the FIFO stays
     * empty with its under/overflow flags latched (0xE27C = 0x1D instead of 0x06). An
     * 88.2..192 kHz stream does this (the MS2130 audio path only handles <= 48 kHz; the
     * EDIDs don't offer more) and it stays wedged after the source goes back to 48 kHz.
     * FIFO reset, DMI resets, mute and ASRC toggles don't clear it; re-running the RX PHY
     * CDR init does (it costs a video glitch), so only try at <= 48 kHz, after ~0.5 s,
     * at most every ~3 s.
     */
    if ((XREG(HDMI_PDEC_AUD_STS) & 0x80u) && fill == 0u && (sts & 0x18u)) {
        aud_health |= 0x01u;
        if (rate <= 48000uL && !aud_recover_holdoff && ++aud_wedge_ticks >= 5u) {
            aud_wedge_ticks = 0u;
            aud_recover_holdoff = 30u;
            aud_dbg_recovers++;
            return 1u;
        }
    } else {
        aud_wedge_ticks = 0u;
    }
    return 0u;
}

__xdata uint8_t aud_dbg_end_timeouts = 0u; /* EP 5 End Transfers that never completed */
static __xdata uint8_t aud_ending_ticks = 0u;

void audio_watchdog_poll(void) {
    /* EP 5 End Transfer is issued async (CmdIOC). If its EPCMDCMPLT never arrives
     * within ~500 ms, drop the pending state so audio can re-arm below. */
    if (dwc3_ep_isoch_in_is_ending()) {
        if (++aud_ending_ticks >= 5u) {
            aud_ending_ticks = 0u;
            aud_dbg_end_timeouts++;
            dwc3_ep_isoch_in_force_end_done();
        } else {
            return;
        }
    } else {
        aud_ending_ticks = 0u;
    }
    /* Self-healing safety net (runs at ~10 Hz regardless of HDMI lock): if host
     * has UAC alt 1 active but Isoch EP 5 is idle (e.g. missed XFERNOTREADY or
     * transient Bus Expiry), reset EP 5 via CLEARSTALL so DWC3 fires a fresh
     * 16-bit uFrame XFERNOTREADY on the next 1 ms poll. */
    if (usb_hid_audio_alt() == 1u && !dwc3_ep_isoch_in_is_active() && !dwc3_ep_isoch_in_is_ending()) {
        dwc3_ep_cmd(DWC3_EP_ISOCH_IN_PHYS, DWC3_DEPCMD_CLEARSTALL, 0uL, 0uL, 0uL);
    }
}

void audio_stream_start(uint16_t cur_uframe) {
    if (audio_streaming) return;
    if (dwc3_ep_isoch_in_is_ending()) return;

    audio_streaming = 1u;

    /* 1. Reset & configure Hardware Audio Packetizer (0xF100..0xF109) */
    XREG(REG_PKT_EVT_BASE_L) = (uint8_t)(DWC3_DMA_EVT_BUF & 0xFFu);
    XREG(REG_PKT_EVT_BASE_H) = (uint8_t)(DWC3_DMA_EVT_BUF >> 8);
    XREG(REG_AUD_PKT_CTRL)   = AUD_PKT_STOP;

    XREG(REG_AUD_PKT_BASE_L) = (uint8_t)(DWC3_DMA_AUDIO_BUF & 0xFFu);
    XREG(REG_AUD_PKT_BASE_H) = (uint8_t)(DWC3_DMA_AUDIO_BUF >> 8);
    XREG(REG_AUD_PKT_SIZE_L) = 0x00; /* Total ping-pong size = 0x0400 (1024 B) */
    XREG(REG_AUD_PKT_SIZE_H) = 0x04;
    XREG(REG_AUD_PKT_LEN_L)  = 0xC0; /* Isoch packet size = 0x00C0 (192 B = 1 ms @ 48 kHz 16b 2ch) */
    XREG(REG_AUD_PKT_LEN_H)  = 0x00;
    XREG(REG_AUD_PKT_TRB_L)  = (uint8_t)(DWC3_DMA_AUDIO_TRB & 0xFFu);
    XREG(REG_AUD_PKT_TRB_H)  = (uint8_t)(DWC3_DMA_AUDIO_TRB >> 8);

    /* 2. Pre-populate circular 3-TRB Isochronous ring in DWC3 SRAM while 0xF100=0 */
    dwc3_ep_isoch_in_prepare_hw_ring();

    /* 3. Enable hardware audio packetizer & immediately kick Isoch DEPSTRTXFER */
    XREG(REG_AUD_PKT_CTRL) = AUD_PKT_RUN;
    dwc3_ep_isoch_in_kick_hw_ring(DWC3_EP_ISOCH_IN_NUM, cur_uframe);
    if (!dwc3_ep_isoch_in_is_active()) {
        /* DEPSTRTXFER failed (e.g. Bus Expiry): reset state so next XFERNOTREADY retries */
        audio_streaming = 0u;
        XREG(REG_AUD_PKT_CTRL) = AUD_PKT_STOP;
    }
}

void audio_stream_stop(void) {
    audio_streaming = 0u;
    XREG(REG_AUD_PKT_CTRL) = AUD_PKT_STOP;
    dwc3_ep_isoch_in_stop(DWC3_EP_ISOCH_IN_NUM);
}

void audio_on_xfer_complete(void) {
    /* Isoch IN transfer ended (e.g. missed microframe during TMDS band switch):
     * clear state so the next XFERNOTREADY cleanly re-arms EP 5 + 0xF100. */
    dwc3_ep_isoch_in_on_xfer_complete();
    audio_streaming = 0u;
    XREG(REG_AUD_PKT_CTRL) = AUD_PKT_STOP;
}

void audio_on_xfer_not_ready(uint16_t cur_uframe) {
    if (audio_streaming) {
        /* Active Isoch ring expired/starved (e.g. during 32 ms cross-band TMDS PHY relock):
         * cleanly issue DEPENDXFER so the next XFERNOTREADY (~1 ms later) re-arms EP 5
         * with a fresh TRB ring and current microframe. */
        audio_stream_stop();
    } else {
        audio_stream_start(cur_uframe);
    }
}

static void audio_apply_gain(void) {
    XREG(REG_AUD_GAIN) = audio_muted ? 0u : audio_vol_gain[audio_vol_db];
}

void audio_set_mute(uint8_t muted) {
    /* The 0xE260 bits 10:1 "mute" doesn't silence the UAC path (audio passed unchanged
     * with 0xE260 = 0x7FF), so UAC mute zeroes the 0xF0A3 gain instead. */
    audio_muted = muted ? 1u : 0u;
    audio_apply_gain();
}

uint8_t audio_get_mute(void) {
    return audio_muted;
}

void audio_set_volume(int16_t vol) {
    /* round to whole dB (vol is <= 0 in 1/256 dB) and clamp to 0..40 dB attenuation */
    int16_t db = (vol >= 0) ? 0 : (int16_t)((-(int32_t)vol + 128) >> 8);
    if (db > 40) db = 40;
    audio_vol_db = (uint8_t)db;
    audio_apply_gain();
}

int16_t audio_get_volume(void) {
    return (int16_t)(-(int16_t)audio_vol_db * 256);
}

uint8_t audio_get_gain(void) {
    return XREG(REG_AUD_GAIN);
}

uint8_t audio_get_health(void) {
    return aud_health;
}

uint8_t audio_get_fifo_sts(void) {
    return XREG(HDMI_AUD_FIFO_STS);
}

uint32_t audio_get_rate(void) {
    return audio_last_rate;
}

uint8_t audio_is_streaming(void) {
    return audio_streaming;
}
