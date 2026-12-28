/* SPDX-License-Identifier: MIT */
/* Not Windows: only what tools/open_ms2130_flash.c uses of it, for tests/flash_win_select_test.c,
 * which has the functions. */
#ifndef FAKEWIN_WINDOWS_H
#define FAKEWIN_WINDOWS_H
#include <stddef.h>
#include <stdint.h>

typedef int BOOL;
typedef uint8_t BOOLEAN;
typedef uint16_t USHORT;
typedef uint32_t DWORD, ULONG;
typedef int32_t LONG, NTSTATUS;
typedef uintptr_t ULONG_PTR;
typedef wchar_t WCHAR;
typedef void *HANDLE, *LPVOID;
typedef DWORD *LPDWORD;
typedef struct { DWORD Data1; uint16_t Data2, Data3; uint8_t Data4[8]; } GUID;
typedef union { int64_t QuadPart; } LARGE_INTEGER;
typedef struct { ULONG_PTR Internal, InternalHigh; DWORD Offset, OffsetHigh; HANDLE hEvent; } OVERLAPPED, *LPOVERLAPPED;

#define TRUE  1
#define FALSE 0
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)

#define ERROR_NOT_ENOUGH_MEMORY   8u
#define ERROR_GEN_FAILURE         31u
#define ERROR_SHARING_VIOLATION   32u
#define ERROR_INVALID_PARAMETER   87u
#define ERROR_INSUFFICIENT_BUFFER 122u
#define ERROR_NO_MORE_ITEMS       259u
#define ERROR_IO_PENDING          997u
#define ERROR_SEM_TIMEOUT         121u
#define ERROR_OPERATION_ABORTED   995u
#define ERROR_DEVICE_NOT_CONNECTED 1167u
#define ERROR_TIMEOUT             1460u

#define GENERIC_READ         0x80000000u
#define GENERIC_WRITE        0x40000000u
#define FILE_SHARE_READ      1u
#define FILE_SHARE_WRITE     2u
#define OPEN_EXISTING        3u
#define FILE_FLAG_OVERLAPPED 0x40000000u
#define WAIT_OBJECT_0        0u
#define WAIT_ABANDONED       0x80u
#define WAIT_TIMEOUT         258u
#define WAIT_FAILED          0xFFFFFFFFu
#define CP_UTF8              65001u
#define FORMAT_MESSAGE_IGNORE_INSERTS 0x200u
#define FORMAT_MESSAGE_FROM_SYSTEM    0x1000u

DWORD GetLastError(void);
HANDLE CreateFileW(const WCHAR *path, DWORD access, DWORD share, void *sec, DWORD how, DWORD flags, HANDLE tmpl);
BOOL CloseHandle(HANDLE h);
BOOL DeviceIoControl(HANDLE h, DWORD code, LPVOID in, DWORD in_len, LPVOID out, DWORD out_len, LPDWORD got, LPOVERLAPPED ov);
BOOL GetOverlappedResult(HANDLE h, LPOVERLAPPED ov, LPDWORD got, BOOL wait);
BOOL CancelIoEx(HANDLE h, LPOVERLAPPED ov);
HANDLE CreateEventW(void *sec, BOOL manual, BOOL set, const WCHAR *name);
HANDLE CreateMutexA(void *sec, BOOL owned, const char *name);
BOOL ReleaseMutex(HANDLE h);
DWORD WaitForSingleObject(HANDLE h, DWORD ms);
void Sleep(DWORD ms);
BOOL QueryPerformanceCounter(LARGE_INTEGER *t);
BOOL QueryPerformanceFrequency(LARGE_INTEGER *f);
DWORD FormatMessageA(DWORD flags, const void *src, DWORD id, DWORD lang, char *buf, DWORD n, void *args);
int WideCharToMultiByte(unsigned cp, DWORD flags, const WCHAR *w, int wn, char *out, int n, const char *def, BOOL *used);
int _stricmp(const char *a, const char *b);
#endif
