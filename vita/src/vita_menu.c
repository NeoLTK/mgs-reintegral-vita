/* Options menu, shown before the game when the LiveArea's "Options" item
 * started the application (its target is psla:-options; if the game is
 * already running, the item only brings it back: close it first). It edits
 * ux0:data/mgs/args.txt, then starts the game or goes back to the LiveArea.
 *
 * Drawn by the CPU into a canvas copied to the display (sceDisplay, no GXM:
 * the game's renderer initializes GXM afterwards), with the system's vector
 * font (ScePvf). Pad: up/down to choose, left/right or Cross/Circle to
 * change, Start to play, Square to continue the last save used (when one is
 * on the card, vita_card.c), Triangle to go back to the LiveArea, Select for
 * the defaults; a tap on the front screen changes a row or presses a
 * button. */

#include <malloc.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/apputil.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/pvf.h>
#include <psp2/touch.h>
#include "vita_port.h"

#define SCREEN_W 960
#define SCREEN_H 544
#define ARGS_PATH VITA_DATA_DIR "/args.txt"
#define MENU_HEADER "# Options menu"
#define OLD_MENU_HEADER "# Options du menu" /* written by the first versions */

/* ===== the options and their args.txt flags ===== */

enum {
    OPT_FORMAT,
    OPT_SCALE,
    OPT_GEOMETRY, /* RE:INTEGRAL's --geometry-precision */
    OPT_TEXTURES, /* RE:INTEGRAL's --texture-correction */
    OPT_THIN_FACES, /* --vita-geometry-thin-faces=N, shown only with subpixel geometry */
    OPT_GPU_THREAD,
    OPT_MIXER,
    OPT_LATENCY,
    OPT_TRIGGERS,
    OPT_TOUCH_DEADZONE, /* shown only with L2/R2 on the front screen */
    OPT_CAMERA,        /* the view at start */
    OPT_DOUBLE_TAP,
    OPT_CAMERA_SPEED,  /* shown only with a third-person view */
    OPT_CAMERA_FOLLOW, /* shown only with a third-person view */
    OPT_CAMERA_HEIGHT, /* shown only with a third-person view */
    OPT_AUTOSAVE,      /* turning it on with an automatic save on the card asks first */
    OPT_COUNT
};

#define MAX_VALUES 5

typedef struct {
    const char* section; /* a header above this option, or NULL */
    const char* label;
    const char* values[MAX_VALUES];
    const char* help[MAX_VALUES];
    int count; /* values, 2 when 0 */
    int def;   /* the default value */
} Option;

static const Option options[OPT_COUNT] = {
    {"DISPLAY", "Aspect ratio", {"16:9 native", "4:3 original"},
     {"The engine widens the field of view itself: nothing is stretched or cropped.",
      "The original game's picture, with black bars on the sides."}},
    {NULL, "Internal resolution", {"3×", "2×"},
     {"The sharpest: the game is rendered at 3× (larger than the screen), then scaled down.",
      "Rendered at 2× then scaled up: a little softer, less work for the GPU."}},
    {NULL, "Subpixel geometry", {"Off", "On"},
     {"As on the PS1: the corners of models snap to whole pixels, so models shake as they or"
      " the camera move.",
      "Models are drawn at their exact position on screen: the PS1's polygon jitter is gone."}},
    {NULL, "Perspective-correct textures", {"Off", "On"},
     {"As on the PS1: textures bend and swim across large polygons seen at an angle.",
      "The textures of models follow the perspective, without bending. A little more work for"
      " the GPU."}},
    {NULL, "Thin faces", {"Off", "Snake only", "Snake and NPCs", "Everywhere"},
     {"As on the PS1, faces seen edge-on, thinner than a pixel, are not drawn: with subpixel"
      " geometry a hairline can open at a joint in some poses.",
      "Those faces are drawn on Snake: no hairline at his joints, at no measurable cost.",
      "Drawn on Snake and the other characters (guards, bosses, animals): no hairline at"
      " their joints.",
      "Drawn everywhere, as RE:INTEGRAL does on PC: up to 5 fps less in the heaviest scenes."},
     4, 2},
    {"PERFORMANCE", "Render thread", {"On", "Off"},
     {"The game's graphics commands run on another core: much smoother in busy scenes, up"
      " to one frame of delay.",
      "Everything on the game's core: minimal delay, but slowdowns in busy scenes."}},
    {"SOUND", "Sound mixing", {"On another core", "On the game's core"},
     {"Reverb and final mixing run separately: about 2.5 ms freed every frame.",
      "All the sound on the game's core: to compare if the sound has issues."}},
    {NULL, "Sound latency", {"Safe (81 ms)", "Short (46 ms)"},
     {"Sound is prepared 81 ms ahead: no dropouts on scene changes.",
      "More responsive sound (35 ms less), but dropouts on scene changes."}},
    {"CONTROLS", "L2 and R2", {"Front screen", "Rear touchpad"},
     {"Thumb on the left quarter of the screen: L2 (items), right quarter: R2 (weapons);"
      " browse with the other stick, or slide that thumb.",
      "Left half of the rear touchpad: L2 (items), right half: R2 (weapons)."}},
    {NULL, "Touch dead zone", {"Off", "Small", "Medium", "Large"},
     {"The quarters of the screen work as L2 and R2 right up to its edges.",
      "Touches that start on the edges of the screen (3.5 mm) do nothing: a thumb on a stick"
      " will not press L2 or R2.",
      "Touches that start within 6.5 mm of the edges of the screen do nothing.",
      "Touches that start within 10 mm of the edges of the screen do nothing."},
     4, 1},
    {NULL, "Camera", {"Original", "Third person, near", "Third person, far"},
     {"The original game's cameras, fixed or following depending on the area.",
      "Experimental: a camera behind Snake, turned with the right stick. The scenery was"
      " built for the original view: holes and missing walls are possible.",
      "The same, a third farther from Snake: more of the area in view."},
     3, 0},
    {NULL, "Double tap", {"On", "Off"},
     {"In game, a double tap on the left of the screen's centre changes the view, on its"
      " right the third-person follow. The pause menu has them too.",
      "Double taps on the screen do nothing; the pause menu still changes the view."}},
    {NULL, "Camera speed", {"Slow", "Normal", "Fast", "Very fast"},
     {"The right stick turns the camera slowly (60%).",
      "The right stick's normal turning speed.",
      "The right stick turns the camera faster (150%).",
      "The right stick turns the camera twice as fast."},
     4, 1},
    {NULL, "Camera follow", {"Classic (v1)", "No limit (v2)", "Recentre (v3)", "Smooth (v4)", "Fluid (v5)"},
     {"The camera swings back behind Snake as he turns, within a limit; past it, it stays.",
      "The camera always swings back behind Snake, however far he turns.",
      "A smooth swing behind Snake that eases off past 90°, and swings round when he stops"
      " facing the camera.",
      "A smooth swing behind Snake that eases off past 90°, without swinging round when he"
      " stops.",
      "Follows Snake's path, drawn behind him as fast as he moves; no flip on a half-turn,"
      " turning eases in and out."},
     5, 0},
    {NULL, "Camera height", {"Head", "Smooth", "Steady"},
     {"The camera follows the height of Snake's eyes: it bobs with him as he runs.",
      "His eyes' height, smoothed: most of the bobbing goes, the rest follows a little late.",
      "The floor under Snake, plus his eyes' height smoothed over half a second: no bobbing,"
      " stairs followed at once, crouching eased."},
     3, 0},
    {"SAVES", "Auto save", {"Off", "On"},
     {"No automatic save. An Auto Save already on the card stays there.",
      "The game saves itself at each new area, in a slot of its own (Auto Save) replaced each"
      " time; manual saves are left alone, and it does not count as a save."}},
};

static int values[OPT_COUNT]; /* the index of each option's value */

static int ValueCount(int i) { return options[i].count ? options[i].count : 2; }

static void DefaultValues(void) {
    for (int i = 0; i < OPT_COUNT; ++i) {
        values[i] = options[i].def;
    }
}

/* the camera speed, follow and height only matter, and show, with a
 * third-person view; the dead zone with L2/R2 on the front screen */
static bool Visible(int i) {
    if (i == OPT_TOUCH_DEADZONE) {
        return values[OPT_TRIGGERS] == 0;
    }
    if (i == OPT_THIN_FACES) {
        return values[OPT_GEOMETRY] != 0;
    }
    return (i != OPT_CAMERA_SPEED && i != OPT_CAMERA_FOLLOW && i != OPT_CAMERA_HEIGHT) ||
           values[OPT_CAMERA] != 0;
}

/* the args.txt flags this menu owns; "--resolution" takes a value, those
 * ending with '=' carry theirs */
static const char* const menu_flags[] = {"--widescreen",        "--resolution",
                                         "--vita-scale2",       "--vita-scale3",
                                         "--geometry-precision", "--texture-correction",
                                         "--vita-geometry-thin-faces",
                                         "--vita-geometry-thin-faces=",
                                         "--vita-no-gpu-thread", "--vita-audio-sync",
                                         "--vita-audio-short",  "--vita-l2r2-rear",
                                         "--vita-touch-deadzone=",
                                         "--vita-camera-view=", "--vita-no-double-tap",
                                         "--vita-camera-tps" /* earlier */,
                                         "--vita-camera-speed=", "--vita-camera-follow=",
                                         "--vita-camera-follow-manual" /* earlier */,
                                         "--vita-camera-height=", "--vita-autosave"};

static char* ReadArgs(void) {
    FILE* f = fopen(ARGS_PATH, "rb");
    char* text;
    long n;
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0 || n > 65536 || !(text = malloc((size_t)n + 1))) {
        fclose(f);
        return NULL;
    }
    n = (long)fread(text, 1, (size_t)n, f);
    fclose(f);
    text[n] = 0;
    return text;
}

/* The next token of the line [*p, end), cut as vita_main.c's parser does:
 * blanks between tokens, "quotes" around a value with spaces, '#' where a
 * token would start begins a comment. Returns its length (quotes kept), 0
 * at the end of the line or at a comment (then *comment points at '#'). */
static size_t NextToken(const char** p, const char* end, const char** token,
                        const char** comment) {
    const char* s = *p;
    while (s < end && (*s == ' ' || *s == '\t' || *s == '\r')) {
        ++s;
    }
    *token = s;
    if (s < end && *s == '#') {
        *comment = s;
        s = end;
    }
    if (s >= end) {
        *p = end;
        return 0;
    }
    if (*s == '"') {
        for (++s; s < end && *s != '"'; ++s) {
        }
        if (s < end) {
            ++s;
        }
    } else {
        while (s < end && *s != ' ' && *s != '\t' && *s != '\r') {
            ++s;
        }
    }
    *p = s;
    return (size_t)(s - *token);
}

static bool TokenIs(const char* token, size_t n, const char* name) {
    return strlen(name) == n && memcmp(token, name, n) == 0;
}

static bool IsMenuFlag(const char* token, size_t n) {
    for (unsigned i = 0; i < sizeof(menu_flags) / sizeof(menu_flags[0]); ++i) {
        size_t length = strlen(menu_flags[i]);
        if (menu_flags[i][length - 1] == '=' ? n > length && memcmp(token, menu_flags[i], length) == 0
                                             : TokenIs(token, n, menu_flags[i])) {
            return true;
        }
    }
    return false;
}

static const char* LineEnd(const char* line) {
    const char* end = strchr(line, '\n');
    return end ? end : line + strlen(line);
}

static void LoadValues(void) {
    char* text = ReadArgs();
    bool wide = false;
    DefaultValues();
    if (!text) {
        return; /* no args.txt yet: the defaults */
    }
    for (const char* line = text; *line;) {
        const char* end = LineEnd(line);
        const char *p = line, *token, *comment = NULL;
        size_t n;
        while ((n = NextToken(&p, end, &token, &comment)) > 0) {
            if (TokenIs(token, n, "--widescreen")) {
                wide = true;
            } else if (TokenIs(token, n, "--vita-scale2")) {
                values[OPT_SCALE] = 1;
            } else if (TokenIs(token, n, "--geometry-precision")) {
                values[OPT_GEOMETRY] = 1;
            } else if (TokenIs(token, n, "--texture-correction")) {
                values[OPT_TEXTURES] = 1;
            } else if (TokenIs(token, n, "--vita-geometry-thin-faces")) {
                values[OPT_THIN_FACES] = 3; /* earlier versions: everywhere */
            } else if (n == 28 && memcmp(token, "--vita-geometry-thin-faces=", 27) == 0 &&
                       token[27] >= '0' && token[27] <= '3') {
                values[OPT_THIN_FACES] = token[27] - '0';
            } else if (TokenIs(token, n, "--vita-no-gpu-thread")) {
                values[OPT_GPU_THREAD] = 1;
            } else if (TokenIs(token, n, "--vita-audio-sync")) {
                values[OPT_MIXER] = 1;
            } else if (TokenIs(token, n, "--vita-audio-short")) {
                values[OPT_LATENCY] = 1;
            } else if (TokenIs(token, n, "--vita-l2r2-rear")) {
                values[OPT_TRIGGERS] = 1;
            } else if (n == 23 && memcmp(token, "--vita-touch-deadzone=", 22) == 0 &&
                       token[22] >= '0' && token[22] <= '3') {
                values[OPT_TOUCH_DEADZONE] = token[22] - '0';
            } else if (TokenIs(token, n, "--vita-camera-tps")) {
                values[OPT_CAMERA] = 1; /* the near view */
            } else if (n == 20 && memcmp(token, "--vita-camera-view=", 19) == 0 &&
                       token[19] >= '0' && token[19] <= '2') {
                values[OPT_CAMERA] = token[19] - '0';
            } else if (TokenIs(token, n, "--vita-no-double-tap")) {
                values[OPT_DOUBLE_TAP] = 1;
            } else if (n == 21 && memcmp(token, "--vita-camera-speed=", 20) == 0 &&
                       token[20] >= '1' && token[20] <= '4') {
                values[OPT_CAMERA_SPEED] = token[20] - '1';
            } else if (n == 22 && memcmp(token, "--vita-camera-follow=", 21) == 0 &&
                       token[21] >= '1' && token[21] <= '5') {
                values[OPT_CAMERA_FOLLOW] = token[21] - '1';
            } else if (TokenIs(token, n, "--vita-camera-follow-manual")) {
                values[OPT_CAMERA_FOLLOW] = 0; /* the classic one */
            } else if (n == 22 && memcmp(token, "--vita-camera-height=", 21) == 0 &&
                       token[21] >= '0' && token[21] <= '2') {
                values[OPT_CAMERA_HEIGHT] = token[21] - '0';
            } else if (TokenIs(token, n, "--vita-autosave")) {
                values[OPT_AUTOSAVE] = 1;
            } else if (n > 17 && memcmp(token, "--vita-card-root=", 17) == 0) {
                char root[128]; /* tests: their own memory cards (vita_card.c) */
                size_t length = n - 17 < sizeof(root) - 1 ? n - 17 : sizeof(root) - 1;
                memcpy(root, token + 17, length);
                root[length] = 0;
                Vita_CardSetRoot(root);
            }
        }
        line = *end ? end + 1 : end;
    }
    values[OPT_FORMAT] = wide ? 0 : 1;
    free(text);
}

/* writes what a line of the old args.txt holds besides the menu's flags:
 * the line as it was if it has none of them, else its other tokens and its
 * comment (development options such as --stage stay) */
static void KeepLine(FILE* f, const char* line, const char* end) {
    const char *p = line, *token, *comment = NULL;
    size_t n;
    bool owned = false, value_next = false, wrote = false;
    if (((size_t)(end - line) >= strlen(MENU_HEADER) &&
         memcmp(line, MENU_HEADER, strlen(MENU_HEADER)) == 0) ||
        ((size_t)(end - line) >= strlen(OLD_MENU_HEADER) &&
         memcmp(line, OLD_MENU_HEADER, strlen(OLD_MENU_HEADER)) == 0)) {
        return; /* this menu's own header */
    }
    while ((n = NextToken(&p, end, &token, &comment)) > 0) {
        owned |= IsMenuFlag(token, n);
    }
    if (!owned) {
        fwrite(line, 1, (size_t)(end - line), f);
        fputc('\n', f);
        return;
    }
    p = line;
    comment = NULL;
    while ((n = NextToken(&p, end, &token, &comment)) > 0) {
        if (value_next) {
            value_next = false; /* the value of --resolution */
        } else if (IsMenuFlag(token, n)) {
            value_next = TokenIs(token, n, "--resolution");
        } else {
            if (wrote) {
                fputc(' ', f);
            }
            fwrite(token, 1, n, f);
            wrote = true;
        }
    }
    if (comment) {
        const char* stop = end;
        while (stop > comment && stop[-1] == '\r') {
            --stop;
        }
        if (wrote) {
            fputc(' ', f);
        }
        fwrite(comment, 1, (size_t)(stop - comment), f);
        wrote = true;
    }
    if (wrote) {
        fputc('\n', f);
    }
}

static bool SaveValues(void) {
    char* text = ReadArgs();
    FILE* f = fopen(ARGS_PATH ".new", "wb");
    if (!f) {
        free(text);
        return false;
    }
    fputs(MENU_HEADER " (LiveArea, Options); other lines are kept\n", f);
    fputs(values[OPT_FORMAT] ? "--resolution 960x720\n" : "--widescreen --resolution 960x544\n",
          f);
    if (values[OPT_SCALE]) {
        fputs("--vita-scale2\n", f);
    }
    if (values[OPT_GEOMETRY]) {
        fputs("--geometry-precision\n", f);
    }
    if (values[OPT_TEXTURES]) {
        fputs("--texture-correction\n", f);
    }
    if (values[OPT_THIN_FACES] != options[OPT_THIN_FACES].def) {
        fprintf(f, "--vita-geometry-thin-faces=%d\n", values[OPT_THIN_FACES]);
    }
    if (values[OPT_GPU_THREAD]) {
        fputs("--vita-no-gpu-thread\n", f);
    }
    if (values[OPT_MIXER]) {
        fputs("--vita-audio-sync\n", f);
    }
    if (values[OPT_LATENCY]) {
        fputs("--vita-audio-short\n", f);
    }
    if (values[OPT_TRIGGERS]) {
        fputs("--vita-l2r2-rear\n", f);
    }
    if (values[OPT_TOUCH_DEADZONE] != options[OPT_TOUCH_DEADZONE].def) {
        fprintf(f, "--vita-touch-deadzone=%d\n", values[OPT_TOUCH_DEADZONE]);
    }
    if (values[OPT_CAMERA]) {
        fprintf(f, "--vita-camera-view=%d\n", values[OPT_CAMERA]);
    }
    if (values[OPT_DOUBLE_TAP]) {
        fputs("--vita-no-double-tap\n", f);
    }
    /* the camera's settings are kept even while the TPS camera is off */
    if (values[OPT_CAMERA_SPEED] != options[OPT_CAMERA_SPEED].def) {
        fprintf(f, "--vita-camera-speed=%d\n", values[OPT_CAMERA_SPEED] + 1);
    }
    if (values[OPT_CAMERA_FOLLOW] != options[OPT_CAMERA_FOLLOW].def) {
        fprintf(f, "--vita-camera-follow=%d\n", values[OPT_CAMERA_FOLLOW] + 1);
    }
    if (values[OPT_CAMERA_HEIGHT] != options[OPT_CAMERA_HEIGHT].def) {
        fprintf(f, "--vita-camera-height=%d\n", values[OPT_CAMERA_HEIGHT]);
    }
    if (values[OPT_AUTOSAVE]) {
        fputs("--vita-autosave\n", f);
    }
    if (text) {
        for (const char* line = text; *line;) {
            const char* end = LineEnd(line);
            KeepLine(f, line, end);
            line = *end ? end + 1 : end;
        }
        free(text);
    }
    if (fclose(f) != 0) {
        return false;
    }
    sceIoRemove(ARGS_PATH);
    if (sceIoRename(ARGS_PATH ".new", ARGS_PATH) < 0) {
        return false;
    }
    printf("[menu] saved: format %d, scale %d, gpu thread %d, mixer %d, latency %d\n",
           values[OPT_FORMAT], values[OPT_SCALE], values[OPT_GPU_THREAD], values[OPT_MIXER],
           values[OPT_LATENCY]);
    return true;
}

/* the settings the pause menu changes in game (vita_pause.c), written as
 * this menu writes them; the others as args.txt has them */
int Vita_SaveLiveSettings(void) {
    extern int vita_camera_view, vita_double_tap, vita_camera_speed, vita_camera_follow;
    extern int vita_camera_height, vita_touch_deadzone, vita_l2r2_rear;
    int textures, precision;
    LoadValues();
    Vita_GeometryGet(&textures, &precision);
    values[OPT_GEOMETRY] = precision ? 1 : 0;
    values[OPT_TEXTURES] = textures ? 1 : 0;
    values[OPT_THIN_FACES] = vita_geometry_thin_faces;
    values[OPT_CAMERA] = vita_camera_view;
    values[OPT_DOUBLE_TAP] = vita_double_tap ? 0 : 1;
    values[OPT_CAMERA_SPEED] = vita_camera_speed - 1;
    values[OPT_CAMERA_FOLLOW] = vita_camera_follow - 1;
    values[OPT_CAMERA_HEIGHT] = vita_camera_height;
    values[OPT_AUTOSAVE] = vita_autosave ? 1 : 0;
    values[OPT_TOUCH_DEADZONE] = vita_touch_deadzone;
    values[OPT_TRIGGERS] = vita_l2r2_rear ? 1 : 0;
    return SaveValues();
}

/* ===== display ===== */

static SceUID fb_block[2] = {-1, -1};
static uint32_t* fbs[2];
static int back;
static bool shown;
static uint32_t* px;       /* the canvas, in cached memory */
static uint32_t* backdrop; /* the background, drawn once */

static bool DisplayOpen(void) {
    const unsigned size = (SCREEN_W * SCREEN_H * 4 + 0x3FFFF) & ~0x3FFFFu;
    for (int i = 0; i < 2; ++i) {
        void* base = NULL;
        fb_block[i] = sceKernelAllocMemBlock("menu_fb", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                                             size, NULL);
        if (fb_block[i] < 0 || sceKernelGetMemBlockBase(fb_block[i], &base) < 0) {
            printf("[menu] display buffer: 0x%08X\n", (unsigned)fb_block[i]);
            return false;
        }
        fbs[i] = base;
    }
    px = memalign(64, SCREEN_W * SCREEN_H * 4);
    backdrop = memalign(64, SCREEN_W * SCREEN_H * 4);
    back = 0;
    return px && backdrop;
}

/* shows `base` from the next vblank, and waits for it */
static void Show(uint32_t* base) {
    SceDisplayFrameBuf frame;
    memset(&frame, 0, sizeof(frame));
    frame.size = sizeof(frame);
    frame.base = base;
    frame.pitch = SCREEN_W;
    frame.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    frame.width = SCREEN_W;
    frame.height = SCREEN_H;
    sceDisplaySetFrameBuf(&frame, SCE_DISPLAY_SETBUF_NEXTFRAME);
    sceDisplayWaitSetFrameBuf();
}

/* the canvas to the hidden buffer, which is then shown */
static void Flip(void) {
    memcpy(fbs[back], px, SCREEN_W * SCREEN_H * 4);
    Show(fbs[back]);
    shown = true;
    back ^= 1;
}

static void DisplayClose(void) {
    bool released = true;
    if (shown) {
        /* nothing shown until the game's renderer sets its own buffers */
        int r = sceDisplaySetFrameBuf(NULL, SCE_DISPLAY_SETBUF_NEXTFRAME);
        released = r >= 0 && sceDisplayWaitSetFrameBuf() >= 0;
        if (!released) {
            printf("[menu] display not released (0x%08X): its buffers stay\n", (unsigned)r);
        }
        shown = false;
    }
    for (int i = 0; i < 2 && released; ++i) {
        if (fb_block[i] >= 0) {
            sceKernelFreeMemBlock(fb_block[i]);
            fb_block[i] = -1;
        }
    }
    free(px);
    free(backdrop);
    px = backdrop = NULL;
}

/* colours as 0xRRGGBB; the buffers are A8B8G8R8 (red in the low byte) */
static inline uint32_t Pack(uint32_t rgb) {
    return 0xFF000000u | ((rgb & 0xFF) << 16) | (rgb & 0xFF00) | ((rgb >> 16) & 0xFF);
}

static inline void Blend(uint32_t* d, uint32_t rgb, int a) {
    uint32_t c = *d;
    int r = (int)(c & 0xFF), g = (int)((c >> 8) & 0xFF), b = (int)((c >> 16) & 0xFF);
    r += ((int)((rgb >> 16) & 0xFF) - r) * a / 255;
    g += ((int)((rgb >> 8) & 0xFF) - g) * a / 255;
    b += ((int)(rgb & 0xFF) - b) * a / 255;
    *d = 0xFF000000u | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
}

static void FillRect(int x, int y, int w, int h, uint32_t rgb, int alpha) {
    int x1 = x + w > SCREEN_W ? SCREEN_W : x + w, y1 = y + h > SCREEN_H ? SCREEN_H : y + h;
    for (int j = y < 0 ? 0 : y; j < y1; ++j) {
        for (int i = x < 0 ? 0 : x; i < x1; ++i) {
            Blend(&px[j * SCREEN_W + i], rgb, alpha);
        }
    }
}

/* a rectangle with corners of radius r >= 1, anti-aliased */
static void FillRound(int x, int y, int w, int h, int r, uint32_t rgb, int alpha) {
    float cx = (float)x + (float)w * 0.5f, cy = (float)y + (float)h * 0.5f;
    float hx = (float)w * 0.5f - (float)r, hy = (float)h * 0.5f - (float)r;
    for (int j = y < 0 ? 0 : y; j < y + h && j < SCREEN_H; ++j) {
        for (int i = x < 0 ? 0 : x; i < x + w && i < SCREEN_W; ++i) {
            float dx = fabsf((float)i + 0.5f - cx) - hx, dy = fabsf((float)j + 0.5f - cy) - hy;
            float ox = dx > 0 ? dx : 0, oy = dy > 0 ? dy : 0;
            float a = 0.5f - (sqrtf(ox * ox + oy * oy) - (float)r);
            if (a > 0) {
                Blend(&px[j * SCREEN_W + i], rgb, a >= 1 ? alpha : (int)(a * (float)alpha));
            }
        }
    }
}

/* strokes and discs for the button symbols, anti-aliased */
static float SegmentDistance(float x, float y, const float* q) {
    float vx = q[2] - q[0], vy = q[3] - q[1], wx = x - q[0], wy = y - q[1];
    float t = (vx * wx + vy * wy) / (vx * vx + vy * vy);
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    wx -= vx * t;
    wy -= vy * t;
    return sqrtf(wx * wx + wy * wy);
}

/* segments (ax ay bx by each) of half-width `half` around (cx, cy) */
static void Strokes(int cx, int cy, int extent, const float* seg, int count, float half,
                    uint32_t rgb) {
    for (int y = cy - extent; y <= cy + extent; ++y) {
        for (int x = cx - extent; x <= cx + extent; ++x) {
            float best = 1e9f, a;
            if (x < 0 || y < 0 || x >= SCREEN_W || y >= SCREEN_H) {
                continue;
            }
            for (int i = 0; i < count; ++i) {
                float d = SegmentDistance((float)x + 0.5f, (float)y + 0.5f, seg + i * 4);
                best = d < best ? d : best;
            }
            a = 0.5f - (best - half);
            if (a > 0) {
                Blend(&px[y * SCREEN_W + x], rgb, a >= 1 ? 255 : (int)(a * 255));
            }
        }
    }
}

static void Disc(float cx, float cy, float radius, float ring, uint32_t rgb, int alpha) {
    int extent = (int)radius + 2;
    for (int y = (int)cy - extent; y <= (int)cy + extent; ++y) {
        for (int x = (int)cx - extent; x <= (int)cx + extent; ++x) {
            float dx = (float)x + 0.5f - cx, dy = (float)y + 0.5f - cy;
            float d = sqrtf(dx * dx + dy * dy) - radius, a;
            if (x < 0 || y < 0 || x >= SCREEN_W || y >= SCREEN_H) {
                continue;
            }
            if (ring > 0) {
                d = fabsf(d) - ring; /* a ring of half-width `ring` */
            }
            a = 0.5f - d;
            if (a > 0) {
                Blend(&px[y * SCREEN_W + x], rgb, a >= 1 ? alpha : (int)(a * (float)alpha));
            }
        }
    }
}

/* ===== text: the system's vector font ===== */

enum { FACE_REGULAR, FACE_BOLD };

static ScePvfLibId pvf_lib;
static ScePvfFontId faces[2];

typedef struct {
    uint32_t key; /* face << 24 | size << 16 | code; 0: a free slot */
    uint8_t* bmp;
    int16_t w, h, left, top;
    int32_t adv64; /* advance, 1/64 pixel */
} Glyph;

#define CACHE_SIZE 2048 /* a power of two */
static Glyph* cache;

static ScePvfPointer PvfAlloc(ScePvfPointer user, ScePvfU32 size) {
    (void)user;
    return malloc(size);
}

static ScePvfPointer PvfRealloc(ScePvfPointer user, ScePvfPointer old, ScePvfU32 size) {
    (void)user;
    return realloc(old, size);
}

static void PvfFree(ScePvfPointer user, ScePvfPointer p) {
    (void)user;
    free(p);
}

static bool FontOpen(void) {
    ScePvfInitRec init;
    ScePvfError err = 0;
    memset(&init, 0, sizeof(init));
    init.maxNumFonts = 2;
    init.allocFunc = PvfAlloc;
    init.reallocFunc = PvfRealloc;
    init.freeFunc = PvfFree;
    pvf_lib = scePvfNewLib(&init, &err);
    if (!pvf_lib || err < 0) {
        printf("[menu] scePvfNewLib 0x%08X\n", (unsigned)err);
        pvf_lib = NULL;
        return false;
    }
    /* sizes in pixels: 128 dpi, and the points they make (as vita2d) */
    scePvfSetEM(pvf_lib, 72.0f / (10.125f * 128.0f));
    scePvfSetResolution(pvf_lib, 128.0f, 128.0f);
    for (int i = 0; i < 2; ++i) {
        ScePvfFontStyleInfo style;
        ScePvfFontIndex index;
        ScePvfFontInfo info;
        memset(&style, 0, sizeof(style));
        style.languageCode = SCE_PVF_LANGUAGE_LATIN;
        style.familyCode = SCE_PVF_FAMILY_SANSERIF;
        style.style = i == FACE_BOLD ? SCE_PVF_STYLE_BOLD : SCE_PVF_STYLE_REGULAR;
        err = 0;
        index = scePvfFindOptimumFont(pvf_lib, &style, &err);
        if (index < 0 || err < 0) {
            printf("[menu] no %s font: 0x%08X\n", i ? "bold" : "regular", (unsigned)err);
            continue;
        }
        faces[i] = scePvfOpen(pvf_lib, index, SCE_PVF_FILEBASEDSTREAM, &err);
        if (!faces[i] || err < 0) {
            printf("[menu] scePvfOpen %d: 0x%08X\n", (int)index, (unsigned)err);
            faces[i] = NULL;
            continue;
        }
        memset(&info, 0, sizeof(info));
        if (scePvfGetFontInfo(faces[i], &info) >= 0) {
            printf("[menu] font %d: %.64s\n", i, (const char*)info.fontStyleInfo.fontName);
        }
    }
    if (!faces[FACE_REGULAR]) {
        return false;
    }
    cache = calloc(CACHE_SIZE, sizeof(Glyph));
    return cache != NULL;
}

static void FontClose(void) {
    if (cache) {
        for (int i = 0; i < CACHE_SIZE; ++i) {
            free(cache[i].bmp);
        }
        free(cache);
        cache = NULL;
    }
    for (int i = 0; i < 2; ++i) {
        if (faces[i]) {
            scePvfClose(faces[i]);
            faces[i] = NULL;
        }
    }
    if (pvf_lib) {
        scePvfDoneLib(pvf_lib);
        pvf_lib = NULL;
    }
}

/* a character the font lacks becomes a plain one */
static unsigned Substitute(ScePvfFontId face, unsigned code) {
    static const uint16_t table[][2] = {
        {0x2019, '\''}, {0x2018, '\''}, {0x201C, '"'}, {0x201D, '"'}, {0x00AB, '"'},
        {0x00BB, '"'},  {0x2013, '-'},  {0x2014, '-'}, {0x00D7, 'x'}, {0x00B7, '.'},
        {0x00A0, ' '},  {0x202F, ' '},  {0x0153, 'e'}};
    if (code <= 0xFFFF && scePvfIsElement(face, (ScePvfCharCode)code)) {
        return code;
    }
    for (unsigned i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
        if (table[i][0] == code) {
            return table[i][1];
        }
    }
    return '?';
}

/* renders one glyph with a pixel of margin (as the vita_tls_fixer sample) */
static void Rasterize(Glyph* g, ScePvfFontId face, int size, unsigned code) {
    ScePvfCharInfo info;
    ScePvfIrect rect;
    ScePvfUserImageBufferRec image;
    float points = (float)size * 72.0f / 128.0f;
    code = Substitute(face, code);
    scePvfSetCharSize(face, points, points);
    memset(&info, 0, sizeof(info));
    memset(&rect, 0, sizeof(rect));
    if (scePvfGetCharInfo(face, (ScePvfCharCode)code, &info) < 0) {
        g->adv64 = size * 16;
        return;
    }
    g->adv64 = info.glyphMetrics.horizontalAdvance64;
    if (scePvfGetCharImageRect(face, (ScePvfCharCode)code, &rect) < 0 || !rect.width ||
        !rect.height) {
        return; /* a space */
    }
    g->w = (int16_t)(rect.width + 2);
    g->h = (int16_t)(rect.height + 2);
    g->left = (int16_t)((info.glyphMetrics.horizontalBearingX64 >> 6) - 1);
    g->top = (int16_t)((info.glyphMetrics.horizontalBearingY64 >> 6) + 1);
    if (!(g->bmp = calloc((size_t)(g->w * g->h), 1))) {
        return;
    }
    memset(&image, 0, sizeof(image));
    image.pixelFormat = SCE_PVF_USERIMAGE_DIRECT8;
    image.xPos64 = 64 - info.glyphMetrics.horizontalBearingX64;
    image.yPos64 = 64 + info.glyphMetrics.horizontalBearingY64;
    image.rect.width = (ScePvfU16)g->w;
    image.rect.height = (ScePvfU16)g->h;
    image.bytesPerLine = (ScePvfU16)g->w;
    image.buffer = g->bmp;
    if (scePvfGetCharGlyphImage(face, (ScePvfCharCode)code, &image) < 0) {
        free(g->bmp);
        g->bmp = NULL;
    }
}

static Glyph* GetGlyph(int face, int size, unsigned code) {
    static Glyph none;
    uint32_t key;
    unsigned h;
    if (!faces[face]) {
        face = FACE_REGULAR;
    }
    key = ((uint32_t)face << 24) | ((uint32_t)size << 16) | (code > 0xFFFF ? '?' : code);
    h = (key * 2654435761u) >> 21; /* 11 bits: CACHE_SIZE */
    for (int n = 0; n < CACHE_SIZE; ++n, h = (h + 1) & (CACHE_SIZE - 1)) {
        Glyph* g = &cache[h];
        if (g->key == key) {
            return g;
        }
        if (!g->key) {
            g->key = key;
            Rasterize(g, faces[face], size, code);
            return g;
        }
    }
    return &none;
}

/* the next code point of a UTF-8 string */
static unsigned NextCode(const char** s) {
    const unsigned char* p = (const unsigned char*)*s;
    unsigned c = *p++;
    if (c >= 0xE0 && (p[0] & 0xC0) == 0x80 && (p[1] & 0xC0) == 0x80) {
        c = ((c & 0x0F) << 12) | ((unsigned)(p[0] & 0x3F) << 6) | (p[1] & 0x3F);
        p += 2;
    } else if (c >= 0xC0 && (p[0] & 0xC0) == 0x80) {
        c = ((c & 0x1F) << 6) | (p[0] & 0x3F);
        p += 1;
    }
    *s = (const char*)p;
    return c;
}

/* text with its baseline at y, `tracking` pixels between letters; draws
 * only if `draw`; returns the width */
static int TextRun(int x, int y, const char* s, uint32_t rgb, int face, int size, int tracking,
                   bool draw) {
    int32_t pen64 = 0;
    bool first = true;
    while (*s) {
        Glyph* g = GetGlyph(face, size, NextCode(&s));
        if (!first) {
            pen64 += tracking * 64;
        }
        first = false;
        if (draw && g->bmp) {
            int gx = x + ((pen64 + 32) >> 6) + g->left, gy = y - g->top;
            for (int j = 0; j < g->h; ++j) {
                const uint8_t* row = g->bmp + j * g->w;
                if (gy + j < 0 || gy + j >= SCREEN_H) {
                    continue;
                }
                for (int i = 0; i < g->w; ++i) {
                    if (row[i] && gx + i >= 0 && gx + i < SCREEN_W) {
                        Blend(&px[(gy + j) * SCREEN_W + gx + i], rgb, row[i]);
                    }
                }
            }
        }
        pen64 += g->adv64;
    }
    return (pen64 + 32) >> 6;
}

static int DrawText(int x, int y, const char* s, uint32_t rgb, int face, int size) {
    return TextRun(x, y, s, rgb, face, size, 0, true);
}

static int TextWidth(const char* s, int face, int size) {
    return TextRun(0, 0, s, 0, face, size, 0, false);
}

/* text over lines of at most max_w pixels, cut at spaces (never before the
 * ':', ';', '!' or '?' that French sets apart); returns the line count */
static int Wrap(int x, int y, int max_w, int line_h, const char* s, uint32_t rgb, int face,
                int size, bool draw) {
    char line[256];
    int lines = 0;
    while (*s) {
        size_t best = 0, end = 0;
        while (s[end]) {
            size_t next = end;
            while (s[next] == ' ') {
                ++next;
            }
            while (s[next] && s[next] != ' ') {
                ++next;
            }
            while (s[next] == ' ' && s[next + 1] && strchr(":;!?", s[next + 1]) &&
                   (s[next + 2] == ' ' || !s[next + 2])) {
                next += 2;
            }
            if (next >= sizeof(line)) {
                break;
            }
            memcpy(line, s, next);
            line[next] = 0;
            if (best && TextWidth(line, face, size) > max_w) {
                break;
            }
            best = end = next;
        }
        if (!best) {
            best = strlen(s) < sizeof(line) - 1 ? strlen(s) : sizeof(line) - 1;
        }
        memcpy(line, s, best);
        line[best] = 0;
        if (draw) {
            DrawText(x, y, line, rgb, face, size);
        }
        for (s += best; *s == ' '; ++s) {
        }
        y += line_h;
        ++lines;
    }
    return lines;
}

/* ===== layout ===== */

#define C_BG_TOP 0x0C1719
#define C_BG_BOTTOM 0x04090A
#define C_ACCENT 0x4FD1A5
#define C_ACCENT_DIM 0x2E7D65
#define C_TEXT 0xE6F2EE
#define C_TEXT_SOFT 0xC2D5CF
#define C_DIM 0x86A39A
#define C_LINE 0x1D3833
#define C_PANEL 0x0F1F1E
#define C_PANEL_HI 0x183031
#define C_ON_ACCENT 0x052019
#define C_KEYCAP 0x22302E

#define LIST_X 64
#define LIST_W 832
#define LIST_Y 76
#define SECTION_H 17
#define ROW_H 23 /* twelve rows above the help box: the camera and touch settings shown */
#define HELP_Y 424
#define HELP_H 52
#define HELP_LINE 22
#define BUTTON_Y 486
#define BUTTON_H 42

#define FS_SMALL 15
#define FS_HELP 18
#define FS_ROW 22
#define FS_BUTTON 19
#define FS_TITLE 32

enum { ACT_PLAY = OPT_COUNT, ACT_CONTINUE, ACT_LIVEAREA, ITEM_COUNT };

static int selected;
static int item_x[ITEM_COUNT], item_y[ITEM_COUNT], item_w[ITEM_COUNT], item_h[ITEM_COUNT];
static bool defaults_note;
/* Continue: the last save used, if one is still on the card (vita_card.c) */
static bool can_continue;
static char continue_text[96];

static uint32_t Mix(uint32_t a, uint32_t b, float t) {
    int r = (int)((float)((a >> 16) & 0xFF) * (1 - t) + (float)((b >> 16) & 0xFF) * t);
    int g = (int)((float)((a >> 8) & 0xFF) * (1 - t) + (float)((b >> 8) & 0xFF) * t);
    int c = (int)((float)(a & 0xFF) * (1 - t) + (float)(b & 0xFF) * t);
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)c;
}

/* the background: a dark gradient, a faint glow at the top left, scan
 * lines and corner marks; drawn once into `backdrop` */
static void MakeBackdrop(void) {
    uint32_t* canvas = px;
    for (int y = 0; y < SCREEN_H; ++y) {
        uint32_t base = Mix(C_BG_TOP, C_BG_BOTTOM, (float)y / (SCREEN_H - 1));
        for (int x = 0; x < SCREEN_W; ++x) {
            float gx = ((float)x - 140.0f) / 760.0f, gy = ((float)y - 30.0f) / 430.0f;
            float glow = 1.0f - (gx * gx + gy * gy);
            uint32_t c = glow > 0 ? Mix(base, C_ACCENT, glow * glow * 0.07f) : base;
            if (y % 3 == 2) {
                c = Mix(c, 0x000000, 0.12f);
            }
            backdrop[y * SCREEN_W + x] = Pack(c);
        }
    }
    px = backdrop;
    for (int k = 0; k < 4; ++k) {
        int cx = k & 1 ? SCREEN_W - 20 : 20, cy = k & 2 ? SCREEN_H - 20 : 20;
        int dx = k & 1 ? -1 : 1, dy = k & 2 ? -1 : 1;
        FillRect(dx > 0 ? cx : cx - 17, cy, 18, 1, C_ACCENT_DIM, 150);
        FillRect(cx, dy > 0 ? cy : cy - 17, 1, 18, C_ACCENT_DIM, 150);
    }
    px = canvas;
}

/* a PS button symbol in a dark disc */
enum { SYM_CROSS, SYM_CIRCLE, SYM_TRIANGLE, SYM_SQUARE };

static void DrawSymbol(int cx, int cy, int which) {
    float x = (float)cx, y = (float)cy;
    Disc(x, y, 11.5f, 0, C_KEYCAP, 255);
    if (which == SYM_CROSS) {
        const float s[8] = {x - 4.5f, y - 4.5f, x + 4.5f, y + 4.5f,
                            x - 4.5f, y + 4.5f, x + 4.5f, y - 4.5f};
        Strokes(cx, cy, 8, s, 2, 1.0f, 0x8EB6F0);
    } else if (which == SYM_CIRCLE) {
        Disc(x, y, 5.0f, 1.1f, 0xF08E9C, 255);
    } else if (which == SYM_SQUARE) {
        const float s[16] = {x - 4.5f, y - 4.5f, x + 4.5f, y - 4.5f, x + 4.5f, y - 4.5f,
                             x + 4.5f, y + 4.5f, x + 4.5f, y + 4.5f, x - 4.5f, y + 4.5f,
                             x - 4.5f, y + 4.5f, x - 4.5f, y - 4.5f};
        Strokes(cx, cy, 8, s, 4, 1.0f, 0xE7A2D8);
    } else {
        const float s[12] = {x, y - 5.5f, x + 5.5f, y + 4.0f, x + 5.5f, y + 4.0f,
                             x - 5.5f, y + 4.0f, x - 5.5f, y + 4.0f, x, y - 5.5f};
        Strokes(cx, cy, 8, s, 3, 1.0f, 0x5FD9B8);
    }
}

/* a key name in a small rounded cap (START, SELECT); returns its width */
static int DrawKeycap(int x, int cy, const char* name, uint32_t cap, uint32_t ink) {
    int w = TextRun(0, 0, name, 0, FACE_BOLD, 12, 1, false) + 16;
    FillRound(x, cy - 11, w, 22, 6, cap, 255);
    TextRun(x + 8, cy + 5, name, ink, FACE_BOLD, 12, 1, true);
    return w;
}

/* < or > beside the selected value */
static void DrawChevron(int cx, int cy, int dir) {
    const float x = (float)cx + 0.5f, y = (float)cy + 0.5f, d = (float)dir * 3.5f;
    const float s[8] = {x - d, y - 6.0f, x + d, y, x + d, y, x - d, y + 6.0f};
    Strokes(cx, cy, 9, s, 2, 1.1f, C_ACCENT);
}

/* ^ or v at the list's edge: more options above or below */
static void DrawChevronV(int cx, int cy, int dir) {
    const float x = (float)cx + 0.5f, y = (float)cy + 0.5f, d = (float)dir * 3.5f;
    const float s[8] = {x - 6.0f, y - d, x, y + d, x, y + d, x + 6.0f, y - d};
    Strokes(cx, cy, 9, s, 2, 1.1f, C_ACCENT);
}

/* the list's scroll in pixels: the options taller than the room above the
 * help box (the camera's settings shown) move up to keep the selected one,
 * and its section's title, in view */
static int list_scroll;
#define LIST_BOTTOM (HELP_Y - 4)

/* turning the automatic save on while the Auto Save holds progress no other
 * save has: the question first (vita_autosave.c), three answers in a box
 * over the menu */
static bool dialog_open;
static int dialog_choice;
static char dialog_save[96]; /* the Auto Save: "Cell · 01:19 · Normal" */
static const char* const dialog_answers[3] = {"Turn it on, replace it later",
                                              "Keep auto save off", "Cancel"};
#define DIALOG_W 620
#define DIALOG_X ((SCREEN_W - DIALOG_W) / 2)
#define DIALOG_Y 118
#define DIALOG_ANSWER_Y (DIALOG_Y + 154) /* under three lines of text */
#define DIALOG_ANSWER_H 40
#define DIALOG_ANSWER_STEP 48
#define DIALOG_H (DIALOG_ANSWER_Y - DIALOG_Y + 3 * DIALOG_ANSWER_STEP + 14)

static void DrawDialog(void) {
    char text[256];
    FillRect(0, 0, SCREEN_W, SCREEN_H, 0x000000, 150);
    FillRound(DIALOG_X, DIALOG_Y, DIALOG_W, DIALOG_H, 14, C_PANEL, 250);
    FillRound(DIALOG_X + 14, DIALOG_Y + 18, 3, 30, 1, C_ACCENT, 255);
    DrawText(DIALOG_X + 30, DIALOG_Y + 44, "Your Auto Save is further along", C_TEXT, FACE_BOLD,
             26);
    snprintf(text, sizeof(text),
             "Auto Save: %s. No other save of that difficulty has played as long. With"
             " automatic saves on, the next area you enter replaces it.",
             dialog_save);
    Wrap(DIALOG_X + 30, DIALOG_Y + 82, DIALOG_W - 60, HELP_LINE, text, C_TEXT_SOFT, FACE_REGULAR,
         FS_HELP, true);
    for (int i = 0; i < 3; ++i) {
        int by = DIALOG_ANSWER_Y + i * DIALOG_ANSWER_STEP;
        bool sel = i == dialog_choice;
        FillRound(DIALOG_X + 24, by, DIALOG_W - 48, DIALOG_ANSWER_H, 9, sel ? C_ACCENT : C_PANEL_HI,
                  255);
        DrawText(DIALOG_X + 44, by + 27, dialog_answers[i], sel ? C_ON_ACCENT : C_TEXT, FACE_BOLD,
                 FS_BUTTON);
    }
}

/* the answer under a tap, or -1 */
static int DialogAnswerAt(int x, int y) {
    for (int i = 0; i < 3; ++i) {
        int by = DIALOG_ANSWER_Y + i * DIALOG_ANSWER_STEP;
        if (x >= DIALOG_X + 24 && x < DIALOG_X + DIALOG_W - 24 && y >= by &&
            y < by + DIALOG_ANSWER_H) {
            return i;
        }
    }
    return -1;
}

static void Draw(void) {
    int y = 0, top = 0, bottom = 0, total;
    memcpy(px, backdrop, SCREEN_W * SCREEN_H * 4);

    /* where each option lies in the list, unscrolled: the selected one's
     * span, the whole height */
    for (int i = 0; i < OPT_COUNT; ++i) {
        if (!Visible(i)) {
            continue;
        }
        if (i == selected) {
            top = y;
        }
        y += options[i].section ? SECTION_H : 0;
        if (i == selected) {
            bottom = y + ROW_H;
        }
        y += ROW_H;
    }
    total = y;
    if (total <= LIST_BOTTOM - LIST_Y) {
        list_scroll = 0;
    } else if (selected < OPT_COUNT) {
        if (top < list_scroll) {
            list_scroll = top;
        }
        if (bottom > list_scroll + (LIST_BOTTOM - LIST_Y)) {
            list_scroll = bottom - (LIST_BOTTOM - LIST_Y);
        }
    }
    if (list_scroll > total - (LIST_BOTTOM - LIST_Y)) {
        list_scroll = total > LIST_BOTTOM - LIST_Y ? total - (LIST_BOTTOM - LIST_Y) : 0;
    }
    y = LIST_Y - list_scroll;

    /* title */
    TextRun(LIST_X, 30, "MGS INTEGRAL  ·  PS VITA", C_ACCENT, FACE_BOLD, FS_SMALL, 2, true);
    DrawText(LIST_X, 62, "Options", C_TEXT, FACE_BOLD, FS_TITLE);
    {
        const char* note = defaults_note ? "Defaults restored" : "Saved to ux0:data/mgs/args.txt";
        uint32_t ink = defaults_note ? C_ACCENT : C_DIM;
        DrawText(LIST_X + LIST_W - TextWidth(note, FACE_REGULAR, FS_SMALL), 60, note, ink,
                 FACE_REGULAR, FS_SMALL);
    }
    FillRect(LIST_X, 70, LIST_W, 1, C_ACCENT_DIM, 170);

    /* the options (the camera's settings only with the TPS camera), those
     * scrolled out of the list's room left out */
    for (int i = 0; i < OPT_COUNT; ++i) {
        const Option* o = &options[i];
        bool sel = selected == i;
        int face = sel ? FACE_BOLD : FACE_REGULAR, vw, vx;
        item_h[i] = 0;
        if (!Visible(i)) {
            continue;
        }
        if (o->section) {
            if (y >= LIST_Y && y + SECTION_H <= LIST_BOTTOM) {
                int w = TextRun(LIST_X, y + 15, o->section, C_ACCENT_DIM, FACE_BOLD, 14, 2, true);
                FillRect(LIST_X + w + 14, y + 10, LIST_W - w - 14, 1, C_LINE, 255);
            }
            y += SECTION_H;
        }
        if (y < LIST_Y || y + ROW_H > LIST_BOTTOM) {
            y += ROW_H;
            continue;
        }
        item_x[i] = LIST_X;
        item_y[i] = y;
        item_w[i] = LIST_W;
        item_h[i] = ROW_H;
        if (sel) {
            FillRound(LIST_X, y + 1, LIST_W, ROW_H - 4, 7, C_ACCENT, 30);
            FillRound(LIST_X + 6, y + 7, 4, ROW_H - 18, 2, C_ACCENT, 255);
        }
        DrawText(LIST_X + 24, y + ROW_H - 7, o->label, sel ? C_TEXT : C_TEXT_SOFT, FACE_REGULAR,
                 FS_ROW);
        vw = TextWidth(o->values[values[i]], face, FS_ROW);
        vx = LIST_X + LIST_W - 46 - vw;
        DrawText(vx, y + ROW_H - 7, o->values[values[i]], sel ? C_ACCENT : C_TEXT, face, FS_ROW);
        if (sel) {
            DrawChevron(vx - 18, y + ROW_H / 2 - 1, -1);
            DrawChevron(LIST_X + LIST_W - 26, y + ROW_H / 2 - 1, 1);
        }
        y += ROW_H;
    }
    /* in the right margin, beside the list's ends */
    if (list_scroll > 0) {
        DrawChevronV(LIST_X + LIST_W + 22, LIST_Y + 10, -1);
    }
    if (list_scroll + (LIST_BOTTOM - LIST_Y) < total) {
        DrawChevronV(LIST_X + LIST_W + 22, LIST_BOTTOM - 10, 1);
    }

    /* what the selection does */
    {
        char resume[192];
        const char* help = selected < OPT_COUNT ? options[selected].help[values[selected]]
                           : selected == ACT_PLAY
                               ? "Saves the settings and starts the game."
                               : "Saves the settings and goes back to the LiveArea without"
                                 " starting the game.";
        int lines;
        if (selected == ACT_CONTINUE) {
            snprintf(resume, sizeof(resume),
                     "Saves the settings and resumes the last save used, at its area's entry:"
                     " %s.", continue_text);
            help = resume;
        }
        lines = Wrap(0, 0, LIST_W - 52, HELP_LINE, help, 0, FACE_REGULAR, FS_HELP, false);
        FillRound(LIST_X, HELP_Y, LIST_W, HELP_H, 8, C_PANEL, 235);
        FillRound(LIST_X + 10, HELP_Y + 11, 3, HELP_H - 22, 1, C_ACCENT_DIM, 255);
        Wrap(LIST_X + 28, HELP_Y + (HELP_H - lines * HELP_LINE) / 2 + 16, LIST_W - 52, HELP_LINE,
             help, C_TEXT_SOFT, FACE_REGULAR, FS_HELP, true);
    }

    /* the actions: Continue only with a last save; the shorter "Back" and
     * key help then make room for it */
    {
        int x = LIST_X, cy = BUTTON_Y + BUTTON_H / 2;
        for (int item = ACT_PLAY; item < ITEM_COUNT; ++item) {
            bool sel = selected == item;
            const char* label = item == ACT_PLAY       ? "Start the game"
                                : item == ACT_CONTINUE ? "Continue"
                                : can_continue         ? "Back"
                                                       : "Back to the LiveArea";
            int key_w = item == ACT_PLAY ? TextRun(0, 0, "START", 0, FACE_BOLD, 12, 1, false) + 16
                                         : 24;
            int w = 16 + key_w + 10 + TextWidth(label, FACE_BOLD, FS_BUTTON) + 18;
            item_w[item] = item_h[item] = 0;
            if (item == ACT_CONTINUE && !can_continue) {
                continue;
            }
            item_x[item] = x;
            item_y[item] = BUTTON_Y;
            item_w[item] = w;
            item_h[item] = BUTTON_H;
            if (sel) {
                FillRound(x - 4, BUTTON_Y - 4, w + 8, BUTTON_H + 8, 14, C_ACCENT, 110);
            }
            if (item == ACT_PLAY) {
                FillRound(x, BUTTON_Y, w, BUTTON_H, 10, sel ? 0x6BE3BA : C_ACCENT, 255);
                DrawKeycap(x + 16, cy, "START", C_ON_ACCENT, C_ACCENT);
                DrawText(x + 16 + key_w + 10, BUTTON_Y + 28, label, C_ON_ACCENT, FACE_BOLD,
                         FS_BUTTON);
            } else {
                FillRound(x, BUTTON_Y, w, BUTTON_H, 10, sel ? C_PANEL_HI : C_PANEL, 255);
                DrawSymbol(x + 16 + 12, cy, item == ACT_CONTINUE ? SYM_SQUARE : SYM_TRIANGLE);
                DrawText(x + 16 + key_w + 10, BUTTON_Y + 28, label, C_TEXT, FACE_BOLD, FS_BUTTON);
            }
            x += w + 14;
        }
        /* key help, against the right edge */
        {
            const char* change = "change";
            const char* reset = "defaults";
            int sel_w = TextRun(0, 0, "SELECT", 0, FACE_BOLD, 12, 1, false) + 16;
            int symbols = can_continue ? 0 : 23 + 4 + 23 + 8 + TextWidth(change, FACE_REGULAR, FS_SMALL) + 22;
            int total = symbols + sel_w + 8 + TextWidth(reset, FACE_REGULAR, FS_SMALL);
            int hx = LIST_X + LIST_W - total;
            if (!can_continue) {
                DrawSymbol(hx + 11, cy, SYM_CROSS);
                DrawSymbol(hx + 23 + 4 + 11, cy, SYM_CIRCLE);
                hx += 23 + 4 + 23 + 8;
                hx += DrawText(hx, cy + 5, change, C_DIM, FACE_REGULAR, FS_SMALL) + 22;
            }
            hx += DrawKeycap(hx, cy, "SELECT", C_KEYCAP, C_DIM) + 8;
            DrawText(hx, cy + 5, reset, C_DIM, FACE_REGULAR, FS_SMALL);
        }
    }
    if (dialog_open) {
        DrawDialog();
    }
}

/* ===== input ===== */

#define REPEAT_DELAY 24 /* frames before a held arrow repeats */
#define REPEAT_RATE 6

static int ItemAt(int x, int y) {
    for (int i = 0; i < ITEM_COUNT; ++i) {
        if (x >= item_x[i] && x < item_x[i] + item_w[i] && y >= item_y[i] &&
            y < item_y[i] + item_h[i]) {
            return i;
        }
    }
    return -1;
}

static void DialogAnswer(int answer) {
    dialog_open = false;
    if (answer == 0) {
        values[OPT_AUTOSAVE] = 1; /* the next automatic save replaces it */
    }
    printf("[menu] auto save question: %s\n",
           answer == 0 ? "turned on" : answer == 1 ? "kept off" : "cancelled");
}

/* 1: play, 2: continue, 0: back to the LiveArea, -1: still in the menu */
static int Activate(int item, int step) {
    if (item < OPT_COUNT) {
        int count = ValueCount(item);
        if (item == OPT_AUTOSAVE && !values[item] &&
            Vita_AutosaveAheadText(dialog_save, sizeof(dialog_save))) {
            dialog_open = true;
            dialog_choice = 0;
            return -1;
        }
        values[item] = (values[item] + step + count) % count;
        return -1;
    }
    return item == ACT_PLAY ? 1 : item == ACT_CONTINUE ? 2 : 0;
}

static bool Shown(int item) {
    return item < OPT_COUNT ? Visible(item) : item != ACT_CONTINUE || can_continue;
}

/* the next item shown, up (-1) or down (+1) */
static int NextItem(int item, int step) {
    do {
        item = (item + step + ITEM_COUNT) % ITEM_COUNT;
    } while (!Shown(item));
    return item;
}

int Vita_OptionsMenu(void) {
    const uint32_t arrows = SCE_CTRL_UP | SCE_CTRL_DOWN | SCE_CTRL_LEFT | SCE_CTRL_RIGHT;
    SceCtrlData pad;
    uint32_t prev;
    int held = 0, result = -1;
    bool touching = true, dirty = true;
    printf("[menu] options menu\n");
    LoadValues();
    can_continue = Vita_CardContinueInfo(continue_text, sizeof(continue_text));
    printf("[menu] continue: %s\n", can_continue ? continue_text : "no last save");
    if (!DisplayOpen() || !FontOpen()) {
        printf("[menu] no display or no font: the game starts\n");
        FontClose();
        DisplayClose();
        return 1;
    }
    MakeBackdrop();
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_DIGITAL);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    /* what is held when the menu opens waits for a release */
    memset(&pad, 0, sizeof(pad));
    sceCtrlPeekBufferPositive(0, &pad, 1);
    prev = pad.buttons;
    selected = 0;
    while (result < 0) {
        SceTouchData touch;
        uint32_t now, pressed;
        int step = 0;
        memset(&pad, 0, sizeof(pad));
        sceCtrlPeekBufferPositive(0, &pad, 1);
        now = pad.buttons;
        pressed = now & ~prev;
        prev = now;
        if (now & arrows) {
            if (++held > REPEAT_DELAY && (held - REPEAT_DELAY) % REPEAT_RATE == 0) {
                pressed |= now & arrows;
            }
        } else {
            held = 0;
        }
        if (dialog_open) {
            /* the automatic save's question: nothing else until answered */
            if (pressed & (SCE_CTRL_UP | SCE_CTRL_LEFT)) {
                dialog_choice = (dialog_choice + 2) % 3;
            }
            if (pressed & (SCE_CTRL_DOWN | SCE_CTRL_RIGHT)) {
                dialog_choice = (dialog_choice + 1) % 3;
            }
            if (pressed & (SCE_CTRL_CROSS | SCE_CTRL_CIRCLE)) {
                DialogAnswer(dialog_choice);
            } else if (pressed & SCE_CTRL_TRIANGLE) {
                DialogAnswer(2);
            }
            dirty |= pressed != 0;
            pressed = 0;
        }
        if (pressed & SCE_CTRL_UP) {
            selected = NextItem(selected, -1);
            dirty = true;
        }
        if (pressed & SCE_CTRL_DOWN) {
            selected = NextItem(selected, 1);
            dirty = true;
        }
        if (pressed & SCE_CTRL_LEFT) {
            step = -1;
        }
        if (pressed & (SCE_CTRL_RIGHT | SCE_CTRL_CROSS | SCE_CTRL_CIRCLE)) {
            step = 1;
        }
        if (step) {
            if (selected < OPT_COUNT || (pressed & (SCE_CTRL_CROSS | SCE_CTRL_CIRCLE))) {
                result = Activate(selected, step);
            } else {
                /* left/right between the buttons */
                do {
                    selected = ACT_PLAY + (selected - ACT_PLAY + step + 3) % 3;
                } while (!Shown(selected));
            }
            defaults_note = false;
            dirty = true;
        }
        if (pressed & SCE_CTRL_START) {
            result = 1;
        }
        if ((pressed & SCE_CTRL_SQUARE) && can_continue) {
            result = 2;
        }
        if (pressed & SCE_CTRL_TRIANGLE) {
            result = 0;
        }
        if (pressed & SCE_CTRL_SELECT) {
            DefaultValues();
            defaults_note = true;
            dirty = true;
        }
        /* a row hidden by the change (the camera settings without the
         * third-person camera): back to the row above it */
        if (selected < OPT_COUNT && !Visible(selected)) {
            selected = NextItem(selected, -1);
        }
        if (pressed) {
            printf("[menu] buttons 0x%05X: item %d\n", (unsigned)pressed, selected);
        }
        /* a tap selects a row and changes it, or presses a button */
        memset(&touch, 0, sizeof(touch));
        if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &touch, 1) >= 0) {
            bool down = touch.reportNum > 0;
            if (down && !touching && dialog_open) {
                int answer = DialogAnswerAt(touch.report[0].x / 2, touch.report[0].y / 2);
                if (answer >= 0) {
                    DialogAnswer(answer);
                    dirty = true;
                }
            } else if (down && !touching) {
                int item = ItemAt(touch.report[0].x / 2, touch.report[0].y / 2);
                if (item >= 0) {
                    selected = item;
                    result = Activate(item, 1);
                    defaults_note = false;
                    dirty = true;
                }
            }
            touching = down;
        }
        if (dirty && result < 0) {
            Draw();
            Flip();
            dirty = false;
        } else if (shown) {
            /* the same image again: the system sees an application that
             * presents frames (screen captures need it) */
            Show(fbs[back ^ 1]);
        } else {
            sceDisplayWaitVblankStart();
        }
    }
    if (!SaveValues()) {
        printf("[menu] could not write " ARGS_PATH "\n");
    }
    FontClose();
    DisplayClose();
    printf("[menu] %s\n", result == 2 ? "continue" : result ? "start the game" : "back to the LiveArea");
    return result;
}

/* which LiveArea item started the application: Options (psla:-options) or
 * Continue (psla:-continue). No button held at launch instead: the
 * application sees no button during its first second while one is held
 * through the launch (measured with Select on 2026-12-10), the system keeps
 * them from it. */
int Vita_LiveAreaRequest(void) {
    SceAppUtilInitParam init;
    SceAppUtilBootParam boot;
    int requested = VITA_LIVEAREA_NONE;
    memset(&init, 0, sizeof(init));
    memset(&boot, 0, sizeof(boot));
    if (sceAppUtilInit(&init, &boot) >= 0) {
        SceAppUtilAppEventParam event;
        memset(&event, 0, sizeof(event));
        if (sceAppUtilReceiveAppEvent(&event) >= 0 && event.type == 0x05) {
            static char parameter[2048]; /* a LiveArea event */
            memset(parameter, 0, sizeof(parameter));
            sceAppUtilAppEventParseLiveArea(&event, parameter);
            printf("[vita] LiveArea parameter: %s\n", parameter);
            requested = strstr(parameter, "-options")    ? VITA_LIVEAREA_OPTIONS
                        : strstr(parameter, "-continue") ? VITA_LIVEAREA_CONTINUE
                                                         : VITA_LIVEAREA_NONE;
        }
        sceAppUtilShutdown();
    }
    return requested;
}
