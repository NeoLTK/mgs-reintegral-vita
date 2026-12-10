/* Just enough of <windows.h> for RE:INTEGRAL's src/main.c on the PS Vita.
 *
 * main.c only uses Win32 to make sure no output file (input recording,
 * capture, cadence log, checkpoint) aliases an input or a disc image. That
 * logic is kept as is; these are its file-system calls on newlib. Paths keep
 * main.c's backslash convention inside this shim so its parent-directory
 * walk works; they are turned back into Vita paths before touching the disk.
 * File identity is the normalised path: the Vita reports no inode numbers. */
#ifndef VITA_WINDOWS_SHIM_H
#define VITA_WINDOWS_SHIM_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "vita_compat.h"

typedef unsigned long DWORD;
typedef struct VitaShimHandle* HANDLE;
#define INVALID_HANDLE_VALUE ((HANDLE)0)

typedef struct {
    DWORD dwVolumeSerialNumber;
    DWORD nFileIndexHigh;
    DWORD nFileIndexLow;
} BY_HANDLE_FILE_INFORMATION;

#define FILE_READ_ATTRIBUTES 0x0080
#define FILE_SHARE_READ 0x0001
#define FILE_SHARE_WRITE 0x0002
#define FILE_SHARE_DELETE 0x0004
#define OPEN_EXISTING 3
#define FILE_FLAG_BACKUP_SEMANTICS 0x02000000
#define FILE_NAME_NORMALIZED 0
#define ERROR_SUCCESS 0
#define ERROR_FILE_NOT_FOUND 2
#define ERROR_PATH_NOT_FOUND 3
#define ERROR_ACCESS_DENIED 5
#define ERROR_NOT_ENOUGH_MEMORY 8

struct VitaShimHandle {
    char path[4096]; /* backslash form, as main.c handed it in */
};

static DWORD vita_shim_error;

static inline DWORD GetLastError(void) { return vita_shim_error; }

static inline void VitaShimToVita(char* path) {
    for (; *path; ++path) {
        if (*path == '\\') {
            *path = '/';
        }
    }
}

static inline HANDLE CreateFileA(const char* name, DWORD access, DWORD share,
                                 void* security, DWORD disposition,
                                 DWORD flags, HANDLE templ) {
    struct VitaShimHandle* handle;
    char path[4096];
    struct stat st;
    (void)access, (void)share, (void)security, (void)disposition,
        (void)flags, (void)templ;
    if (strlen(name) >= sizeof(path)) {
        vita_shim_error = ERROR_PATH_NOT_FOUND;
        return INVALID_HANDLE_VALUE;
    }
    strcpy(path, name);
    VitaShimToVita(path);
    if (stat(path, &st) != 0) {
        vita_shim_error = errno == ENOENT ? ERROR_FILE_NOT_FOUND : ERROR_ACCESS_DENIED;
        return INVALID_HANDLE_VALUE;
    }
    handle = calloc(1, sizeof(*handle));
    if (!handle) {
        vita_shim_error = ERROR_NOT_ENOUGH_MEMORY;
        return INVALID_HANDLE_VALUE;
    }
    strcpy(handle->path, name);
    vita_shim_error = ERROR_SUCCESS;
    return handle;
}

static inline int CloseHandle(HANDLE handle) {
    free(handle);
    return 1;
}

/* Vita paths are absolute when they name a device ("ux0:..."); anything else
 * is relative to the working directory the port set at startup. */
static inline DWORD GetFullPathNameA(const char* name, DWORD size, char* out,
                                     char** file_part) {
    char cwd[1024] = "";
    size_t prefix = 0, length = strlen(name);
    (void)file_part;
    if (!strchr(name, ':')) {
        if (!getcwd(cwd, sizeof(cwd))) {
            return 0;
        }
        prefix = strlen(cwd);
        if (prefix && cwd[prefix - 1] != '/' && cwd[prefix - 1] != '\\') {
            cwd[prefix++] = '\\';
            cwd[prefix] = 0;
        }
    }
    if (prefix + length + 1 > size) {
        return (DWORD)(prefix + length + 1);
    }
    memcpy(out, cwd, prefix);
    memcpy(out + prefix, name, length + 1);
    for (char* p = out; *p; ++p) {
        if (*p == '/') {
            *p = '\\';
        }
    }
    return (DWORD)(prefix + length);
}

static inline DWORD GetFinalPathNameByHandleA(HANDLE handle, char* out,
                                              DWORD size, DWORD flags) {
    size_t length = strlen(handle->path);
    (void)flags;
    if (length + 1 > size) {
        return (DWORD)(length + 1);
    }
    memcpy(out, handle->path, length + 1);
    return (DWORD)length;
}

static inline int GetFileInformationByHandle(HANDLE handle,
                                             BY_HANDLE_FILE_INFORMATION* info) {
    /* FNV-1a over the case-folded path: the same file, the same identity */
    uint32_t hash = 2166136261u;
    const char* p = handle->path;
    for (; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c >= 'A' && c <= 'Z') {
            c = (unsigned char)(c - 'A' + 'a');
        }
        hash = (hash ^ c) * 16777619u;
    }
    info->dwVolumeSerialNumber = 0;
    info->nFileIndexHigh = (DWORD)strlen(handle->path);
    info->nFileIndexLow = hash;
    return 1;
}

#endif
