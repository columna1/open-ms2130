/* SPDX-License-Identifier: MIT */
/* See windows.h in this directory */
#ifndef FAKEWIN_HIDSDI_H
#define FAKEWIN_HIDSDI_H
#include <windows.h>

typedef struct fake_preparsed *PHIDP_PREPARSED_DATA;
typedef struct { ULONG Size; USHORT VendorID, ProductID, VersionNumber; } HIDD_ATTRIBUTES;

void HidD_GetHidGuid(GUID *guid);
BOOLEAN HidD_GetAttributes(HANDLE h, HIDD_ATTRIBUTES *a);
BOOLEAN HidD_GetPreparsedData(HANDLE h, PHIDP_PREPARSED_DATA *pp);
BOOLEAN HidD_FreePreparsedData(PHIDP_PREPARSED_DATA pp);
BOOLEAN HidD_GetManufacturerString(HANDLE h, void *buf, ULONG len);
BOOLEAN HidD_GetProductString(HANDLE h, void *buf, ULONG len);
BOOLEAN HidD_GetSerialNumberString(HANDLE h, void *buf, ULONG len);
#endif
