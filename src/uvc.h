/* SPDX-License-Identifier: MIT */
#ifndef UVC_H
#define UVC_H

#include <stdint.h>

/* UVC 1.1 Probe/Commit control block size & class request codes */
/* USB audio endpoint */
#ifdef BOARD_MS2130S
/* Always 48 samples: the device clock follows the USB clock (aclk_* in audio.c) */
#define UAC_EP_SYNC   0x0D   /* synchronous */
#define UAC_EP_LEN    192
#else
#define UAC_EP_SYNC   0x05   /* asynchronous: 48 samples, now and then 47 or 49 (pkt_* in audio.c) */
#define UAC_EP_LEN    196
#endif

#define UVC_PROBE_LEN         34u
#define UVC_SET_CUR           0x01u
#define UVC_GET_CUR           0x81u
#define UVC_GET_MIN           0x82u
#define UVC_GET_MAX           0x83u
#define UVC_GET_RES           0x84u
#define UVC_GET_LEN           0x85u
#define UVC_GET_INFO          0x86u
#define UVC_GET_DEF           0x87u

#define UVC_VS_PROBE_CONTROL  0x01u
#define UVC_VS_COMMIT_CONTROL 0x02u

/* UVC 1.10 Processing Unit (Unit ID 3) control selectors */
#define UVC_PU_UNIT_ID        3u
#define UVC_PU_BACKLIGHT_COMP 0x01u /* 0 = Stretch, 1 = Aspect-Ratio Pillarbox/Letterbox */
#define UVC_PU_BRIGHTNESS     0x02u
#define UVC_PU_CONTRAST       0x03u
#define UVC_PU_HUE            0x06u
#define UVC_PU_SATURATION     0x07u

/* UVC frame intervals (100 ns units) and buffer sizes */
#define UVC_IVAL_120FPS       83333uL
#define UVC_IVAL_60FPS        166666uL
#define UVC_IVAL_30FPS        333333uL
#define UVC_FRAME_1080P_SIZE  4147200uL /* 1920 * 1080 * 2 */
#define UVC_FRAME_720P_SIZE   1843200uL /* 1280 * 720 * 2 */
#define UVC_FRAME_1024_SIZE   1572864uL /* 1024 * 768 * 2 */
#define UVC_FRAME_640_SIZE    614400uL  /* 640 * 480 * 2 */
#ifdef BOARD_MS2130S
#define UVC_MAX_PAYLOAD_SIZE  29696uL   /* SuperSpeed: 29 KB (0x7400 ping-pong half) */
#else
#define UVC_MAX_PAYLOAD_SIZE  30720uL   /* SuperSpeed: 30 KB (0x7800 ping-pong half) */
#endif
/* High-Speed: 15 KB (0x3C00 half, as stock). Linux uvcvideo sizes bulk URBs as
 * min(dwMaxPayloadTransferSize / wMaxPacketSize, 32) packets: 30720 B at 512 B packets
 * gave 16 KB URBs, and a payload that spans two URBs swallows the next payload's header. */
#define UVC_MAX_PAYLOAD_SIZE_HS 15360uL
#define UVC_HDR_DEFAULT       0x00008C0CuL /* 12-byte UVC payload header */

/* USB 3.0 & USB 2.0 Config Descriptor total lengths (UVC IF 0..1 + UAC IF 2..3 + HID IF 4).
 * Both exceed the 1 KB EP0 buffer: usb_hid.c sends them with a chained second TRB. */
#ifdef BOARD_MS2130S
#define UVC_CFG_SS_LEN 2239u
#define UVC_CFG_HS_LEN 1587u
#else
#define UVC_CFG_SS_LEN 1675u
#define UVC_CFG_HS_LEN 1507u
#endif
#define HID_REPORT_DESC_LEN 23u

void uvc_put_config(void);    /* configuration descriptor for the link speed, via ep0_put() */

typedef struct {
    uint8_t  format_index;
    uint8_t  frame_index;
    uint32_t frame_interval;
    uint32_t max_frame_size;
    uint8_t  committed;
} uvc_state_t;

extern __xdata uvc_state_t uvc_state;

void    uvc_init(void);
void    uvc_fill_probe(__xdata uint8_t *buf, uint8_t req_code);
void    uvc_apply_probe(const __xdata uint8_t *buf, uint8_t is_commit);
uint8_t uvc_pu_get(uint8_t cs, uint8_t req_code, __xdata uint8_t *buf);
uint8_t uvc_pu_known(uint8_t cs);  /* 1 = a control selector uvc_pu_set() takes */
void    uvc_pu_set(uint8_t cs, const __xdata uint8_t *buf);
void    uvc_stream_start(void);
void uvc_stream_stop(void);
void uvc_stream_on_xfer_complete(void);
void uvc_on_hdmi_locked(void);
void uvc_on_hdmi_unlocked(void);
/* Input size / rate / fit setting changed: switch live <-> OUT OF RANGE if needed */
void uvc_on_input_changed(void);
void uvc_poll(void);   /* main loop: applies uvc_on_input_changed() */
void uvc_on_ep7_cmd_complete(void);
void uvc_on_video_stall(void);
void uvc_stall_poll(void);     /* MS2130S, every 100 ms: note and restart a stream that stands still */
uint8_t uvc_is_streaming(void);
uint8_t uvc_get_size_id(void);  /* frame size as a number that means the same in every format, see usb_hid.c page 3 */
uint16_t uvc_max_payload(void);  /* bytes per UVC payload incl. header for the current link speed */
uint8_t uvc_get_pillarbox(void);
void    uvc_set_pillarbox(uint8_t enabled); /* same as the UVC Backlight Compensation control */

#endif /* UVC_H */
