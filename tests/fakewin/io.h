/* SPDX-License-Identifier: MIT */
/* See windows.h in this directory */
#ifndef FAKEWIN_IO_H
#define FAKEWIN_IO_H
#include <fcntl.h>
#include <stdio.h>
#define _O_WRONLY O_WRONLY
#define _O_CREAT  O_CREAT
#define _O_EXCL   O_EXCL
#define _O_BINARY 0
#define _S_IREAD  0400
#define _S_IWRITE 0200
#define _open     open
#define _fdopen   fdopen
#endif
