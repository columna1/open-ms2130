/* SPDX-License-Identifier: MIT */
/*
 * Which SDRAM and USB bus clocks a mode needs. A file of its own because it has to fit into RLDGAP (see Makefile)
 */
#include "video.h"
#include "video_int.h"
#include "hdmirx.h"
#include "usb_hid.h"

/*
 * 2560x1440 at the input's rate (50 and 60 fps, YUY2). Written and read at the same speed, a frame is whole in any
 * phase from the start of its write to one input period later, so one buffer is enough and the timing and
 * genlock are those of the outputs up to 1080p. It takes a 240 MHz read next to the write, so the SDRAM at 273 MHz
 * (see pll2_n), and 442 MB/s from USB, more than the normal bus clock can move: 309 MHz (with USB audio
 * as well, 304 just keeps up and 299 doesn't).
 * The read may take 16.68 ms and needs 16.4 of it, so the blanking is as short as it gets (vid_top): what is left
 * makes up for what the host was late.
 */
#define BIG_60_RAW   42325u              /* fastest input next to it: 248 MHz (kHz x 64 / 375) */
__xdata uint8_t big_60_off;

uint8_t video_is_60(void) {
    if (match_in.w <= 1920u || cur_is_mjpeg || big_60_off || cur_ival >= 250000uL || !usb_hid_is_superspeed()) return 0u;
    if ((uint8_t)((uint8_t)(hdmirx_get_frame_ticks() >> 16) - 6u) >= 3u) return 0u;      /* 40.7..61 Hz */
    return (uint16_t)(hdmirx_get_pixclk_raw() - 1u) < BIG_60_RAW;
}

/* sd_level and usb_level for the mode in match_in: what the output needs, whatever the latency setting is, and with
 * low latency the faster clocks that are allowed. Up to 1920 wide those can't help: the read already ends with the
 * write */
void video_want_fast(uint16_t out_w) {
    sd_level = SDRAM_180;
    usb_level = 0u;
    if (vid_dbg_pll2_mode == 1u) return;
    if (vid_dbg_pll2_mode == 2u || out_w > 1920u) sd_level = SDRAM_210;
    if (out_w <= 1920u) return;
    if (video_is_60() && sdram_dbg_cal[SDRAM_273].win >= SDRAM_WIN_MIN) {   /* passed, or not tested yet */
        sd_level = SDRAM_273;
        if ((uint8_t)(hdmirx_get_frame_ticks() >> 16) < 7u) usb_level = 2u;  /* inputs up to 52 Hz fit the normal clock */
    }
    if (!frc_low_latency) return;
    if ((usb_turbo || lat_extreme) && !cur_is_mjpeg && usb_hid_is_superspeed()) usb_level = 1u;
    if ((sdram_turbo || lat_extreme) && sdram_dbg_cal[SDRAM_282].tap != 0xFFu) sd_level = SDRAM_282;
}
