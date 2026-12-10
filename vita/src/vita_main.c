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
 * The game then runs as fiber 0 on this thread (see vita_threads.c). */

#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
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

/* --vita-* options belong to this port: RE:INTEGRAL's parser rejects
 * unknown options, so they are kept apart from its command line */
#define MAX_VITA_FLAGS 32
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

static void BuildArguments(void) {
    host_argc = 0;
    AddArg("mgs-integral-vita");
    ParseArgsFile();
    if (HasArg("--vita-selftest") || HasArg("--vita-shadertest")) {
        host_argv[host_argc] = NULL;
        return;
    }
    if (!HasArg("--disc")) {
        AddArg("--disc");
        AddArg(VITA_DATA_DIR "/disc1.cue");
    }
    if (!HasArg("--disc-two") && FileExists(VITA_DATA_DIR "/disc2.cue")) {
        AddArg("--disc-two");
        AddArg(VITA_DATA_DIR "/disc2.cue");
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
int vita_camera_tps;      /* --vita-camera-tps: experimental, game/camera.c */
int vita_camera_speed = 2; /* --vita-camera-speed=1..4 */
int vita_camera_follow = 1; /* --vita-camera-follow=1..4: classic, no limit, recentre, smooth */
int vita_stealth;           /* --vita-stealth: the stealth camouflage, for tests (game/gamed.c) */
int vita_test_stealth_only; /* --vita-test-stealth-only: and no other item */
int vita_touch_deadzone = 1; /* --vita-touch-deadzone=0..3: the screen's edges ignored for L2/R2 */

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
    if (HasArg("--vita-gpu-timing") && &vita_gxm_gpu_timing) {
        vita_gxm_gpu_timing = 1;
    }
    if (HasArg("--vita-fb-tight") && &vita_gxm_fb_tight) {
        vita_gxm_fb_tight = 1;
    }
    if (HasArg("--vita-fb-pow2") && &vita_gxm_fb_tight) {
        vita_gxm_fb_tight = 0; /* fb rows padded to a power of two */
    }
    /* internal scale whatever the output size (RE:INTEGRAL derives it from
     * --resolution: 960x544 gives 3) */
    if (HasArg("--vita-scale2") && &vita_gxm_scale_override) {
        vita_gxm_scale_override = 2;
    }
    if (HasArg("--vita-scale3") && &vita_gxm_scale_override) {
        vita_gxm_scale_override = 3;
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
    /* the SPU's reverb and final mix on the second core, unless
     * --vita-audio-sync */
    if (HasArg("--vita-audio-sync")) {
        extern int vita_audio_threaded;
        vita_audio_threaded = 0;
    }
    /* 46 ms of sound queued instead of 81 (vita_audio.c) */
    if (HasArg("--vita-audio-short")) {
        extern int vita_audio_queue_frames;
        vita_audio_queue_frames = 2048;
    }
    /* L2/R2 on the rear panel instead of the front screen (vita_input.c) */
    if (HasArg("--vita-l2r2-rear")) {
        extern int vita_l2r2_rear;
        vita_l2r2_rear = 1;
    }
    /* experimental: a camera behind Snake (game/camera.c VitaTpsCamera) */
    if (HasArg("--vita-camera-tps")) {
        vita_camera_tps = 1;
    }
    {
        const char* speed = VitaArgValue("--vita-camera-speed=");
        if (speed && speed[0] >= '1' && speed[0] <= '4' && !speed[1]) {
            vita_camera_speed = speed[0] - '0';
        }
    }
    if (HasArg("--vita-stealth")) {
        vita_stealth = 1;
    }
    if (HasArg("--vita-test-stealth-only")) {
        vita_test_stealth_only = 1;
    }
    {
        const char* deadzone = VitaArgValue("--vita-touch-deadzone=");
        if (deadzone && deadzone[0] >= '0' && deadzone[0] <= '3' && !deadzone[1]) {
            vita_touch_deadzone = deadzone[0] - '0';
        }
    }
    {
        /* a double tap in the centre of the front screen cycles them in game
           (vita_input.c); --vita-camera-follow-manual was the classic one */
        const char* follow = VitaArgValue("--vita-camera-follow=");
        if (follow && follow[0] >= '1' && follow[0] <= '4' && !follow[1]) {
            vita_camera_follow = follow[0] - '0';
        }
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
    /* the PS1 GPU queue on the third core, unless --vita-no-gpu-thread */
    if (!HasArg("--vita-no-gpu-thread")) {
        Vita_GpuThreadInstall();
    }
    code = reintegral_main(host_argc, host_argv);
    printf("[vita] RE:INTEGRAL returned %d\n", code);
    Vita_ThreadsReport();
    return code;
}

int main(int argc, char** argv) {
    SceKernelFreeMemorySizeInfo memory = {.size = sizeof(memory)};
    int code;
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
    /* the options menu edits args.txt before it is read */
    if (Vita_OptionsRequested() && !Vita_OptionsMenu()) {
        printf("[vita] back to the LiveArea\n");
        Vita_LogFlush();
        sceKernelExitProcess(0);
        return 0;
    }
    BuildArguments();
    code = Vita_ThreadsRunHost(HostMain);
    printf("[vita] exit %d\n", code);
    Vita_LogFlush();
    sceKernelExitProcess(code < 0 ? 1 : code);
    return code;
}
