/* SPDX-License-Identifier: MIT */
/* See windows.h in this directory */
#ifndef FAKEWIN_HIDPI_H
#define FAKEWIN_HIDPI_H
#include <hidsdi.h>

typedef enum { HidP_Input, HidP_Output, HidP_Feature } HIDP_REPORT_TYPE;
typedef struct {
    USHORT Usage, UsagePage, InputReportByteLength, OutputReportByteLength, FeatureReportByteLength;
    USHORT NumberFeatureButtonCaps, NumberFeatureValueCaps;
} HIDP_CAPS;
typedef struct { USHORT UsagePage; uint8_t ReportID; uint8_t rest[69]; } HIDP_VALUE_CAPS, HIDP_BUTTON_CAPS;

#define HIDP_STATUS_SUCCESS                0x00110000
#define HIDP_STATUS_INVALID_PREPARSED_DATA (-0x3FEEFFFF)   /* 0xC0110001 */
#define HIDP_STATUS_BUFFER_TOO_SMALL       (-0x3FEEFFF9)   /* 0xC0110007 */

NTSTATUS HidP_GetCaps(PHIDP_PREPARSED_DATA pp, HIDP_CAPS *caps);
NTSTATUS HidP_GetValueCaps(HIDP_REPORT_TYPE type, HIDP_VALUE_CAPS *v, USHORT *n, PHIDP_PREPARSED_DATA pp);
NTSTATUS HidP_GetButtonCaps(HIDP_REPORT_TYPE type, HIDP_BUTTON_CAPS *b, USHORT *n, PHIDP_PREPARSED_DATA pp);
#endif
