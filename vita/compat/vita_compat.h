/* The MSVC names RE:INTEGRAL's sources use, mapped onto GCC and newlib.
 * Force-included (-include) in the game (MGS_NATIVE) and the host sources.
 * Keep the game's part free of extra headers: MSVC's never declared time(),
 * and the game has variables of that name (game/vox.c). */
#ifndef VITA_COMPAT_H
#define VITA_COMPAT_H

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* MSVC's sized integer keywords, as Hex-Rays writes them. __int8 is plain
 * char on MSVC: it follows -funsigned-char exactly like clang's does. */
#define __int8 char
#define __int16 short
#define __int32 int
#define __int64 long long

/* newlib's off_t is 32-bit here: disc images are well under 2 GB */
static inline int vita_fseeki64(FILE* file, long long offset, int origin) {
    if (offset > LONG_MAX || offset < LONG_MIN) {
        errno = EOVERFLOW;
        return -1;
    }
    return fseek(file, (long)offset, origin);
}
#define _fseeki64 vita_fseeki64
#define _ftelli64(file) ((long long)ftell(file))

#ifdef MGS_NATIVE
/* the game's own random() (sound/sd_sub1.c) is not newlib's long random():
 * stdlib.h is already in, so only the game's declarations get renamed */
#define random mgs_random

#else /* RE:INTEGRAL's host code */
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static inline int vita_fopen_s(FILE** file, const char* path, const char* mode) {
    *file = fopen(path, mode);
    return *file ? 0 : (errno ? errno : EINVAL);
}
#define fopen_s vita_fopen_s

#define _stricmp strcasecmp
#define _strnicmp strncasecmp
#define _fileno fileno
#define _stat64 stat
#define _fstat64 fstat
#define _S_IFMT S_IFMT
#define _S_IFDIR S_IFDIR
#define _S_IFREG S_IFREG

/* Vita paths are absolute when they name a device ("ux0:..."); anything
 * else is relative to the working directory. */
static inline char* vita_fullpath(char* out, const char* path, size_t size) {
    char cwd[1024] = "";
    size_t prefix = 0, length = strlen(path);
    if (!strchr(path, ':')) {
        if (!getcwd(cwd, sizeof(cwd))) {
            return NULL;
        }
        prefix = strlen(cwd);
        if (prefix && cwd[prefix - 1] != '/') {
            cwd[prefix++] = '/';
        }
    }
    if (prefix + length + 1 > size) {
        errno = ERANGE;
        return NULL;
    }
    memcpy(out, cwd, prefix);
    memcpy(out + prefix, path, length + 1);
    return out;
}
#define _fullpath vita_fullpath
#endif

#endif
