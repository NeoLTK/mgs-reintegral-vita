/* Entry point of the RE:INTEGRAL port to the PS Vita.
 *
 * RE:INTEGRAL's own main() (src/main.c, compiled as reintegral_main) parses
 * the command line, checks the discs and starts the game. The Vita has no
 * command line, so it comes from ux0:data/mgs/args.txt, with the discs looked
 * up next to it by default:
 *
 *   ux0:data/mgs/disc1.cue (+ .bin)   Metal Gear Solid Integral, SLPM-86247
 *   ux0:data/mgs/disc2.cue (+ .bin)   Disc 2, SLPM-86248 (optional)
 *
 * (disk1 and disk2 work too, see OtherSpelling)
 *
 * The game then runs as fiber 0 on this thread (see vita_threads.c). */

#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "vita_gpu_thread.h"
#include "vita_port.h"
#include "vita_profile.h"
#include "vita_settings.h"
#include "vita_shader.h"

/* newlib's heap. SDL's GXM renderer allocates its own memory blocks. */
int _newlib_heap_size_user = 128 * 1024 * 1024;

extern int reintegral_main(int argc, char** argv);

#define MAX_ARGS 64
static char* host_argv[MAX_ARGS + 1];
static int host_argc;
static char args_text[4096];

static void SDLCALL LogToStdout(void* userdata, int category,
                                SDL_LogPriority priority, const char* message) {
    (void)userdata;
    (void)category;
    (void)priority;
    fputs(message, stdout);
    fputc('\n', stdout);
}

static int FileExists(const char* path) {
    SceIoStat st;
    return sceIoGetstat(path, &st) >= 0;
}

/* The disc images are looked up as disc1 and disc2; the other spelling,
 * disk1 and disk2, works too, whichever the files have and their .cue's FILE
 * line gives: a file whose name starts with one is opened with the other
 * when it is not there. Both readers of a .cue and of its image open them
 * with fopen (src/mgs_safety.c, PsyZ's libcd.c), wrapped here by the linker.
 * Returns 0 for any other name. */
static int OtherSpelling(const char* path, char* other, size_t size) {
    const char* slash = strrchr(path, '/');
    size_t length = strlen(path), name = slash ? (size_t)(slash - path) + 1 : 0;
    if (length >= size || length < name + 4 || strncasecmp(path + name, "dis", 3) != 0 ||
        !strchr("cCkK", path[name + 3])) {
        return 0;
    }
    memcpy(other, path, length + 1);
    other[name + 3] ^= 'c' ^ 'k'; /* one bit, the same for capitals */
    return 1;
}

static int DiscFileExists(const char* path) {
    char other[256];
    return FileExists(path) || (OtherSpelling(path, other, sizeof(other)) && FileExists(other));
}

FILE* __real_fopen(const char* path, const char* mode);
FILE* __wrap_fopen(const char* path, const char* mode) {
    char other[256];
    FILE* file = __real_fopen(path, mode);
    if (!file && mode[0] == 'r' && OtherSpelling(path, other, sizeof(other))) {
        file = __real_fopen(other, mode);
    }
    return file;
}

/* --vita-* options belong to this port: RE:INTEGRAL's parser rejects
 * unknown options, so they are kept apart from its command line */
#define MAX_VITA_FLAGS 64
static const char* vita_flags[MAX_VITA_FLAGS];
static int vita_flag_count;

static void AddArg(const char* arg) {
    if (strncmp(arg, "--vita-", 7) == 0) {
        if (vita_flag_count < MAX_VITA_FLAGS) {
            vita_flags[vita_flag_count++] = arg;
        }
        return;
    }
    if (host_argc < MAX_ARGS) {
        host_argv[host_argc++] = (char*)arg;
    }
}

static int HasArg(const char* name) {
    for (int i = 1; i < host_argc; ++i) {
        if (strcmp(host_argv[i], name) == 0) {
            return 1;
        }
    }
    for (int i = 0; i < vita_flag_count; ++i) {
        if (strcmp(vita_flags[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

/* args.txt: options separated by blanks or newlines, "double quotes" around
 * values with spaces, '#' to the end of the line is a comment. */
static void ParseArgsFile(void) {
    FILE* file = fopen(VITA_DATA_DIR "/args.txt", "r");
    char* p = args_text;
    size_t n;
    if (!file) {
        return;
    }
    n = fread(args_text, 1, sizeof(args_text) - 1, file);
    fclose(file);
    args_text[n] = 0;
    while (*p) {
        char quote = 0;
        char* start;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            ++p;
        }
        if (!*p) {
            break;
        }
        if (*p == '#') {
            while (*p && *p != '\n') {
                ++p;
            }
            continue;
        }
        if (*p == '"') {
            quote = *p++;
        }
        start = p;
        while (*p && (quote ? *p != quote
                            : !(*p == ' ' || *p == '\t' || *p == '\r' ||
                                *p == '\n'))) {
            ++p;
        }
        if (*p) {
            *p++ = 0;
        }
        AddArg(start);
    }
    printf("[vita] options read from " VITA_DATA_DIR "/args.txt\n");
}

static const char* VitaArgValue(const char* prefix);

/* removes an option and its value from RE:INTEGRAL's command line */
static void RemoveArg(const char* name) {
    for (int i = 1; i < host_argc; ++i) {
        if (strcmp(host_argv[i], name) == 0) {
            int n = i + 1 < host_argc ? 2 : 1;
            memmove(&host_argv[i], &host_argv[i + n], (size_t)(host_argc - i - n) * sizeof(host_argv[0]));
            host_argc -= n;
            --i;
        }
    }
}

/* the options menu's Continue (or --vita-test-continue): the last save used
 * (vita_card.c), booted by RE:INTEGRAL's --load-checkpoint, which starts
 * from the title stage only. Without a valid save the game starts as usual. */
#define CONTINUE_PATH VITA_DATA_DIR "/continue.bin"

static void AddContinue(void) {
    int disc = Vita_CardPrepareContinue(CONTINUE_PATH);
    if (!disc) {
        printf("[vita] continue: no valid last save, the game starts as usual\n");
        return;
    }
    if (disc == 2 && !HasArg("--disc-two")) {
        printf("[vita] continue: the last save needs Disc 2, the game starts as usual\n");
        Vita_CardCancelContinue();
        Vita_NoticeDiscTwo();
        return;
    }
    RemoveArg("--stage");
    RemoveArg("--stage-map");
    AddArg("--load-checkpoint");
    AddArg(CONTINUE_PATH);
}

static void BuildArguments(int continuing) {
    host_argc = 0;
    AddArg("mgs-integral-vita");
    ParseArgsFile();
    if (HasArg("--vita-selftest") || HasArg("--vita-shadertest")) {
        host_argv[host_argc] = NULL;
        return;
    }
    /* tests: memory cards of their own, the player's saves left alone */
    Vita_CardSetRoot(VitaArgValue("--vita-card-root="));
    if (!HasArg("--disc")) {
        AddArg("--disc");
        AddArg(VITA_DATA_DIR "/disc1.cue");
    }
    /* both files, or Continue on a Disc 2 save could not even start (the
     * title screen then says what is missing); --vita-test-no-disc-two: as
     * without Disc 2 (tests of its messages) */
    if (!HasArg("--disc-two") && !HasArg("--vita-test-no-disc-two") &&
        DiscFileExists(VITA_DATA_DIR "/disc2.cue") && DiscFileExists(VITA_DATA_DIR "/disc2.bin")) {
        AddArg("--disc-two");
        AddArg(VITA_DATA_DIR "/disc2.cue");
    }
    if (continuing || HasArg("--vita-test-continue")) {
        AddContinue();
    }
    /* the picture of a game without args.txt, as the menus' default values
     * (vita_settings.c) make it: 4:3, drawn at the output's resolution */
    if (!HasArg("--resolution") && !HasArg("--widescreen")) {
        AddArg("--resolution");
        AddArg("960x720");
    }
    host_argv[host_argc] = NULL;
}

static void OpenLog(void) {
    FILE* truncate = fopen(VITA_DATA_DIR "/log.txt", "w");
    if (truncate) {
        fclose(truncate);
    }
    /* both streams append, so neither overwrites what the other wrote */
    freopen(VITA_DATA_DIR "/log.txt", "a", stdout);
    freopen(VITA_DATA_DIR "/log.txt", "a", stderr);
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    /* the memory card writes themselves move to a background thread */
    Vita_LogStartAsync(VITA_DATA_DIR "/log.txt");
}

/* The highest clocks the system grants: 444 MHz CPU, 222 MHz GPU (500 MHz
 * CPU only if an overclocking plugin allows it). Each request is read back:
 * a plugin may impose its own profile. */
static void SetClocks(void) {
    int r;
    printf("[vita] clocks at start: arm %d bus %d gpu %d xbar %d MHz\n",
           scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(),
           scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency());
    r = scePowerSetArmClockFrequency(444);
    printf("[vita] arm 444: 0x%08X -> %d MHz\n", (unsigned)r, scePowerGetArmClockFrequency());
    r = scePowerSetArmClockFrequency(500);
    printf("[vita] arm 500: 0x%08X -> %d MHz\n", (unsigned)r, scePowerGetArmClockFrequency());
    if (scePowerGetArmClockFrequency() < 444) {
        scePowerSetArmClockFrequency(444);
    }
    r = scePowerSetBusClockFrequency(222);
    printf("[vita] bus 222: 0x%08X -> %d MHz\n", (unsigned)r, scePowerGetBusClockFrequency());
    r = scePowerSetGpuXbarClockFrequency(166);
    printf("[vita] xbar 166: 0x%08X -> %d MHz\n", (unsigned)r,
           scePowerGetGpuXbarClockFrequency());
    r = scePowerSetGpuClockFrequency(222);
    printf("[vita] gpu 222: 0x%08X -> %d MHz\n", (unsigned)r, scePowerGetGpuClockFrequency());
    printf("[vita] clocks: arm %d bus %d gpu %d xbar %d MHz\n", scePowerGetArmClockFrequency(),
           scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency(),
           scePowerGetGpuXbarClockFrequency());
}

/* defined by the GXM renderer; absent (weak, NULL) from software builds */
extern int vita_gxm_gpu_timing __attribute__((weak));
extern int vita_gxm_fb_tight __attribute__((weak));
extern int vita_gxm_scale_override __attribute__((weak));
extern int vita_gxm_vram_cdram __attribute__((weak));

int vita_test_codec_skip; /* --vita-test-codec-skip (menu/radio.c) */

/* Where the threads run. The game thread, which also runs the PS1 tasks as
 * fibers, stays on the first core: free to move, it could land on the render
 * thread's core and keep it from running, at the same priority (the Vita
 * never shares a core between threads of one priority). The system's core
 * (core 3, shared with SceShell and its plugins) takes threads that bear
 * being held up, the log writer and the audio mixer (vita_audio.c): the
 * kernel refuses it to a game (0x80028025) unless the CapUnlocker plugin is
 * installed, and they then stay where they are. --vita-game-any-core and
 * --vita-no-core3 keep the previous placement (measurements). */
int vita_core3 = 1;

static void PlaceThreads(void) {
    if (!HasArg("--vita-game-any-core")) {
        int r = sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(),
                                                     SCE_KERNEL_CPU_MASK_USER_0);
        printf("[vita] game thread on the first core: %s\n", r >= 0 ? "yes" : "refused");
    }
    vita_core3 = !HasArg("--vita-no-core3");
    if (vita_core3) {
        int r = Vita_LogSetCores(SCE_KERNEL_CPU_MASK_SYSTEM);
        printf("[vita] log writer on the system's core (core 3): %s\n",
               r >= 0 ? "yes" : "refused, stays on the third core");
    }
}

int vita_stealth;           /* --vita-stealth: the stealth camouflage, for tests (game/gamed.c) */
int vita_test_stealth_only; /* --vita-test-stealth-only: and no other item */

/* the value of a --vita-name=value option, or NULL */
static const char* VitaArgValue(const char* prefix) {
    size_t length = strlen(prefix);
    for (int i = 0; i < vita_flag_count; ++i) {
        if (strncmp(vita_flags[i], prefix, length) == 0) {
            return vita_flags[i] + length;
        }
    }
    return NULL;
}

static int HostMain(void) {
    int code;
    Vita_SettingsStart(); /* args.txt's, which the menus write */
    if (HasArg("--vita-gpu-timing") && &vita_gxm_gpu_timing) {
        vita_gxm_gpu_timing = 1;
    }
    if (HasArg("--vita-fb-tight") && &vita_gxm_fb_tight) {
        vita_gxm_fb_tight = 1;
    }
    if (HasArg("--vita-fb-pow2") && &vita_gxm_fb_tight) {
        vita_gxm_fb_tight = 0; /* fb rows padded to a power of two */
    }
    /* the internal scale, 3 or 2, whatever the output size (RE:INTEGRAL
     * derives it from --resolution) */
    if (&vita_gxm_scale_override) {
        vita_gxm_scale_override = 3 - Vita_SettingValue(SET_SCALE);
    }
    if (HasArg("--vita-vram-lpddr") && &vita_gxm_vram_cdram) {
        vita_gxm_vram_cdram = 0;
    }
    printf("[vita] command line:");
    for (int i = 0; i < host_argc; ++i) {
        printf(" %s", host_argv[i]);
    }
    printf("\n");
    {
        /* what one profiler clock read costs: the renderer reads two per
         * primitive unless "profprims 0" */
        extern uint64_t Vita_ProfileNow(void);
        uint64_t t0 = Vita_ProfileNow(), t1;
        for (int i = 0; i < 10000; ++i) {
            (void)Vita_ProfileNow();
        }
        t1 = Vita_ProfileNow();
        printf("[vita] profiler clock read: %.3f us\n", (double)(t1 - t0) / 10000.0);
    }
    if (HasArg("--vita-selftest")) {
        code = Vita_SelfTest();
        Vita_ThreadsReport();
        return code;
    }
    if (HasArg("--vita-shadertest")) {
        return Vita_ShaderTest();
    }
    /* test hook: open each save of bu00 as the game's load does (vita_file.c) */
    if (HasArg("--vita-test-card")) {
        extern int psyz_open(const char* devname, int flags);
        extern int psyz_close(int fd);
        DIR* dir = opendir("bu00");
        struct dirent* entry;
        printf("[card test] bu00: %s\n", dir ? "opened" : "cannot open");
        while (dir && (entry = readdir(dir)) != NULL) {
            char device[300];
            struct stat st;
            int fd;
            if (entry->d_name[0] == '.') {
                continue;
            }
            snprintf(device, sizeof(device), "bu00:%s", entry->d_name);
            {
                char path[300];
                snprintf(path, sizeof(path), "bu00/%s", entry->d_name);
                fd = open(path, O_RDONLY);
                printf("[card test] newlib open %s: %d", path, fd);
                if (fd >= 0) {
                    int r = fstat(fd, &st);
                    printf(", fstat %d mode 0%o size %ld", r, (unsigned)st.st_mode, (long)st.st_size);
                    close(fd);
                }
                printf("\n");
            }
            fd = psyz_open(device, 0x0001 | 0x8000); /* FREAD | FASYNC */
            printf("[card test] psyz_open %s: %d\n", device, fd);
            if (fd >= 0) {
                psyz_close(fd);
            }
        }
        if (dir) {
            closedir(dir);
        }
    }
    /* the SPU's reverb and final mix on the second core, unless the setting
     * says otherwise */
    if (Vita_SettingValue(SET_MIXER)) {
        extern int vita_audio_threaded;
        vita_audio_threaded = 0;
    }
    /* 46 ms of sound queued instead of 81 (vita_audio.c) */
    if (Vita_SettingValue(SET_LATENCY)) {
        extern int vita_audio_queue_frames;
        vita_audio_queue_frames = 2048;
    }
    /* the log's reports each second and cmd.txt (vita_profile.h) */
    if (HasArg("--vita-profile")) {
        vita_profile = 1;
        printf("[vita] a report each second in this log (--vita-profile)\n");
    }
    if (HasArg("--vita-stealth")) {
        vita_stealth = 1;
    }
    if (HasArg("--vita-test-stealth-only")) {
        vita_test_stealth_only = 1;
    }
    /* test hook: skip the first Codec line in its voice-request window
     * (menu/radio.c VitaTestCodecSkip) */
    if (HasArg("--vita-test-codec-skip")) {
        vita_test_codec_skip = 1;
    }
    /* test hook: each copied ordering table drawn 12 ms late on the GPU
     * thread, while the game's next frame runs (vita_gpu_thread.c) */
    if (HasArg("--vita-test-gpu-delay")) {
        extern int vita_test_gpu_delay;
        vita_test_gpu_delay = 1;
    }
    /* the PS1 GPU queue on the third core, unless the setting says otherwise */
    if (!Vita_SettingValue(SET_GPU_THREAD)) {
        Vita_GpuThreadInstall();
    }
    code = reintegral_main(host_argc, host_argv);
    printf("[vita] RE:INTEGRAL returned %d\n", code);
    Vita_ThreadsReport();
    return code;
}

int main(int argc, char** argv) {
    SceKernelFreeMemorySizeInfo memory = {.size = sizeof(memory)};
    int code, choice = 1, request;
    (void)argc;
    (void)argv;

    sceIoMkdir(VITA_DATA_DIR, 0777);
    OpenLog();
    printf("[vita] RE:INTEGRAL for PS Vita\n");
    SetClocks();
    if (chdir(VITA_DATA_DIR) != 0) {
        printf("[vita] chdir(" VITA_DATA_DIR ") failed\n");
    }
    if (sceKernelGetFreeMemorySize(&memory) >= 0) {
        printf("[vita] free memory: user %u KB, cdram %u KB, phycont %u KB\n",
               memory.size_user / 1024, memory.size_cdram / 1024,
               memory.size_phycont / 1024);
    }

    SDL_SetMainReady();
    SDL_SetLogOutputFunction(LogToStdout, NULL);
    /* the LiveArea's items: Options opens the menu, which edits args.txt
     * before it is read; Continue starts at the last save used */
    request = Vita_LiveAreaRequest();
    if (request == VITA_LIVEAREA_OPTIONS && !(choice = Vita_OptionsMenu())) {
        printf("[vita] back to the LiveArea\n");
        Vita_LogFlush();
        sceKernelExitProcess(0);
        return 0;
    }
    if (request == VITA_LIVEAREA_CONTINUE) {
        choice = 2;
    }
    BuildArguments(choice == 2);
    PlaceThreads();
    /* the LiveArea's Continue item, shown only with a save to continue */
    {
        extern int vita_test_livearea;
        vita_test_livearea = HasArg("--vita-test-livearea");
        Vita_LiveAreaSyncContinue();
    }
    code = Vita_ThreadsRunHost(HostMain);
    printf("[vita] exit %d\n", code);
    Vita_LogFlush();
    sceKernelExitProcess(code < 0 ? 1 : code);
    return code;
}
