/* SPDX-License-Identifier: MIT */
/* See windows.h in this directory */
#ifndef FAKEWIN_SETUPAPI_H
#define FAKEWIN_SETUPAPI_H
#include <windows.h>

typedef void *HDEVINFO;
typedef struct { DWORD cbSize; GUID InterfaceClassGuid; DWORD Flags; ULONG_PTR Reserved; } SP_DEVICE_INTERFACE_DATA;
typedef struct { DWORD cbSize; WCHAR DevicePath[1]; } SP_DEVICE_INTERFACE_DETAIL_DATA_W;

#define DIGCF_PRESENT         2u
#define DIGCF_DEVICEINTERFACE 0x10u

HDEVINFO SetupDiGetClassDevsW(const GUID *guid, const WCHAR *enumerator, HANDLE parent, DWORD flags);
BOOL SetupDiEnumDeviceInterfaces(HDEVINFO set, void *info, const GUID *guid, DWORD index, SP_DEVICE_INTERFACE_DATA *ifd);
BOOL SetupDiGetDeviceInterfaceDetailW(HDEVINFO set, SP_DEVICE_INTERFACE_DATA *ifd, SP_DEVICE_INTERFACE_DETAIL_DATA_W *d,
                                      DWORD size, DWORD *need, void *info);
BOOL SetupDiDestroyDeviceInfoList(HDEVINFO set);
#endif
