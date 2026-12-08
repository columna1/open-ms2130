/* SPDX-License-Identifier: MIT */
#ifndef UVC_H
#define UVC_H

#include <stdint.h>

/* UVC 1.1 Probe/Commit control block size (34 bytes per UVC 1.10 spec) */
#define UVC_PROBE_LEN 34u

/* USB 3.0 & USB 2.0 Config Descriptor total lengths (UVC IF 0..1 + UAC IF 2..3 + HID IF 4) */
#define UVC_CFG_SS_LEN 336u
#define UVC_CFG_HS_LEN 324u

extern const __code uint8_t uvc_desc_config_ss[UVC_CFG_SS_LEN];
extern const __code uint8_t uvc_desc_config_hs[UVC_CFG_HS_LEN];

typedef struct {
    uint8_t  format_index;
    uint8_t  frame_index;
    uint32_t frame_interval;
    uint32_t max_frame_size;
    uint8_t  committed;
} uvc_state_t;

extern __xdata uvc_state_t uvc_state;

void uvc_init(void);
void uvc_fill_probe(__xdata uint8_t *buf, uint8_t req_code);
void uvc_apply_probe(const __xdata uint8_t *buf, uint8_t is_commit);
void uvc_stream_start(void);
void uvc_stream_stop(void);
void uvc_stream_on_xfer_complete(void);
void uvc_on_hdmi_locked(void);
void uvc_on_hdmi_unlocked(void);
void uvc_on_ep7_cmd_complete(void);

#endif /* UVC_H */
