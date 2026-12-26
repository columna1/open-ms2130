/* SPDX-License-Identifier: MIT */
/* See windows.h in this directory */
#ifndef FAKEWIN_WINIOCTL_H
#define FAKEWIN_WINIOCTL_H
#define FILE_DEVICE_KEYBOARD 0x0Bu
#define METHOD_IN_DIRECT     1u
#define METHOD_OUT_DIRECT    2u
#define FILE_ANY_ACCESS      0u
#define CTL_CODE(type, function, method, access) ((type) << 16 | (access) << 14 | (function) << 2 | (method))
#endif
