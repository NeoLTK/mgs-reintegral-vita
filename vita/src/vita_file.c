/* PSY-Z's host file layer for the PS Vita.
 *
 * A port of RE:INTEGRAL's src/platform/plat_win.c to newlib, rather than
 * PSY-Z's generic plat_unix.c: RE:INTEGRAL's version is the one that knows
 * the memory card. Each card is a directory (bu00/, bu10/ under the working
 * directory), each save a file whose name is the PS1 name, %XX-escaped where
 * the file system objects; files are allocated in whole 8 KB blocks, at most
 * 15 per card; asynchronous (FASYNC) card transfers complete through
 * Psyz_CardFileComplete like the card's interrupt would. The Windows calls map
 * one to one onto POSIX ones, which is all this file changes. */

#include <psyz.h>
#include <psyz/log.h>
#include <string.h>
#include <kernel.h>

#undef open
#undef close
#undef lseek
#undef read
#undef write
#undef ioctl

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <romio.h>

enum { CARD_BLOCK_BYTES = 8192, CARD_BLOCKS = 15, CARD_NAME_BYTES = 20 };

typedef struct {
    int active, fd, flags, channel;
    long size;
} NativeFile;

static NativeFile files[32];
extern int Psyz_CardFileComplete(long channel, unsigned int bytes, int success);
extern int Psyz_CardFileBusy(void);

static int card_channel(const char* path) {
    if (!path || strlen(path) < 5 || path[0] != 'b' || path[1] != 'u' ||
        path[3] != '0' || path[4] != ':' || (path[2] != '0' && path[2] != '1')) {
        return -1;
    }
    return (path[2] - '0') * 16;
}

static int decode_card_name(char* output, const char* name) {
    unsigned int count = 0;
    while (*name) {
        unsigned char value = (unsigned char)*name++;
        if (value == '%') {
            unsigned int code;
            int used = 0;
            if (strlen(name) < 2 || sscanf(name, "%2x%n", &code, &used) != 1 ||
                used != 2 || !code) {
                return 0;
            }
            value = (unsigned char)code;
            name += 2;
        }
        if (count == CARD_NAME_BYTES) {
            return 0;
        }
        output[count++] = value;
    }
    output[count] = 0;
    return count != 0;
}

/* dir + "/" + name, without doubling the separator Psyz_AdjustPath leaves
 * at the end of "bu00/" */
static int join_path(char* out, size_t size, const char* dir, const char* name) {
    size_t length = strlen(dir);
    int written = snprintf(out, size, "%s%s%s", dir,
                           length && dir[length - 1] == '/' ? "" : "/", name);
    return written >= 0 && (size_t)written < size;
}

/* Visits the regular, non-hidden files of a directory: memory cards are flat.
 * Returns -1 when the directory cannot be opened, 0 when a visit fails. */
typedef int (*FileVisitor)(const char* name, const struct stat* status,
                           void* user);
static int for_each_file(const char* dir, FileVisitor visit, void* user) {
    DIR* handle = opendir(dir);
    struct dirent* entry;
    int result = 1;
    if (!handle) {
        return -1;
    }
    while ((entry = readdir(handle)) != NULL) {
        char path[1024];
        struct stat status;
        if (entry->d_name[0] == '.') {
            continue;
        }
        if (!join_path(path, sizeof(path), dir, entry->d_name) ||
            stat(path, &status) != 0) {
            result = 0;
            break;
        }
        if (S_ISDIR(status.st_mode)) {
            continue;
        }
        if (!visit(entry->d_name, &status, user)) {
            result = 0;
            break;
        }
    }
    closedir(handle);
    return result;
}

typedef struct {
    unsigned int blocks, count;
} CardUsage;

static int count_card_file(const char* name, const struct stat* status,
                           void* user) {
    CardUsage* usage = user;
    char decoded[CARD_NAME_BYTES + 1];
    if (!decode_card_name(decoded, name) || status->st_size == 0 ||
        status->st_size > CARD_BLOCKS * CARD_BLOCK_BYTES) {
        return 0;
    }
    usage->blocks +=
        (unsigned)(status->st_size + CARD_BLOCK_BYTES - 1) / CARD_BLOCK_BYTES;
    return ++usage->count <= CARD_BLOCKS && usage->blocks <= CARD_BLOCKS;
}

static int directory_usage(const char* path, unsigned int* blocks) {
    struct stat status;
    CardUsage usage = {0, 0};
    *blocks = 0;
    if (stat(path, &status) != 0 || !S_ISDIR(status.st_mode)) {
        return 0;
    }
    if (for_each_file(path, count_card_file, &usage) != 1) {
        return 0;
    }
    *blocks = usage.blocks;
    return 1;
}

int Psyz_CardDirectoryStatus(long channel) {
    char device[] = "bu00:", path[1024];
    unsigned int blocks;
    if (channel != 0 && channel != 16) {
        return 0;
    }
    device[2] += channel / 16;
    Psyz_AdjustPath(path, device, sizeof(path));
    return path[0] && directory_usage(path, &blocks);
}

static NativeFile* find_file(int fd) {
    for (unsigned int i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
        if (files[i].active && files[i].fd == fd) {
            return &files[i];
        }
    }
    return NULL;
}

/* ===== firstfile / nextfile: one sorted listing at a time ===== */

typedef struct {
    char** filenames;
    int file_count;
    int capacity;
    int current_index;
    char base_dir[1024];
} DirListing;

static DirListing singleton_dir = {0};

static int compare_strings(const void* a, const void* b) {
    return strcmp(*(const char* const*)a, *(const char* const*)b);
}

static void close_filesearch_handle(void) {
    if (singleton_dir.filenames) {
        for (int i = 0; i < singleton_dir.file_count; i++) {
            free(singleton_dir.filenames[i]);
        }
        free(singleton_dir.filenames);
    }
    singleton_dir.filenames = NULL;
    singleton_dir.file_count = 0;
    singleton_dir.capacity = 0;
    singleton_dir.current_index = 0;
    singleton_dir.base_dir[0] = '\0';
}

static int collect_name(const char* name, const struct stat* status, void* user) {
    (void)status;
    (void)user;
    if (singleton_dir.file_count >= singleton_dir.capacity) {
        int capacity = singleton_dir.capacity ? singleton_dir.capacity * 2 : 16;
        char** grown =
            realloc(singleton_dir.filenames, capacity * sizeof(char*));
        if (!grown) {
            return 0;
        }
        singleton_dir.filenames = grown;
        singleton_dir.capacity = capacity;
    }
    singleton_dir.filenames[singleton_dir.file_count] = strdup(name);
    if (!singleton_dir.filenames[singleton_dir.file_count]) {
        return 0;
    }
    singleton_dir.file_count++;
    return 1;
}

static int open_filesearch_handle(const char* basePath) {
    close_filesearch_handle();
    snprintf(singleton_dir.base_dir, sizeof(singleton_dir.base_dir), "%s",
             basePath);
    if (for_each_file(basePath, collect_name, NULL) != 1) {
        close_filesearch_handle();
        return 0;
    }
    if (singleton_dir.file_count == 0) {
        close_filesearch_handle();
        return 0;
    }
    /* ensure directory entries are stored alphabetically */
    qsort(singleton_dir.filenames, singleton_dir.file_count, sizeof(char*),
          compare_strings);
    singleton_dir.current_index = 0;
    return 1;
}

static int populate_entry(const char* baseDir, struct DIRENTRY* dst,
                          const char* filename) {
    char buf[512];
    char decoded[CARD_NAME_BYTES + 1];
    struct stat fileStat = {0};

    if (!join_path(buf, sizeof(buf), baseDir, filename)) {
        ERRORF("failed to join '%s' and '%s': strings are too large", baseDir,
               filename);
        return 0;
    }
    if (stat(buf, &fileStat) != 0) {
        ERRORF("failed to stat '%s'", buf);
        return 0;
    }
    if (!decode_card_name(decoded, filename)) {
        ERRORF("invalid memory card filename '%s'", filename);
        return 0;
    }
    memset(dst->name, 0, sizeof(dst->name));
    memcpy(dst->name, decoded, strlen(decoded));
    dst->attr = 0x10 | 0x40; /* same as the other platforms */
    dst->size = (long)fileStat.st_size;
    dst->next = NULL;
    dst->system[0] = 0;
    return 1;
}

struct DIRENTRY* my_firstfile(char* dirPath, struct DIRENTRY* firstEntry) {
    char basePath[0x100];
    unsigned int blocks;
    if (!dirPath || !firstEntry) {
        return NULL;
    }
    Psyz_AdjustPath(basePath, dirPath, sizeof(basePath));
    if (!basePath[0] ||
        (card_channel(dirPath) >= 0 && !directory_usage(basePath, &blocks))) {
        return NULL;
    }
    DEBUGF("opendir('%s')", basePath);
    if (!open_filesearch_handle(basePath)) {
        return NULL;
    }
    if (singleton_dir.current_index >= singleton_dir.file_count) {
        return NULL;
    }
    if (!populate_entry(singleton_dir.base_dir, firstEntry,
                        singleton_dir.filenames[singleton_dir.current_index++])) {
        close_filesearch_handle();
        return NULL;
    }
    return firstEntry;
}

struct DIRENTRY* my_nextfile(struct DIRENTRY* outEntry) {
    if (!outEntry || !singleton_dir.filenames) {
        return NULL;
    }
    if (singleton_dir.current_index >= singleton_dir.file_count) {
        close_filesearch_handle();
        return NULL;
    }
    if (!populate_entry(singleton_dir.base_dir, outEntry,
                        singleton_dir.filenames[singleton_dir.current_index++])) {
        close_filesearch_handle();
        return NULL;
    }
    return outEntry;
}

long my_erase(char* path) {
    char adjPath[0x100];
    if (!path || Psyz_CardFileBusy()) {
        return 0;
    }
    Psyz_AdjustPath(adjPath, path, sizeof(adjPath));
    DEBUGF("remove('%s')", adjPath);
    return remove(adjPath) == 0;
}

long my_format(char* fs) {
    char path[1024];
    unsigned int blocks;
    int result = 1;
    if (card_channel(fs) < 0 || fs[5] || Psyz_CardFileBusy()) {
        return 0;
    }
    Psyz_AdjustPath(path, fs, sizeof(path));
    if (!path[0]) {
        return 0;
    }
    if (!open_filesearch_handle(path)) {
        return directory_usage(path, &blocks) && blocks == 0;
    }
    for (int i = 0; i < singleton_dir.file_count; ++i) {
        char filename[1024];
        if (!join_path(filename, sizeof(filename), path,
                       singleton_dir.filenames[i]) ||
            remove(filename) != 0) {
            result = 0;
            break;
        }
    }
    close_filesearch_handle();
    return result;
}

/* ===== open / read / write ===== */

static int open_flags(int flags) {
    int native = 0;
    if ((flags & (FREAD | FWRITE)) == (FREAD | FWRITE)) {
        native |= O_RDWR;
    } else if (flags & (FWRITE | FCREAT)) {
        native |= O_WRONLY;
    } else {
        native |= O_RDONLY;
    }
    if (flags & FAPPEND) {
        native |= O_APPEND;
    }
    if (flags & FTRUNC) {
        native |= O_TRUNC;
    }
    if (flags & FCREAT) {
        native |= O_CREAT;
    }
    return native;
}

/* A new save takes its whole size up front, in 8 KB blocks, like a card. */
static int create_card_file(const char* device, const char* path, int flags) {
    static const char zeros[CARD_BLOCK_BYTES];
    unsigned int requested = (unsigned int)flags >> 16, used;
    char directory[1024], prefix[6];
    int fd;
    if (!requested || requested > CARD_BLOCKS) {
        errno = EINVAL;
        return -1;
    }
    memcpy(prefix, device, 5);
    prefix[5] = 0;
    Psyz_AdjustPath(directory, prefix, sizeof(directory));
    if (!directory_usage(directory, &used) || used + requested > CARD_BLOCKS) {
        errno = ENOSPC;
        return -1;
    }
    fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0666);
    if (fd < 0) {
        return -1;
    }
    for (unsigned int i = 0; i < requested; ++i) {
        if (write(fd, zeros, sizeof(zeros)) != (ssize_t)sizeof(zeros)) {
            close(fd);
            if (remove(path) != 0) {
                ERRORF("cannot remove failed card allocation '%s'", path);
            }
            return -1;
        }
    }
    if (fsync(fd) != 0 || lseek(fd, 0, SEEK_SET) != 0) {
        close(fd);
        if (remove(path) != 0) {
            ERRORF("cannot remove failed card allocation '%s'", path);
        }
        return -1;
    }
    return fd;
}

/* a memory card open that fails says why in the log (the game only prints
 * "MEMCARD READ ERROR FD -1") */
static int card_open_failed(const char* devname, int flags, const char* step) {
    int error = errno;
    printf("[card] open %s flags 0x%X failed at %s: errno %d (%s)\n", devname ? devname : "?",
           (unsigned)flags, step, error, strerror(error));
    errno = error;
    return -1;
}

/* MGS's memcard.c includes <sys/file.h> before PSY-Z's headers, and newlib
 * defines FASYNC there as 0x0040 where PSY-Q has 0x8000: the game asked for
 * FREAD | FASYNC as 0x41, refused, so no save could be written past its
 * creation nor read (2026-12-10). FREAD, FWRITE and FCREAT have the same
 * values in both. */
#define NEWLIB_FASYNC 0x0040

int psyz_open(const char* devname, int flags) {
    char path[1024];
    int channel = card_channel(devname), fd = -1;
    NativeFile* slot = NULL;
    struct stat status;
    if (channel >= 0 && (flags & NEWLIB_FASYNC)) {
        flags = (flags & ~NEWLIB_FASYNC) | FASYNC;
    }
    if (!devname ||
        (channel >= 0 && (!devname[5] || strlen(devname + 5) > CARD_NAME_BYTES))) {
        errno = EINVAL;
        return channel >= 0 ? card_open_failed(devname, flags, "name") : -1;
    }
    if ((strncmp(devname, "bu", 2) == 0 && channel < 0) ||
        (channel >= 0 &&
         (flags & 0xffff & ~(FREAD | FWRITE | FCREAT | FASYNC)))) {
        errno = EINVAL;
        return channel >= 0 ? card_open_failed(devname, flags, "flags") : -1;
    }
    for (unsigned int i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
        if (!files[i].active) {
            slot = &files[i];
            break;
        }
    }
    if (!slot) {
        errno = EMFILE;
        return channel >= 0 ? card_open_failed(devname, flags, "slots") : -1;
    }
    Psyz_AdjustPath(path, devname, sizeof(path));
    if (!path[0]) {
        errno = ENAMETOOLONG;
        return channel >= 0 ? card_open_failed(devname, flags, "path") : -1;
    }
    if (channel >= 0 && (flags & FCREAT)) {
        fd = create_card_file(devname, path, flags);
    } else {
        fd = open(path, open_flags(flags), 0666);
    }
    if (fd < 0) {
        return channel >= 0 ? card_open_failed(path, flags, "open") : -1;
    }
    if (fstat(fd, &status) != 0 || !S_ISREG(status.st_mode)) {
        int error = errno;
        if (channel >= 0) {
            printf("[card] %s: fstat %s, mode 0%o\n", path, error ? strerror(error) : "ok",
                   (unsigned)status.st_mode);
        }
        close(fd);
        errno = EINVAL;
        return channel >= 0 ? card_open_failed(path, flags, "fstat") : -1;
    }
    *slot = (NativeFile){1, fd, flags, channel, (long)status.st_size};
    return fd;
}

int psyz_close(int fd) {
    NativeFile* file = find_file(fd);
    int result;
    if (!file) {
        errno = EBADF;
        return -1;
    }
    result = close(fd);
    if (result == 0) {
        file->active = 0;
    }
    return result;
}

unsigned long psyz_lseek(int fd, unsigned int offset, int flag) {
    if (!find_file(fd)) {
        errno = EBADF;
        return (unsigned long)-1;
    }
    return (unsigned long)lseek(fd, (off_t)offset, flag);
}

static int transfer_result(NativeFile* file, unsigned int bytes, int result) {
    if (file->channel < 0 || !(file->flags & FASYNC) || bytes == 0) {
        return result;
    }
    return Psyz_CardFileComplete(file->channel, bytes, result == (int)bytes)
               ? 0
               : -1;
}

static int valid_transfer(NativeFile* file, unsigned int bytes) {
    long offset;
    if (file->channel < 0) {
        return 1;
    }
    offset = (long)lseek(file->fd, 0, SEEK_CUR);
    return !Psyz_CardFileBusy() && bytes % 128 == 0 && offset >= 0 &&
           offset <= file->size &&
           bytes <= (unsigned long)(file->size - offset);
}

long psyz_read(long fd, void* buffer, long bytes) {
    NativeFile* file = find_file((int)fd);
    if (!file) {
        errno = EBADF;
        return -1;
    }
    if (!buffer || bytes < 0 || !valid_transfer(file, (unsigned int)bytes)) {
        errno = EINVAL;
        return transfer_result(file, (unsigned int)bytes, -1);
    }
    return transfer_result(file, (unsigned int)bytes,
                           (int)read((int)fd, buffer, (size_t)bytes));
}

int psyz_write(int fd, char* buffer, int bytes) {
    NativeFile* file = find_file(fd);
    int result;
    if (!file) {
        errno = EBADF;
        return -1;
    }
    if (!buffer || bytes < 0 || !valid_transfer(file, (unsigned int)bytes)) {
        errno = EINVAL;
        return transfer_result(file, (unsigned int)bytes, -1);
    }
    result = (int)write(fd, buffer, (size_t)bytes);
    if (file->channel >= 0 && result >= 0 && fsync(fd) != 0) {
        result = -1;
    }
    return transfer_result(file, (unsigned int)bytes, result);
}

long psyz_ioctl(int fd, int com, int arg) {
    (void)fd;
    (void)com;
    (void)arg;
    NOT_IMPLEMENTED;
    return -1;
}
