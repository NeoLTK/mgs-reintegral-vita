#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psyz/audio.h>
#include "vita_gpu_thread.h"
#include "vita_port.h"
#include "vita_profile.h"

/* a frame slower than this is a visible hitch (two 30 fps frames) */
#define HITCH_US 50000

static const char* const names[VPROF_COUNT] = {
    "game", "upload", "render", "present", "audio", "vsync", "io", "debug",
    "pump", "video", "cdvbl", "kernel", "xfer", "gpuwait", "svc", "kpoll",
    "mix"};
static uint64_t totals[VPROF_COUNT];
static unsigned counts[VPROF_COUNT];
static unsigned audio_frames;
static uint64_t window_start;

/* the current frame's slots, and those of the slowest frame of the window */
static uint64_t frame_slots[VPROF_COUNT];
static uint64_t worst_slots[VPROF_COUNT];
static uint64_t worst_frame_us, last_frame_end;
static unsigned hitches;
int vita_profile;
static SceUID game_thread = -1;
/* the core the game thread ran on at each frame boundary (4: unknown), and
 * its core changes, for the report (vita_main.c PlaceThreads) */
static unsigned game_cores[5];
static int game_moves_seen = -1, game_moves;

static void CountGameCore(void) {
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (sceKernelGetThreadInfo(game_thread, &info) < 0) {
        return;
    }
    game_cores[info.currentCpuId >= 0 && info.currentCpuId < 4 ? info.currentCpuId : 4]++;
    if (game_moves_seen >= 0) {
        game_moves += info.changeCpuCount - game_moves_seen;
    }
    game_moves_seen = info.changeCpuCount;
}

uint64_t Vita_ProfileNow(void) { return sceKernelGetProcessTimeWide(); }

/* "actorprof N": the game's actors whose update takes N ms or more, by
 * source file (libgv/actor.c GV_ExecActorSystem times each one while this is
 * not 0) */
int vita_actor_profile;

void Vita_ActorTimed(const char* name, unsigned us) {
    if (us >= (unsigned)vita_actor_profile * 1000u) {
        printf("[actor] %s %.1f ms\n", name ? name : "?", us / 1000.0);
    }
}

void Vita_ProfileAdd(int slot, uint64_t microseconds) {
    if (slot >= 0 && slot < VPROF_COUNT) {
        /* the game thread and the GPU thread both report */
        __atomic_fetch_add(&totals[slot], microseconds, __ATOMIC_RELAXED);
        __atomic_fetch_add(&counts[slot], 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&frame_slots[slot], microseconds, __ATOMIC_RELAXED);
    }
}

static int OnGameThread(void) {
    return game_thread >= 0 && sceKernelGetThreadId() == game_thread;
}

static void ResetWindow(uint64_t now) {
    for (int i = 0; i < VPROF_COUNT; ++i) {
        totals[i] = 0;
        counts[i] = 0;
    }
    audio_frames = 0;
    hitches = 0;
    worst_frame_us = 0;
    window_start = now;
}

void Vita_ProfileReport(const char* tag) {
    uint64_t now = Vita_ProfileNow();
    unsigned frames = counts[VPROF_PRESENT] ? counts[VPROF_PRESENT] : 1;
    char line[400];
    int n = snprintf(line, sizeof(line), "[prof] %s %u frames in %.0f ms:",
                     tag, counts[VPROF_PRESENT],
                     window_start ? (now - window_start) / 1000.0 : 0.0);
    for (int i = 0; i < VPROF_COUNT && n > 0 && n < (int)sizeof(line); ++i) {
        n += snprintf(line + n, sizeof(line) - n, " %s %.2f", names[i],
                      totals[i] / 1000.0 / frames);
    }
    if (n > 0 && n < (int)sizeof(line)) {
        snprintf(line + n, sizeof(line) - n, " ms/frame, %u audio samples",
                 audio_frames);
    }
    printf("%s\n", line); /* one write, not two (vita_main.c OpenLog) */
    n = snprintf(line, sizeof(line), "[prof] %u hitches > %d ms, slowest frame %.1f ms:",
                 hitches, HITCH_US / 1000, worst_frame_us / 1000.0);
    for (int i = 0; i < VPROF_COUNT && n > 0 && n < (int)sizeof(line); ++i) {
        n += snprintf(line + n, sizeof(line) - n, " %s %.1f", names[i],
                      worst_slots[i] / 1000.0);
    }
    printf("%s\n", line); /* one write, not two (vita_main.c OpenLog) */
    {
        PsyzAudioStats audio;
        if (Psyz_AudioStats(&audio) == 0) {
            printf("[audio] underruns %u (%u frames), %u frames queued\n",
                   audio.starvation_events, audio.starved_frames, audio.queued_frames);
        }
    }
    printf("[prof] clocks: arm %d bus %d gpu %d xbar %d MHz\n", scePowerGetArmClockFrequency(),
           scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency(),
           scePowerGetGpuXbarClockFrequency());
    if (game_thread >= 0) {
        printf("[prof] game thread per core: %u %u %u %u (unknown %u), core changes %d\n",
               game_cores[0], game_cores[1], game_cores[2], game_cores[3], game_cores[4],
               game_moves);
        memset(game_cores, 0, sizeof(game_cores));
        game_moves = 0;
    }
    Vita_GpuThreadCopyReport();
    Vita_RenderStatsReport(counts[VPROF_PRESENT]);
    ResetWindow(now);
}

/* debug commands written by the PC (VitaBridge) into ux0:data/mgs/cmd.txt:
 * read, deleted, and handed line by line to the renderer, but "autosave"
 * (vita_autosave.c), run here on the game's thread */
void Vita_AutosaveDebug(void);

/* cmd.txt, read on the log writer's thread (vita_log.c) so that no memory
 * card access holds up a frame (measured: up to 33 ms behind other writes),
 * its text handed to the game thread; without that thread, read here */
static char mailbox[512];
static volatile int mailbox_full;

static int ReadCommandFile(char* text, int size) {
    static const char path[] = VITA_DATA_DIR "/cmd.txt";
    SceIoStat st;
    SceUID fd;
    int n;
    if (sceIoGetstat(path, &st) < 0) {
        return 0;
    }
    fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) {
        return 0;
    }
    n = sceIoRead(fd, text, size - 1);
    sceIoClose(fd);
    sceIoRemove(path);
    if (n <= 0) {
        return 0;
    }
    text[n] = 0;
    return n;
}

void Vita_CommandsPoll(void) {
    if (!mailbox_full && ReadCommandFile(mailbox, sizeof(mailbox))) {
        __sync_synchronize();
        mailbox_full = 1;
    }
}

static void PollCommands(void) {
    char text[512];
    if (Vita_LogAsync()) {
        if (!mailbox_full) {
            return;
        }
        __sync_synchronize();
        memcpy(text, mailbox, sizeof(text));
        __sync_synchronize();
        mailbox_full = 0;
    } else if (!ReadCommandFile(text, sizeof(text))) {
        return;
    }
    for (char* line = strtok(text, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        printf("[cmd] %s\n", line);
        if (strcmp(line, "autosave") == 0) {
            Vita_AutosaveDebug();
        } else if (strncmp(line, "actorprof", 9) == 0) {
            vita_actor_profile = atoi(line + 9);
            printf("[actor] actors of %d ms or more logged%s\n", vita_actor_profile,
                   vita_actor_profile ? "" : ": off");
        } else if (strncmp(line, "vramcopy", 8) == 0) {
            vita_vram_copy = atoi(line + 8);
            printf("[vram copy] %s\n", !(vita_vram_copy & 1) ? "off: StoreImage and DrawSync(0) wait"
                                       : (vita_vram_copy & 2) ? "on, each answer checked"
                                                              : "on");
        } else if (Vita_RenderCommand) {
            Vita_RenderCommand(line);
        }
    }
}

/* -Wl,--wrap=Psyz_SpuPullSamplesServiced: the SPU emulation's whole cost */
void __real_Psyz_SpuPullSamplesServiced(short* out, int num_frames,
                                        void (*service)(void));
void __wrap_Psyz_SpuPullSamplesServiced(short* out, int num_frames,
                                        void (*service)(void)) {
    uint64_t t0 = Vita_ProfileNow();
    __real_Psyz_SpuPullSamplesServiced(out, num_frames, service);
    Vita_ProfileAdd(VPROF_AUDIO, Vita_ProfileNow() - t0);
    audio_frames += (unsigned)num_frames;
}

/* -Wl,--wrap=Psyz_SpuPullFramesServiced: the SPU's front stage, when the
 * mixer thread runs the back stage (VPROF_MIX) */
struct PsyzSpuFrame;
void __real_Psyz_SpuPullFramesServiced(struct PsyzSpuFrame* out, int num_frames,
                                       void (*service)(void));
void __wrap_Psyz_SpuPullFramesServiced(struct PsyzSpuFrame* out, int num_frames,
                                       void (*service)(void)) {
    uint64_t t0 = Vita_ProfileNow();
    __real_Psyz_SpuPullFramesServiced(out, num_frames, service);
    Vita_ProfileAdd(VPROF_AUDIO, Vita_ProfileNow() - t0);
    audio_frames += (unsigned)num_frames;
}

/* -Wl,--wrap of the steps of psyz's VSync(0) */
#define WRAP_VOID(fn, slot)                                  \
    void __real_##fn(void);                                  \
    void __wrap_##fn(void) {                                 \
        uint64_t t0 = Vita_ProfileNow();                     \
        __real_##fn();                                       \
        Vita_ProfileAdd(slot, Vita_ProfileNow() - t0);       \
    }
WRAP_VOID(Psyz_AudioPump, VPROF_PUMP)
WRAP_VOID(Psyz_CdVBlank, VPROF_CDVBL)
WRAP_VOID(Psyz_KernelVBlank, VPROF_KERNEL)
WRAP_VOID(Psyz_KernelPoll, VPROF_KPOLL)

int __real_Psyz_VideoVSync(int mode);
int __wrap_Psyz_VideoVSync(int mode) {
    uint64_t t0;
    int r;
    if (mode != 0) {
        return __real_Psyz_VideoVSync(mode);
    }
    t0 = Vita_ProfileNow();
    r = __real_Psyz_VideoVSync(mode);
    Vita_ProfileAdd(VPROF_VIDEO, Vita_ProfileNow() - t0);
    return r;
}

/* -Wl,--wrap=fread/fseek: file I/O done by the game thread itself */
size_t __real_fread(void* buf, size_t size, size_t count, FILE* file);
size_t __wrap_fread(void* buf, size_t size, size_t count, FILE* file) {
    uint64_t t0;
    size_t r;
    if (!OnGameThread()) {
        return __real_fread(buf, size, count, file);
    }
    t0 = Vita_ProfileNow();
    r = __real_fread(buf, size, count, file);
    Vita_ProfileAdd(VPROF_IO, Vita_ProfileNow() - t0);
    return r;
}

int __real_fseek(FILE* file, long offset, int whence);
int __wrap_fseek(FILE* file, long offset, int whence) {
    uint64_t t0;
    int r;
    if (!OnGameThread()) {
        return __real_fseek(file, offset, whence);
    }
    t0 = Vita_ProfileNow();
    r = __real_fseek(file, offset, whence);
    Vita_ProfileAdd(VPROF_IO, Vita_ProfileNow() - t0);
    return r;
}

/* -Wl,--wrap=VSync: the PSY-Q frame boundary, game work measured between */
int __real_VSync(int mode);
int __wrap_VSync(int mode) {
    static uint64_t last_end;
    static unsigned polls;
    uint64_t t0 = Vita_ProfileNow();
    int r;
    if (mode != 0) {
        return __real_VSync(mode);
    }
    if (game_thread < 0) {
        game_thread = sceKernelGetThreadId();
    }
    if (last_end) {
        Vita_ProfileAdd(VPROF_GAME, t0 - last_end);
    }
    r = __real_VSync(mode);
    last_end = Vita_ProfileNow();
    Vita_ProfileAdd(VPROF_VSYNC, last_end - t0);

    /* the frame that just ended: is it the slowest of the window? */
    if (last_frame_end) {
        uint64_t frame_us = last_end - last_frame_end;
        if (frame_us > HITCH_US) {
            hitches++;
        }
        if (frame_us > worst_frame_us) {
            worst_frame_us = frame_us;
            memcpy(worst_slots, frame_slots, sizeof(worst_slots));
        }
    }
    last_frame_end = last_end;
    memset(frame_slots, 0, sizeof(frame_slots));
    if (vita_profile) {
        CountGameCore(); /* a system call each frame, for the report only */
    }

    if (vita_profile && ++polls % 30 == 0) {
        uint64_t t = Vita_ProfileNow();
        PollCommands();
        Vita_ProfileAdd(VPROF_DEBUG, Vita_ProfileNow() - t);
    }
    /* the self-test reports on its own schedule; the game every 60 frames,
     * with --vita-profile (otherwise the window only starts again) */
    if (counts[VPROF_PRESENT] >= 60) {
        uint64_t t = Vita_ProfileNow();
        if (vita_profile) {
            Vita_ProfileReport("game");
        } else {
            ResetWindow(t);
        }
        Vita_ProfileAdd(VPROF_DEBUG, Vita_ProfileNow() - t);
    }
    return r;
}
