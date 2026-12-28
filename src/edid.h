/* SPDX-License-Identifier: MIT */
#ifndef EDID_H
#define EDID_H

#include "board.h"
#include <stdint.h>
#include "settings.h"

/*
 * Live / persistent EDID (HID op 0xA3). The host stages a 256-byte EDID in XDATA, then
 * applies it: the firmware rewrites the DDC EDID RAM and pulses HPD so the source
 * re-reads it. Optionally it is also saved to SPI flash (EDID_FLASH_ADDR) and loaded at
 * boot instead of the built-in table. Presets live in the host tool, not here.
 */
#define EDID_FLASH_ADDR    (SETTINGS_FLASH_ADDR + 0x1000uL) /* 4 KB sector after the settings store */
#define EDID_LEN           256u

/* edid_live_source() */
#define EDID_SRC_BUILTIN   0u
#define EDID_SRC_UPLOADED  1u         /* applied over HID since boot */
#define EDID_SRC_SAVED     2u         /* loaded from flash at boot */
#define EDID_SRC_MONITOR   3u         /* made from the monitor on HDMI OUT (MS2131) */

/* edid_apply() flags */
#define EDID_APPLY_DEFAULT 0x01u      /* apply the built-in EDID instead of the staged one */
#define EDID_APPLY_SAVE    0x02u      /* also save it as the boot EDID (built-in: clear the saved one) */

/* Results (0..2 match SETTINGS_OK / _ERR_DISABLED / _ERR_WRITE) */
#define EDID_OK            0u
#define EDID_ERR_DISABLED  1u         /* no flash store (part smaller than 128 KB) */
#define EDID_ERR_WRITE     2u         /* flash write/erase failed to verify */
#define EDID_ERR_INVALID   4u         /* staged data has no EDID header or > 1 extension block */

/* Load the saved EDID, if any. Call after settings_init(). Returns the table for
 * hdmirx_init(): the saved EDID or NULL (built-in). */
const __xdata uint8_t *edid_init(void);

void    edid_stage(uint8_t off, const __xdata uint8_t *src, uint8_t n); /* clamped to 256 */
uint8_t edid_staged_byte(uint8_t off);
uint8_t edid_apply(uint8_t flags);
uint8_t edid_clear_saved(void);
#ifdef HAS_HDMI_OUT
/* Use src as the live EDID, unless the host chose one (uploaded or saved) */
void    edid_apply_monitor(const __xdata uint8_t *src);
#endif
uint8_t edid_live_source(void);
uint8_t edid_has_saved(void);
uint8_t edid_last_result(void);

extern __xdata uint8_t edid_dbg_applies;

#endif /* EDID_H */
