/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Force-included into every host-compiled source so AuxiliaryOS user code
 * builds against glibc.  Only fills in what AuxiliaryOS libc provides on top
 * of POSIX; nothing here changes behaviour of the code being previewed.
 */
#ifndef AUXILIARYOS_UI_PREVIEW_SHIM_H
#define AUXILIARYOS_UI_PREVIEW_SHIM_H

#include<stddef.h>
#include<stdint.h>
#include<string.h>
#include<limits.h>
#include<sys/param.h>
#include<dirent.h>
#include<unistd.h>
#include<fcntl.h>
#include<sys/types.h>
/* Declared before any prototype names it, so all of them mean the same struct. */
#include<sys/ioctl.h>
/* makedev and friends, which AuxiliaryOS's sys/types.h brings along. */
#include<sys/sysmacros.h>

#ifndef MAX
#define MAX(a,b) ((a)>(b)?(a):(b))
#endif
#ifndef MIN
#define MIN(a,b) ((a)<(b)?(a):(b))
#endif
#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a)/sizeof((a)[0]))
#endif
#ifndef UNIX_PATH_MAX
#define UNIX_PATH_MAX 108
#endif
#define memzero(ptr,size) memset((ptr),0,(size))
/* AuxiliaryOS's libc restarts getopt here; glibc does on optind=0. */
#define getopt_reset() ((void)(optind=0))

typedef unsigned __int128 uint128_t;
/* The machine word, as AuxiliaryOS's stdint.h has it for LP64. */
typedef uint64_t uintn_t;
typedef int64_t intn_t;
#include<errno.h>
/* From the generated config.h of an arm64 build: 4 KiB pages. */
#ifndef PAGE_SIZE_BITS
#define PAGE_SIZE_BITS 12
#endif

#endif
