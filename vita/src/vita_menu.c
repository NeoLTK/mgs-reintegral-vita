/* Options menu, shown before the game when the LiveArea's "Options" item
 * started the application (its target is psla:-options; if the game is
 * already running, the item only brings it back: close it first). It edits
 * ux0:data/mgs/args.txt, then starts the game or goes back to the LiveArea.
 *
 * The settings and the pages that show them are vita_settings.c's, the same
 * as the pause menu's (vita_pause.c); the texts that explain them are here.
 *
 * Drawn by the CPU into a canvas copied to the display (sceDisplay, no GXM:
 * the game's renderer initializes GXM afterwards), with the system's vector
 * font (ScePvf). Pad: up/down to choose, left/right to change a setting,
 * Circle to change it, open a page or press a button, and, as in the game,
 * Cross to go back to the page above; so does Triangle, which leaves the
 * first page for the LiveArea. L/R for the page beside, Start to play, Square
 * to continue the last save used (when one is on the card, vita_card.c),
 * Select for the defaults of the page shown and of those under it. A tap on
 * the front screen changes a row, opens its page or presses a button.
 *
 * On the two views' pages each row is an action of the game and its key.
 * Circle or a tap asks for another one, which is the next button pressed or
 * zone touched (Vita_AskedKey): no other row changes, but the one of the
 * action that had that key. */

#include <limits.h>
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
#include <psp2/kernel/sysmem.h>
#include <psp2/pvf.h>
#include <psp2/touch.h>
#include "vita_port.h"
#include "vita_settings.h"

#define SCREEN_W 960
#define SCREEN_H 544

/* ===== what the rows do ===== */

/* each value of a setting; the keys' are made by KeyHelp */
static const char* const setting_help[SET_COUNT][5] = {
    [SET_VIEW] =
        {"The original game's cameras, fixed or following depending on the area.",
         "Experimental: a camera behind Snake, turned with the right stick. The scenery was"
         " built for the original view: holes and missing walls are possible.",
         "The same, a third farther from Snake: more of the area in view."},
    [SET_FOLLOW] =
        {"The camera swings back behind Snake as he turns, within a limit; past it, it stays.",
         "The camera always swings back behind Snake, however far he turns.",
         "A smooth swing behind Snake that eases off past 90°, and swings round when he stops"
         " facing the camera.",
         "A smooth swing behind Snake that eases off past 90°, without swinging round when he"
         " stops.",
         "Follows Snake's path, drawn behind him as fast as he moves; no flip on a half-turn,"
         " turning eases in and out."},
    [SET_HEIGHT] =
        {"The camera follows the height of Snake's eyes: it bobs with him as he runs.",
         "His eyes' height, smoothed: most of the bobbing goes, the rest follows a little late.",
         "The floor under Snake, plus his eyes' height smoothed over half a second: no bobbing,"
         " stairs followed at once, crouching eased."},
    [SET_TWIN_STICK] =
        {"First-person views are the original game's: they start where Snake faces, the left"
         " stick aims and he stands still.",
         "In first person (Triangle, scope, Stinger, PSG1...), the aim starts where the camera"
         " looks, the right stick aims and the left one moves Snake."},
    [SET_DOUBLE_TAP] =
        {"Double taps on the screen do nothing; the pause menu still changes the view.",
         "In game, a double tap on the left of the screen's centre changes the view, on its"
         " right the third-person follow. The pause menu has them too."},
    [SET_TPS_SPEED] =
        {"The right stick turns the third-person camera slowly (60%).",
         "The right stick's normal speed for the third-person camera.",
         "The right stick turns the third-person camera faster (150%).",
         "The right stick turns the third-person camera twice as fast."},
    [SET_FPS_SPEED] =
        {"The right stick aims slowly (60%).",
         "The right stick's normal aiming speed.",
         "The right stick aims faster (150%).",
         "The right stick aims twice as fast.",
         "The right stick aims at the speed chosen for the third-person camera."},
    [SET_DEAD_ZONE] =
        {"The screen's touch zones work right up to its edges.",
         "Touches that start on the edges of the screen (3.5 mm) do nothing: a thumb on a stick"
         " will not press them.",
         "Touches that start within 6.5 mm of the edges of the screen do nothing.",
         "Touches that start within 10 mm of the edges of the screen do nothing."},
    [SET_FAST_CODEC] =
        {"Codec calls play as in the original game.",
         "Hold Triangle during a Codec call to run through it."},
    [SET_ASPECT] =
        {"The original game's picture, with black bars on the sides.",
         "The engine widens the field of view itself: nothing is stretched or cropped."},
    [SET_SCALE] =
        {"The sharpest: the game is rendered at 3× (larger than the screen), then scaled down.",
         "Rendered at 2× then scaled up: a little softer, less work for the GPU."},
    [SET_GEOMETRY] =
        {"As on the PS1: the corners of models snap to whole pixels, so models shake as they or"
         " the camera move.",
         "Models are drawn at their exact position on screen: the PS1's polygon jitter is gone."},
    [SET_TEXTURES] =
        {"As on the PS1: textures bend and swim across large polygons seen at an angle.",
         "The textures of models follow the perspective, without bending. A little more work for"
         " the GPU."},
    [SET_THIN_FACES] =
        {"As on the PS1, faces seen edge-on, thinner than a pixel, are not drawn: with subpixel"
         " geometry a hairline can open at a joint in some poses.",
         "Those faces are drawn on Snake: no hairline at his joints, at no measurable cost.",
         "Drawn on Snake and the other characters (guards, bosses, animals): no hairline at"
         " their joints.",
         "Drawn everywhere, as RE:INTEGRAL does on PC: up to 5 fps less in the heaviest scenes."},
    [SET_GPU_THREAD] =
        {"The game's graphics commands run on another core: much smoother in busy scenes, up"
         " to one frame of delay.",
         "Everything on the game's core: minimal delay, but slowdowns in busy scenes."},
    [SET_MIXER] =
        {"Reverb and final mixing run separately: about 2.5 ms freed every frame.",
         "All the sound on the game's core: to compare if the sound has issues."},
    [SET_LATENCY] =
        {"Sound is prepared 81 ms ahead: no dropouts on scene changes.",
         "More responsive sound (35 ms less), but dropouts on scene changes."},
    [SET_AUTOSAVE] =
        {"No automatic save. An Auto Save already on the card stays there.",
         "The game saves itself at each new area, in a slot of its own (Auto Save) replaced each"
         " time; manual saves are left alone, and it does not count as a save."},
};

static const char* const page_help[VITA_PAGES] = {
    [VITA_PAGE_TPS_MODE] = "An experimental camera behind Snake instead of the original ones, and"
                           " aiming with both sticks.",
    [VITA_PAGE_CONTROLS] = "The key of each of the game's actions, in each view: a button, a side"
                           " of the screen or of the rear touchpad.",
    [VITA_PAGE_TPS] = "The keys while Snake is seen from outside, by the original cameras or the"
                      " third-person one. Those not changed here follow the button type of the"
                      " game's own options.",
    [VITA_PAGE_FPS] = "The keys while looking through Snake's eyes (first person, scope,"
                      " Stinger, PSG1...): those of the TPS view unless changed here.",
    [VITA_PAGE_GRAPHICS] = "The picture's format and resolution, and what steadies the PS1's 3D.",
    [VITA_PAGE_SOUND] = "Where the sound is mixed, and how far ahead.",
};

/* what the actions do */
static const char* const action_help[VITA_ACTIONS] = {
    [VITA_FIRE] = "Fires or uses the weapon in hand; bare-handed, grabs an enemy.",
    [VITA_PUNCH] = "Punches and kicks, knocks on the wall Snake leans on, climbs ladders.",
    [VITA_CROUCH] = "Crouches, crawls on the move, and stands up again.",
    [VITA_FIRST_PERSON] = "Looks through Snake's eyes while held.",
    [VITA_QUICK_ITEM] = "Puts away the item in use, or takes it back.",
    [VITA_QUICK_WEAPON] = "Puts away the weapon in hand, or takes it back.",
    [VITA_ITEM_WINDOW] = "Opens the item window while held, browsed with the D-pad or a stick",
    [VITA_WEAPON_WINDOW] = "Opens the weapon window while held, browsed with the D-pad or a stick",
    [VITA_CODEC] = "Opens the Codec, which also saves the game."};

static int values[SET_COUNT]; /* each setting's value, as an index of its names */

/* what the action does, or why it has no key, then how to give it one */
static void KeyHelp(int row, char* text, size_t size) {
    int key = Vita_SettingKey(values, row), holder = Vita_KeyHolder(values, row);
    int action = (row - SET_TPS_KEYS) % VITA_ACTIONS;
    bool fps = row >= SET_FPS_KEYS;
    int n;
    if (holder >= 0 && fps && holder < SET_FPS_KEYS) {
        n = snprintf(text, size, "No key, as in the TPS view.");
    } else if (holder >= 0) {
        n = snprintf(text, size, "No key: %s is now the key of %s.",
                     vita_settings[holder].names[values[holder]], vita_settings[holder].label);
    } else {
        bool window = action == VITA_ITEM_WINDOW || action == VITA_WEAPON_WINDOW;
        bool screen = key == VITA_KEY_SCREEN_LEFT || key == VITA_KEY_SCREEN_RIGHT;
        n = snprintf(text, size, "%s%s", action_help[action],
                     !window ? "" : screen ? ", or by sliding that thumb." : ".");
    }
    snprintf(text + n, size - (size_t)n, "\nCircle, then the key you want, to change it.");
}

static void RowHelp(int row, char* text, size_t size) {
    const char* needs;
    int n = 0;
    if (row >= SET_COUNT) {
        snprintf(text, size, "%s", page_help[row - SET_COUNT]);
        return;
    }
    if (Vita_IsKeySetting(row)) {
        KeyHelp(row, text, size);
        return;
    }
    needs = Vita_SettingNeeds(values, row);
    if (needs) {
        n = snprintf(text, size, "No effect without %s. ", needs);
    }
    snprintf(text + n, size - (size_t)n, "%s", setting_help[row][values[row]]);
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

/* text over lines of at most max_w pixels, cut at its line breaks and at
 * spaces (never before the ':', ';', '!' or '?' that French sets apart);
 * returns the line count */
static int Wrap(int x, int y, int max_w, int line_h, const char* s, uint32_t rgb, int face,
                int size, bool draw) {
    char line[256];
    int lines = 0;
    while (*s) {
        size_t best = 0, end = 0;
        while (s[end] && s[end] != '\n') {
            size_t next = end;
            while (s[next] == ' ') {
                ++next;
            }
            while (s[next] && s[next] != ' ' && s[next] != '\n') {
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
        for (s += best; *s == ' ' || *s == '\n'; ++s) {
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
#define C_IDLE 0x5B736C /* a setting without effect for now */
#define C_LINE 0x1D3833
#define C_PANEL 0x0F1F1E
#define C_PANEL_HI 0x183031
#define C_ON_ACCENT 0x052019
#define C_KEYCAP 0x22302E
#define C_NONE 0xE0A54A /* an action without a key */

#define LIST_X 64
#define LIST_W 832
#define LIST_Y 82
#define ROW_H 44     /* up to seven rows above the help box */
#define KEY_ROW_H 31 /* the ten of the views' pages */
#define HELP_Y 398
#define HELP_H 76
#define HELP_LINE 22
#define BUTTON_Y 486
#define BUTTON_H 42

#define FS_SMALL 15
#define FS_HELP 18
#define FS_ROW 22
#define FS_BUTTON 19
#define FS_TITLE 32

/* the items: the page's rows, then the buttons */
enum { ACT_PLAY = VITA_PAGE_ROWS, ACT_CONTINUE, ACT_BACK, ITEM_COUNT };

static int page; /* VITA_PAGE_* */
static int rows[VITA_PAGE_ROWS], row_count, row_h;
static int page_row[VITA_PAGES]; /* the row selected on each page */
static int selected;
static int item_x[ITEM_COUNT], item_y[ITEM_COUNT], item_w[ITEM_COUNT], item_h[ITEM_COUNT];
static int less_x; /* where the < of the selected row is drawn */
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

/* < or > */
static void DrawChevron(int cx, int cy, int dir, uint32_t rgb) {
    const float x = (float)cx + 0.5f, y = (float)cy + 0.5f, d = (float)dir * 3.5f;
    const float s[8] = {x - d, y - 6.0f, x + d, y, x + d, y, x - d, y + 6.0f};
    Strokes(cx, cy, 9, s, 2, 1.1f, rgb);
}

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

/* the key an action waits for: the menu darkened, the two sides of the
 * screen that are keys, and in the middle what to do */
static int asking = -1; /* the action's setting, or -1 */
#define SIDE_W 240 /* vita_input.c's ZONE_W, in pixels */
#define ASK_X (SIDE_W + 16)
#define ASK_W (SCREEN_W - 2 * ASK_X)
#define ASK_Y 108
#define ASK_H 328
#define CANCEL_W 220
#define CANCEL_H 46
#define CANCEL_X ((SCREEN_W - CANCEL_W) / 2)
#define CANCEL_Y (ASK_Y + ASK_H - CANCEL_H - 24)

static void DrawCentred(int cx, int y, const char* s, uint32_t rgb, int face, int size) {
    DrawText(cx - TextWidth(s, face, size) / 2, y, s, rgb, face, size);
}

static void DrawSide(int x, int key) {
    const char* name = vita_settings[SET_TPS_KEYS].names[key];
    FillRound(x, 60, SIDE_W - 24, 424, 14, C_ACCENT_DIM, 255);
    FillRound(x + 2, 62, SIDE_W - 28, 420, 12, C_PANEL, 255);
    DrawCentred(x + SIDE_W / 2 - 12, 268, name, C_ACCENT, FACE_BOLD, FS_ROW);
    DrawCentred(x + SIDE_W / 2 - 12, 294, "tap here", C_DIM, FACE_REGULAR, FS_SMALL);
}

static void DrawAsk(void) {
    const VitaSetting* s = &vita_settings[asking];
    int key = Vita_SettingKey(values, asking), y = ASK_Y + 104;
    char now[64];
    FillRect(0, 0, SCREEN_W, SCREEN_H, 0x000000, 190);
    DrawSide(12, VITA_KEY_SCREEN_LEFT);
    DrawSide(SCREEN_W - SIDE_W + 12, VITA_KEY_SCREEN_RIGHT);
    FillRound(ASK_X, ASK_Y, ASK_W, ASK_H, 14, C_PANEL, 255);
    FillRound(ASK_X + 14, ASK_Y + 22, 3, 46, 1, C_ACCENT, 255);
    TextRun(ASK_X + 30, ASK_Y + 34, asking >= SET_FPS_KEYS ? "FPS VIEW" : "TPS VIEW", C_ACCENT,
            FACE_BOLD, FS_SMALL, 2, true);
    DrawText(ASK_X + 30, ASK_Y + 66, s->label, C_TEXT, FACE_BOLD, 28);
    y += HELP_LINE * Wrap(ASK_X + 30, y, ASK_W - 60, HELP_LINE,
                          "Press the button you want, or tap a side of the screen.", C_TEXT,
                          FACE_REGULAR, FS_HELP, true);
    y += HELP_LINE * Wrap(ASK_X + 30, y + 10, ASK_W - 60, HELP_LINE,
                          "For the rear touchpad, tap its left or right half twice.", C_TEXT_SOFT,
                          FACE_REGULAR, FS_HELP, true);
    snprintf(now, sizeof(now), "Now: %s", s->names[key]);
    DrawText(ASK_X + 30, y + 20, now, C_DIM, FACE_REGULAR, FS_HELP);
    FillRound(CANCEL_X, CANCEL_Y, CANCEL_W, CANCEL_H, 10, C_PANEL_HI, 255);
    {
        int cap = TextRun(0, 0, "D-PAD", 0, FACE_BOLD, 12, 1, false) + 16;
        int w = cap + 10 + TextWidth("Cancel", FACE_BOLD, FS_BUTTON), x = (SCREEN_W - w) / 2;
        DrawKeycap(x, CANCEL_Y + CANCEL_H / 2, "D-PAD", C_KEYCAP, C_TEXT_SOFT);
        DrawText(x + cap + 10, CANCEL_Y + 30, "Cancel", C_TEXT, FACE_BOLD, FS_BUTTON);
    }
}

static void AskFor(int row) {
    asking = row;
    Vita_AskKey();
}

/* a key, or VITA_KEY_NONE when given up */
static void KeyAnswer(int key) {
    if (key < VITA_KEYS) {
        Vita_ChooseKey(values, asking, key);
    }
    printf("[menu] key asked for: %s\n", vita_settings[asking].names[key]);
    asking = -1;
}

/* a setting's value; one that says "Same as TPS" with what that is */
static const char* ValueName(int row) {
    static char text[48];
    const VitaSetting* s = &vita_settings[row];
    if (row != SET_FPS_SPEED || values[row] != vita_settings[SET_TPS_SPEED].count) {
        return s->names[values[row]];
    }
    snprintf(text, sizeof(text), "%s (%s)", s->names[values[row]],
             vita_settings[SET_TPS_SPEED].names[values[SET_TPS_SPEED]]);
    return text;
}

/* an action's key, and the button that asks for another; dimmer, with where
 * it comes from, when it is the TPS view's */
static void DrawKey(int row, int right, int cy, bool sel) {
    int key = Vita_SettingKey(values, row), face = sel ? FACE_BOLD : FACE_REGULAR;
    const char* name = vita_settings[row].names[key];
    int x = right - 20 - TextWidth(name, face, FS_ROW);
    bool as_tps = row >= SET_FPS_KEYS && values[row] == VITA_KEY_USUAL;
    DrawText(x, cy + 8, name,
             key == VITA_KEY_NONE ? C_NONE : sel ? C_ACCENT : as_tps ? C_DIM : C_TEXT, face, FS_ROW);
    if (as_tps && key != VITA_KEY_NONE) {
        DrawText(x - 12 - TextWidth("as TPS", FACE_REGULAR, FS_SMALL), cy + 6, "as TPS",
                 sel ? C_DIM : C_IDLE, FACE_REGULAR, FS_SMALL);
    }
    if (sel) {
        DrawSymbol(right, cy, SYM_CIRCLE);
    }
}

static void DrawRow(int i) {
    int row = rows[i], y = LIST_Y + i * row_h, cy = y + row_h / 2;
    bool sel = selected == i, opens = row >= SET_COUNT;
    bool idle = !opens && Vita_SettingNeeds(values, row) != NULL;
    int face = sel ? FACE_BOLD : FACE_REGULAR, right = LIST_X + LIST_W - 26;
    item_x[i] = LIST_X;
    item_y[i] = y;
    item_w[i] = LIST_W;
    item_h[i] = row_h;
    if (sel) {
        FillRound(LIST_X, y + 2, LIST_W, row_h - 4, 9, C_ACCENT, 30);
        FillRound(LIST_X + 7, cy - 10, 4, 20, 2, C_ACCENT, 255);
    } else if (i + 1 < row_count && selected != i + 1) {
        FillRect(LIST_X + 24, y + row_h, LIST_W - 48, 1, C_LINE, 170);
    }
    DrawText(LIST_X + 24, cy + 8, opens ? vita_pages[row - SET_COUNT].label : vita_settings[row].label,
             idle ? C_IDLE : sel ? C_TEXT : C_TEXT_SOFT, FACE_REGULAR, FS_ROW);
    if (opens) {
        DrawChevron(right, cy, 1, sel ? C_ACCENT : C_DIM);
    } else if (Vita_IsKeySetting(row)) {
        DrawKey(row, right, cy, sel);
    } else {
        const char* value = ValueName(row);
        int x = right - 20 - TextWidth(value, face, FS_ROW);
        DrawText(x, cy + 8, value, idle ? C_IDLE : sel ? C_ACCENT : C_TEXT, face, FS_ROW);
        if (sel) {
            less_x = x - 18;
            DrawChevron(less_x, cy, -1, C_ACCENT);
            DrawChevron(right, cy, 1, C_ACCENT);
        }
    }
}

/* the title: where the page is, above its name */
static void DrawTitle(void) {
    const char* note = defaults_note ? (page == VITA_PAGE_ROOT ? "All the defaults restored"
                                                               : "This page's defaults restored")
                                     : "Saved to " VITA_DATA_DIR "/args.txt";
    int parent = vita_pages[page].parent, x = LIST_X;
    if (parent < 0) {
        TextRun(x, 30, "MGS INTEGRAL  ·  PS VITA", C_ACCENT, FACE_BOLD, FS_SMALL, 2, true);
    } else {
        x += TextRun(x, 30, "OPTIONS", C_ACCENT, FACE_BOLD, FS_SMALL, 2, true);
        if (parent != VITA_PAGE_ROOT) {
            char upper[32];
            size_t n = 0;
            for (const char* s = vita_pages[parent].label; *s && n + 1 < sizeof(upper); ++s) {
                upper[n++] = (char)(*s >= 'a' && *s <= 'z' ? *s - 32 : *s);
            }
            upper[n] = 0;
            x += 12 + TextRun(x + 12, 30, "/", C_ACCENT_DIM, FACE_BOLD, FS_SMALL, 0, true);
            TextRun(x + 12, 30, upper, C_ACCENT, FACE_BOLD, FS_SMALL, 2, true);
        }
    }
    DrawText(LIST_X, 62, parent < 0 ? "Options" : vita_pages[page].label, C_TEXT, FACE_BOLD,
             FS_TITLE);
    DrawText(LIST_X + LIST_W - TextWidth(note, FACE_REGULAR, FS_SMALL), 60, note,
             defaults_note ? C_ACCENT : C_DIM, FACE_REGULAR, FS_SMALL);
    FillRect(LIST_X, 72, LIST_W, 1, C_ACCENT_DIM, 170);
}

/* what the selection does */
static void DrawHelp(void) {
    char help[384];
    int lines;
    if (selected < row_count) {
        RowHelp(rows[selected], help, sizeof(help));
    } else if (selected == ACT_CONTINUE) {
        snprintf(help, sizeof(help),
                 "Saves the settings and resumes the last save used, at its area's entry: %s.",
                 continue_text);
    } else {
        snprintf(help, sizeof(help), "%s",
                 selected == ACT_PLAY ? "Saves the settings and starts the game."
                 : vita_pages[page].parent >= 0
                     ? "Back to the page above."
                     : "Saves the settings and goes back to the LiveArea without starting the"
                       " game.");
    }
    lines = Wrap(0, 0, LIST_W - 52, HELP_LINE, help, 0, FACE_REGULAR, FS_HELP, false);
    FillRound(LIST_X, HELP_Y, LIST_W, HELP_H, 8, C_PANEL, 235);
    FillRound(LIST_X + 10, HELP_Y + 13, 3, HELP_H - 26, 1, C_ACCENT_DIM, 255);
    Wrap(LIST_X + 28, HELP_Y + (HELP_H - lines * HELP_LINE) / 2 + 16, LIST_W - 52, HELP_LINE,
         help, C_TEXT_SOFT, FACE_REGULAR, FS_HELP, true);
}

/* the buttons: Continue only with a last save */
static void DrawButtons(void) {
    bool root = vita_pages[page].parent < 0;
    int x = LIST_X, cy = BUTTON_Y + BUTTON_H / 2, hx = LIST_X + LIST_W;
    for (int item = ACT_PLAY; item < ITEM_COUNT; ++item) {
        bool sel = selected == item;
        const char* label = item == ACT_PLAY       ? "Start the game"
                            : item == ACT_CONTINUE ? "Continue"
                            : !root                ? "Back"
                            : can_continue         ? "LiveArea"
                                                   : "Back to the LiveArea";
        int key_w = item == ACT_PLAY ? TextRun(0, 0, "START", 0, FACE_BOLD, 12, 1, false) + 16 : 24;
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
            DrawText(x + 16 + key_w + 10, BUTTON_Y + 28, label, C_ON_ACCENT, FACE_BOLD, FS_BUTTON);
        } else {
            FillRound(x, BUTTON_Y, w, BUTTON_H, 10, sel ? C_PANEL_HI : C_PANEL, 255);
            DrawSymbol(x + 16 + 12, cy,
                       item == ACT_CONTINUE ? SYM_SQUARE : root ? SYM_TRIANGLE : SYM_CROSS);
            DrawText(x + 16 + key_w + 10, BUTTON_Y + 28, label, C_TEXT, FACE_BOLD, FS_BUTTON);
        }
        x += w + 14;
    }
    /* the other keys, against the right edge */
    hx -= TextWidth("defaults", FACE_REGULAR, FS_SMALL);
    DrawText(hx, cy + 5, "defaults", C_DIM, FACE_REGULAR, FS_SMALL);
    hx -= 8 + TextRun(0, 0, "SELECT", 0, FACE_BOLD, 12, 1, false) + 16;
    DrawKeycap(hx, cy, "SELECT", C_KEYCAP, C_DIM);
    if (!root) {
        hx -= 22 + TextWidth("pages", FACE_REGULAR, FS_SMALL);
        DrawText(hx, cy + 5, "pages", C_DIM, FACE_REGULAR, FS_SMALL);
        hx -= 8 + TextRun(0, 0, "R", 0, FACE_BOLD, 12, 1, false) + 16;
        DrawKeycap(hx, cy, "R", C_KEYCAP, C_DIM);
        hx -= 4 + TextRun(0, 0, "L", 0, FACE_BOLD, 12, 1, false) + 16;
        DrawKeycap(hx, cy, "L", C_KEYCAP, C_DIM);
    }
}

static void Draw(void) {
    memcpy(px, backdrop, SCREEN_W * SCREEN_H * 4);
    DrawTitle();
    for (int i = 0; i < VITA_PAGE_ROWS; ++i) {
        item_w[i] = item_h[i] = 0;
        if (i < row_count) {
            DrawRow(i);
        }
    }
    DrawHelp();
    DrawButtons();
    if (dialog_open) {
        DrawDialog();
    } else if (asking >= 0) {
        DrawAsk();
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

static void Select(int item) {
    if (item == selected) {
        return;
    }
    selected = item;
    if (item < row_count) {
        page_row[page] = item;
    }
}

static void OpenPage(int which) {
    page = which;
    row_count = Vita_PageRows(page, 0, rows);
    row_h = row_count > 7 ? KEY_ROW_H : ROW_H;
    selected = -1;
    Select(page_row[page]);
}

/* the page above, on the row that opens this one; false on the first page */
static bool LeavePage(void) {
    int parent = vita_pages[page].parent;
    if (parent < 0) {
        return false;
    }
    for (int i = 0; i < vita_pages[parent].count; ++i) {
        if (vita_pages[parent].rows[i] == VITA_ROW_PAGE(page)) {
            page_row[parent] = i;
        }
    }
    OpenPage(parent);
    return true;
}

static void DialogAnswer(int answer) {
    dialog_open = false;
    if (answer == 0) {
        values[SET_AUTOSAVE] = 1; /* the next automatic save replaces it */
    }
    printf("[menu] auto save question: %s\n",
           answer == 0 ? "turned on" : answer == 1 ? "kept off" : "cancelled");
}

/* left (step -1), right (1), or Circle and a tap (chosen): 1 to play, 2 to
 * continue, 0 for the LiveArea, -1 still in the menu */
static int Activate(int item, int step, bool chosen) {
    if (item < row_count) {
        int row = rows[item];
        if (Vita_IsKeySetting(row)) {
            if (chosen) {
                AskFor(row);
            }
        } else if (row >= SET_COUNT) {
            if (step > 0) {
                OpenPage(row - SET_COUNT);
            } else {
                LeavePage();
            }
        } else if (row == SET_AUTOSAVE && !values[row] &&
                   Vita_AutosaveAheadText(dialog_save, sizeof(dialog_save))) {
            dialog_open = true;
            dialog_choice = 0;
        } else {
            Vita_SettingStep(values, row, step);
        }
        return -1;
    }
    return item == ACT_PLAY ? 1 : item == ACT_CONTINUE ? 2 : LeavePage() ? -1 : 0;
}

/* the next item shown, up (-1) or down (+1) */
static int NextItem(int item, int step) {
    do {
        item = (item + step + ITEM_COUNT) % ITEM_COUNT;
    } while ((item >= row_count && item < ACT_PLAY) || (item == ACT_CONTINUE && !can_continue));
    return item;
}

int Vita_OptionsMenu(void) {
    const uint32_t arrows = SCE_CTRL_UP | SCE_CTRL_DOWN | SCE_CTRL_LEFT | SCE_CTRL_RIGHT;
    char root[128];
    SceCtrlData pad;
    uint32_t prev;
    int held = 0, result = -1; /* held: the frames an arrow has been */
    bool touching = true, dirty = true;
    printf("[menu] options menu\n");
    Vita_SettingsRead(values);
    /* a test's other memory card folder, for the questions about its saves */
    if (Vita_ArgsValue("--vita-card-root=", root, sizeof(root))) {
        Vita_CardSetRoot(root);
    }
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
    OpenPage(VITA_PAGE_ROOT);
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
        if (asking >= 0) {
            /* every button is an answer, but the D-pad and Start, which give
             * up; what answered is not a key of the menu until it is pressed
             * again */
            int key = Vita_AskedKey();
            if (key >= 0) {
                KeyAnswer(key);
                prev = ~0u;
                held = INT_MIN;
                dirty = true;
            }
            pressed = 0;
        } else if (dialog_open) {
            /* the automatic save's question: nothing else until answered */
            if (pressed & (SCE_CTRL_UP | SCE_CTRL_LEFT)) {
                dialog_choice = (dialog_choice + 2) % 3;
            }
            if (pressed & (SCE_CTRL_DOWN | SCE_CTRL_RIGHT)) {
                dialog_choice = (dialog_choice + 1) % 3;
            }
            if (pressed & SCE_CTRL_CIRCLE) {
                DialogAnswer(dialog_choice);
            } else if (pressed & (SCE_CTRL_CROSS | SCE_CTRL_TRIANGLE)) {
                DialogAnswer(2);
            }
            dirty |= pressed != 0;
            pressed = 0;
        }
        if (pressed) {
            printf("[menu] buttons 0x%05X: page %d, item %d\n", (unsigned)pressed, page, selected);
            defaults_note = false;
            dirty = true;
        }
        if (pressed & SCE_CTRL_UP) {
            Select(NextItem(selected, -1));
        }
        if (pressed & SCE_CTRL_DOWN) {
            Select(NextItem(selected, 1));
        }
        if (pressed & SCE_CTRL_LEFT) {
            step = -1;
        }
        if (pressed & (SCE_CTRL_RIGHT | SCE_CTRL_CIRCLE)) {
            step = 1;
        }
        if (step) {
            if (selected < row_count || (pressed & SCE_CTRL_CIRCLE)) {
                result = Activate(selected, step, (pressed & SCE_CTRL_CIRCLE) != 0);
            } else {
                /* left/right between the buttons */
                int item = selected;
                do {
                    item = ACT_PLAY + (item - ACT_PLAY + step + 3) % 3;
                } while (item == ACT_CONTINUE && !can_continue);
                Select(item);
            }
        } else if (pressed & SCE_CTRL_START) {
            result = 1;
        } else if ((pressed & SCE_CTRL_SQUARE) && can_continue) {
            result = 2;
        } else if (pressed & SCE_CTRL_CROSS) {
            LeavePage(); /* on the first page, nothing */
        } else if (pressed & SCE_CTRL_TRIANGLE) {
            result = LeavePage() ? -1 : 0;
        } else if ((pressed & (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER)) &&
                   vita_pages[page].parent >= 0) {
            int beside = Vita_PageBeside(page, 0, pressed & SCE_CTRL_LTRIGGER ? -1 : 1);
            if (vita_pages[beside].parent == VITA_PAGE_CONTROLS) {
                page_row[beside] = page_row[page]; /* the same action in the other view */
            }
            OpenPage(beside);
        } else if (pressed & SCE_CTRL_SELECT) {
            Vita_SettingsDefaults(values, page);
            defaults_note = true;
        }
        /* a tap selects a row and changes it (back with the < of the row
         * already selected) or opens its page, or presses a button */
        memset(&touch, 0, sizeof(touch));
        if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &touch, 1) >= 0) {
            bool down = touch.reportNum > 0;
            int x = touch.report[0].x / 2, y = touch.report[0].y / 2;
            if (down && !touching && asking >= 0) {
                /* the sides of the screen are Vita_AskedKey's */
                if (x >= CANCEL_X && x < CANCEL_X + CANCEL_W && y >= CANCEL_Y &&
                    y < CANCEL_Y + CANCEL_H) {
                    KeyAnswer(VITA_KEY_NONE);
                    dirty = true;
                }
            } else if (down && !touching && dialog_open) {
                int answer = DialogAnswerAt(x, y);
                if (answer >= 0) {
                    DialogAnswer(answer);
                    dirty = true;
                }
            } else if (down && !touching && result < 0) {
                int item = ItemAt(x, y);
                if (item >= 0) {
                    bool less = item == selected && item < row_count && rows[item] < SET_COUNT &&
                                !Vita_IsKeySetting(rows[item]) && x >= less_x - 44 &&
                                x <= less_x + 14;
                    Select(item);
                    result = Activate(item, less ? -1 : 1, true);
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
    if (!Vita_SettingsWrite(values)) {
        printf("[menu] could not write " VITA_DATA_DIR "/args.txt\n");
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
