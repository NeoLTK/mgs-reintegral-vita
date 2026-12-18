/* Asynchronous log for ux0:data/mgs/log.txt.
 *
 * stdout and stderr are reopened on the log file (vita_main.c), but their
 * writes never reach the memory card from the calling thread: newlib's
 * _write_r is wrapped (-Wl,--wrap=_write_r) and, for those two descriptors,
 * copies the bytes into a ring buffer. A low-priority thread on another core
 * writes the ring to the file. A memory card write can take tens of
 * milliseconds; done from the game thread, every log line was a hitch.
 *
 * Lines are lost only if the ring overflows (counted and reported) or if the
 * process dies before the writer's next pass (at most ~100 ms of log). */

#include <psp2/io/fcntl.h>
#include <psp2/kernel/threadmgr.h>
#include <reent.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include "vita_port.h"
#include "vita_profile.h"

#define RING_BYTES (256u * 1024u)
#define CHUNK_BYTES (16u * 1024u)

static char ring[RING_BYTES];
static unsigned head, tail; /* free-running byte counts, under `lock` */
static unsigned dropped;
static SceKernelLwMutexWork lock;
static SceUID file = -1, writer = -1;
static int out_fd = -1, err_fd = -1;
static volatile int running;

static void Push(const char* data, unsigned n) {
    unsigned room, first;
    sceKernelLockLwMutex(&lock, 1, NULL);
    room = RING_BYTES - (head - tail);
    if (n > room) {
        dropped += n - room;
        n = room;
    }
    first = RING_BYTES - head % RING_BYTES;
    if (first > n) {
        first = n;
    }
    memcpy(ring + head % RING_BYTES, data, first);
    memcpy(ring, data + first, n - first);
    head += n;
    sceKernelUnlockLwMutex(&lock, 1);
}

/* writes what the ring holds; returns false when it was empty */
static int Drain(void) {
    static char chunk[CHUNK_BYTES];
    unsigned n, first, lost;
    sceKernelLockLwMutex(&lock, 1, NULL);
    n = head - tail;
    if (n > CHUNK_BYTES) {
        n = CHUNK_BYTES;
    }
    first = RING_BYTES - tail % RING_BYTES;
    if (first > n) {
        first = n;
    }
    memcpy(chunk, ring + tail % RING_BYTES, first);
    memcpy(chunk + first, ring, n - first);
    tail += n;
    lost = dropped;
    dropped = 0;
    sceKernelUnlockLwMutex(&lock, 1);
    if (lost) {
        char note[64];
        int len = snprintf(note, sizeof(note), "\n[log] %u bytes dropped\n", lost);
        sceIoWrite(file, note, len);
    }
    if (n) {
        sceIoWrite(file, chunk, n);
    }
    return n != 0;
}

static int WriterThread(SceSize args, void* argp) {
    unsigned pass = 0;
    (void)args;
    (void)argp;
    while (running) {
        while (Drain()) {
        }
        /* the debug commands' file (with --vita-profile), read here rather
         * than on the game thread, where a memory card access could hold up
         * a frame */
        if (vita_profile && ++pass % 5 == 0) {
            Vita_CommandsPoll();
        }
        sceKernelDelayThread(100 * 1000);
    }
    return 0;
}

int Vita_LogAsync(void) {
    return running;
}

ssize_t __real__write_r(struct _reent* r, int fd, const void* buf, size_t n);
ssize_t __wrap__write_r(struct _reent* r, int fd, const void* buf, size_t n) {
    if (running && (fd == out_fd || fd == err_fd)) {
        Push(buf, (unsigned)n);
        return (ssize_t)n;
    }
    return __real__write_r(r, fd, buf, n);
}

/* after stdout and stderr were reopened on `path` */
void Vita_LogStartAsync(const char* path) {
    SceUID thread;
    file = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (file < 0) {
        return; /* stays synchronous */
    }
    sceKernelCreateLwMutex(&lock, "mgs_log", 0, 0, NULL);
    /* lowest user priority (191), on the third core: the game runs on the
     * first. (A relative priority such as 0x10000100 + 60 is refused.) */
    thread = sceKernelCreateThread("mgs_log", WriterThread, 191, 0x4000, 0,
                                   SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (thread < 0) {
        printf("[log] writer thread: 0x%08X, log stays synchronous\n", (unsigned)thread);
        sceIoClose(file);
        file = -1;
        return;
    }
    fflush(stdout);
    fflush(stderr);
    out_fd = fileno(stdout);
    err_fd = fileno(stderr);
    running = 1;
    writer = thread;
    sceKernelStartThread(thread, 0, NULL);
    printf("[log] asynchronous (stdout fd %d, stderr fd %d)\n", out_fd, err_fd);
}

/* the writer on other cores (vita_main.c: the system's core when allowed):
 * the old mask, or a negative error */
int Vita_LogSetCores(int mask) {
    return writer >= 0 ? sceKernelChangeThreadCpuAffinityMask(writer, mask) : -1;
}

/* writes everything logged so far (exit, fatal errors) */
void Vita_LogFlush(void) {
    if (!running) {
        return;
    }
    fflush(stdout);
    fflush(stderr);
    while (Drain()) {
    }
}
