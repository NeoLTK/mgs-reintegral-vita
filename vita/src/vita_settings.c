/* The port's settings (vita_settings.h): the one table of their names, values
 * and args.txt flags, the pages both menus show them on, and args.txt itself,
 * read at the start and rewritten by the menus.
 *
 * args.txt holds the flags of the settings that differ from their defaults,
 * RE:INTEGRAL's own among them (--widescreen, --geometry-precision), and
 * whatever else the player put there (language packs, --stage): those lines
 * are kept as they are. */

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vita_port.h"
#include "vita_settings.h"

#define ARGS_PATH VITA_DATA_DIR "/args.txt"
#define MENU_HEADER "# Options menu"
#define OLD_MENU_HEADER "# Options du menu" /* written by the first versions */

int vita_camera_view;
int vita_camera_follow = 1;
int vita_camera_height;
int vita_camera_speed = 2;
int vita_aim_speed = 5;
int vita_twin_stick;
int vita_double_tap;
int vita_touch_deadzone = 1;
int vita_fast_codec;
int vita_autosave; /* vita_port.h */
int vita_keys[2][VITA_ACTIONS] = {
    {[0 ... VITA_ACTIONS - 1] = VITA_KEY_USUAL}, {[0 ... VITA_ACTIONS - 1] = VITA_KEY_USUAL}};
int vita_button_type;
static int own[SET_COUNT]; /* the settings without such a variable */

/* ===== the table ===== */

static const char* const from0[] = {"0", "1", "2", "3"};
static const char* const from1[] = {"1", "2", "3", "4", "5"};
static const char* const scales[] = {"3", "2"};
static const char* const keys[] = {"l",        "r",      "square",      "cross",        "circle",
                                   "triangle", "select", "screen-left", "screen-right", "rear-left",
                                   "rear-right", "none", "usual"};

#define OFF_ON {"Off", "On"}
#define KEY_NAMES                                                                           \
    {"L button", "R button", "Square", "Cross", "Circle", "Triangle", "Select", "Screen left", \
     "Screen right", "Rear pad left", "Rear pad right", "None", "Usual"}
/* an action's two settings */
#define ACTION_KEY(action, view, name, flag)                                                 \
    {name, flag, keys, VITA_KEYS + 2, VITA_KEY_USUAL, &vita_keys[view][action], 0, KEY_NAMES}
#define ACTION(action, name, flag)                                                           \
    [SET_TPS_KEYS + action] = ACTION_KEY(action, 0, name, "--vita-tps-" flag "="),           \
    [SET_FPS_KEYS + action] = ACTION_KEY(action, 1, name, "--vita-fps-" flag "=")

/* the labels and the names fit the pause menu's columns (vita_pause.c: 171
 * and 103 pixels of the game's font, which has no apostrophe nor comma; 112
 * for a key's name) */
const VitaSetting vita_settings[SET_COUNT] = {
    [SET_VIEW] = {"View", "--vita-camera-view=", from0, 3, 0, &vita_camera_view, 0,
                  {"Original", "Near", "Far"}},
    [SET_FOLLOW] = {"Follow", "--vita-camera-follow=", from1, 5, 0, &vita_camera_follow, 1,
                    {"V1 Classic", "V2 No limit", "V3 Recentre", "V4 Smooth", "V5 Fluid"}},
    [SET_HEIGHT] = {"Camera height", "--vita-camera-height=", from0, 3, 0, &vita_camera_height, 0,
                    {"Head", "Smooth", "Steady"}},
    [SET_TWIN_STICK] = {"Twin-stick aim", "--vita-twin-stick-aim", NULL, 2, 0, &vita_twin_stick, 0,
                        OFF_ON},
    [SET_DOUBLE_TAP] = {"Double tap", "--vita-double-tap", NULL, 2, 0, &vita_double_tap, 0, OFF_ON},

    ACTION(VITA_FIRE, "Fire / grab", "fire"),
    ACTION(VITA_PUNCH, "Punch / action", "punch"),
    ACTION(VITA_CROUCH, "Crouch", "crouch"),
    ACTION(VITA_FIRST_PERSON, "First person", "first-person"),
    ACTION(VITA_QUICK_ITEM, "Quick item", "quick-item"),
    ACTION(VITA_QUICK_WEAPON, "Quick weapon", "quick-weapon"),
    ACTION(VITA_ITEM_WINDOW, "Item window", "item-window"),
    ACTION(VITA_WEAPON_WINDOW, "Weapon window", "weapon-window"),
    ACTION(VITA_CODEC, "Codec", "codec"),
    [SET_TPS_SPEED] = {"Stick speed", "--vita-camera-speed=", from1, 4, 1, &vita_camera_speed, 1,
                       {"Slow", "Normal", "Fast", "Very fast"}},
    [SET_FPS_SPEED] = {"Stick speed", "--vita-aim-speed=", from1, 5, 4, &vita_aim_speed, 1,
                       {"Slow", "Normal", "Fast", "Very fast", "Same as TPS"}},

    [SET_DEAD_ZONE] = {"Touch dead zone", "--vita-touch-deadzone=", from0, 4, 1,
                       &vita_touch_deadzone, 0, {"Off", "Small", "Medium", "Large"}},
    [SET_FAST_CODEC] = {"Fast Codec", "--vita-fast-codec", NULL, 2, 0, &vita_fast_codec, 0, OFF_ON},

    [SET_ASPECT] = {"Aspect ratio", "--widescreen", NULL, 2, 0, NULL, 0,
                    {"4:3 original", "16:9 native"}},
    [SET_SCALE] = {"Internal resolution", "--vita-scale", scales, 2, 0, NULL, 0, {"3x", "2x"}},
    [SET_GEOMETRY] = {"Subpixel geometry", "--geometry-precision", NULL, 2, 0, NULL, 0, OFF_ON},
    [SET_TEXTURES] = {"Perspective textures", "--texture-correction", NULL, 2, 0, NULL, 0, OFF_ON},
    [SET_THIN_FACES] = {"Thin faces", "--vita-geometry-thin-faces=", from0, 4, 2,
                        &vita_geometry_thin_faces, 0, {"Off", "Snake", "Snake + NPC", "All"}},
    [SET_GPU_THREAD] = {"Render thread", "--vita-no-gpu-thread", NULL, 2, 0, NULL, 0, {"On", "Off"}},

    [SET_MIXER] = {"Sound mixing", "--vita-audio-sync", NULL, 2, 0, NULL, 0,
                   {"On another core", "On the game's core"}},
    [SET_LATENCY] = {"Sound latency", "--vita-audio-short", NULL, 2, 0, NULL, 0,
                     {"Safe (81 ms)", "Short (46 ms)"}},
    [SET_AUTOSAVE] = {"Auto save", "--vita-autosave", NULL, 2, 0, &vita_autosave, 0, OFF_ON},
};

/* flags of earlier versions: read, no longer written. --vita-l2r2-rear had
 * the windows opened by the rear touchpad; double taps were on unless
 * --vita-no-double-tap. */
static const struct {
    const char* flag;
    int which, value;
} old_flags[] = {
    {"--vita-camera-tps", SET_VIEW, 1},
    {"--vita-camera-follow-manual", SET_FOLLOW, 0},
    {"--vita-geometry-thin-faces", SET_THIN_FACES, 3},
    {"--vita-l2r2-rear", SET_TPS_KEYS + VITA_ITEM_WINDOW, VITA_KEY_REAR_LEFT},
    {"--vita-l2r2-rear", SET_TPS_KEYS + VITA_WEAPON_WINDOW, VITA_KEY_REAR_RIGHT},
    {"--vita-no-double-tap", SET_DOUBLE_TAP, 0},
};

/* ===== the pages ===== */

#define KEY_ROWS(first)                                                                     \
    (first) + VITA_FIRE, (first) + VITA_PUNCH, (first) + VITA_CROUCH,                       \
        (first) + VITA_FIRST_PERSON, (first) + VITA_QUICK_ITEM, (first) + VITA_QUICK_WEAPON, \
        (first) + VITA_ITEM_WINDOW, (first) + VITA_WEAPON_WINDOW, (first) + VITA_CODEC

const VitaPage vita_pages[VITA_PAGES] = {
    [VITA_PAGE_ROOT] = {NULL, "Settings", -1,
                        {VITA_ROW_PAGE(VITA_PAGE_TPS_MODE), VITA_ROW_PAGE(VITA_PAGE_CONTROLS),
                         VITA_ROW_PAGE(VITA_PAGE_GRAPHICS), VITA_ROW_PAGE(VITA_PAGE_SOUND),
                         SET_AUTOSAVE},
                        5},
    [VITA_PAGE_TPS_MODE] = {"TPS mode", "TPS mode", VITA_PAGE_ROOT,
                            {SET_VIEW, SET_FOLLOW, SET_HEIGHT, SET_TWIN_STICK, SET_DOUBLE_TAP}, 5},
    [VITA_PAGE_CONTROLS] = {"Controls", "Controls", VITA_PAGE_ROOT,
                            {VITA_ROW_PAGE(VITA_PAGE_TPS), VITA_ROW_PAGE(VITA_PAGE_FPS),
                             SET_DEAD_ZONE, SET_FAST_CODEC},
                            4},
    [VITA_PAGE_TPS] = {"TPS view", "Controls - TPS view", VITA_PAGE_CONTROLS,
                       {KEY_ROWS(SET_TPS_KEYS), SET_TPS_SPEED}, VITA_ACTIONS + 1},
    [VITA_PAGE_FPS] = {"FPS view", "Controls - FPS view", VITA_PAGE_CONTROLS,
                       {KEY_ROWS(SET_FPS_KEYS), SET_FPS_SPEED}, VITA_ACTIONS + 1},
    [VITA_PAGE_GRAPHICS] = {"Graphics", "Graphics", VITA_PAGE_ROOT,
                            {SET_ASPECT, SET_SCALE, SET_GEOMETRY, SET_TEXTURES, SET_THIN_FACES,
                             SET_GPU_THREAD},
                            6},
    [VITA_PAGE_SOUND] = {"Sound", "Sound", VITA_PAGE_ROOT, {SET_MIXER, SET_LATENCY}, 2},
};

int Vita_PageRows(int page, unsigned hidden, int* rows) {
    int n = 0;
    for (int i = 0; i < vita_pages[page].count; ++i) {
        int row = vita_pages[page].rows[i];
        if (row < SET_COUNT || !(hidden & (1u << (row - SET_COUNT)))) {
            rows[n++] = row;
        }
    }
    return n;
}

int Vita_PageBeside(int page, unsigned hidden, int step) {
    int next = page;
    do {
        next = (next + step + VITA_PAGES) % VITA_PAGES;
    } while (vita_pages[next].parent != vita_pages[page].parent || (hidden & (1u << next)));
    return next;
}

/* ===== the values ===== */

void Vita_SettingsDefaults(int* values, int page) {
    for (int i = 0; i < vita_pages[page].count; ++i) {
        int row = vita_pages[page].rows[i];
        if (row >= SET_COUNT) {
            Vita_SettingsDefaults(values, row - SET_COUNT);
        } else {
            values[row] = vita_settings[row].def;
        }
    }
}

int Vita_SettingValue(int which) {
    const VitaSetting* s = &vita_settings[which];
    return s->live ? *s->live - s->base : own[which];
}

void Vita_SettingsLive(int* values) {
    /* the precise geometry as it was set up: refused when its programs could
     * not be loaded (vita_texture_correction.c) */
    int textures, precision;
    Vita_GeometryGet(&textures, &precision);
    own[SET_TEXTURES] = textures != 0;
    own[SET_GEOMETRY] = precision != 0;
    for (int i = 0; i < SET_COUNT; ++i) {
        int value = Vita_SettingValue(i);
        values[i] = value >= 0 && value < vita_settings[i].count ? value : vita_settings[i].def;
    }
}

void Vita_SettingsGive(const int* values) {
    for (int i = 0; i < SET_COUNT; ++i) {
        *(vita_settings[i].live ? vita_settings[i].live : &own[i]) = values[i] + vita_settings[i].base;
    }
}

void Vita_SettingsStart(void) {
    int values[SET_COUNT];
    Vita_SettingsRead(values);
    Vita_SettingsGive(values);
}

int Vita_SaveLiveSettings(void) {
    int values[SET_COUNT];
    Vita_SettingsLive(values);
    return Vita_SettingsWrite(values);
}

void Vita_SettingStep(int* values, int which, int step) {
    int count = vita_settings[which].count;
    values[which] = ((values[which] + step) % count + count) % count;
}

const char* Vita_SettingNeeds(const int* values, int which) {
    bool third_person = values[SET_VIEW] != 0;
    if (which == SET_FOLLOW || which == SET_HEIGHT || which == SET_TWIN_STICK ||
        which == SET_TPS_SPEED || which == SET_FPS_SPEED) {
        if (!third_person) {
            return "a TPS view";
        }
        return which == SET_FPS_SPEED && !values[SET_TWIN_STICK] ? "twin-stick aim" : NULL;
    }
    if (which == SET_THIN_FACES) {
        return values[SET_GEOMETRY] ? NULL : "subpixel geometry";
    }
    if (which == SET_DEAD_ZONE) {
        for (int i = SET_TPS_KEYS; i < SET_FPS_KEYS + VITA_ACTIONS; ++i) {
            int key = Vita_SettingKey(values, i);
            if (key == VITA_KEY_SCREEN_LEFT || key == VITA_KEY_SCREEN_RIGHT) {
                return NULL;
            }
        }
        return "a key on the screen";
    }
    return NULL;
}

/* ===== the keys ===== */

int Vita_IsKeySetting(int which) {
    return which >= SET_TPS_KEYS && which < SET_FPS_KEYS + VITA_ACTIONS;
}

static int ViewOf(int which) {
    return which >= SET_FPS_KEYS ? SET_FPS_KEYS : SET_TPS_KEYS;
}

/* the key an action has when none is chosen for it, if no other took it */
static int UsualKey(const int* values, int which) {
    static const int buttons[VITA_ACTIONS] = {
        [VITA_FIRE] = VITA_KEY_SQUARE,
        [VITA_PUNCH] = VITA_KEY_CIRCLE,
        [VITA_CROUCH] = VITA_KEY_CROSS,
        [VITA_FIRST_PERSON] = VITA_KEY_TRIANGLE,
        [VITA_QUICK_ITEM] = VITA_KEY_L,
        [VITA_QUICK_WEAPON] = VITA_KEY_R,
        [VITA_ITEM_WINDOW] = VITA_KEY_SCREEN_LEFT,
        [VITA_WEAPON_WINDOW] = VITA_KEY_SCREEN_RIGHT,
        [VITA_CODEC] = VITA_KEY_SELECT,
    };
    int key;
    if (ViewOf(which) == SET_FPS_KEYS) {
        return Vita_SettingKey(values, which - VITA_ACTIONS);
    }
    /* the game's own types: B exchanges Circle and Cross, C Circle and Square */
    key = buttons[which - SET_TPS_KEYS];
    if (vita_button_type == 1 && (key == VITA_KEY_CIRCLE || key == VITA_KEY_CROSS)) {
        key = key == VITA_KEY_CIRCLE ? VITA_KEY_CROSS : VITA_KEY_CIRCLE;
    } else if (vita_button_type == 2 && (key == VITA_KEY_CIRCLE || key == VITA_KEY_SQUARE)) {
        key = key == VITA_KEY_CIRCLE ? VITA_KEY_SQUARE : VITA_KEY_CIRCLE;
    }
    return key;
}

/* the other action of the same view for which a key was chosen, or -1 */
static int ChosenFor(const int* values, int which, int key) {
    for (int i = ViewOf(which); i < ViewOf(which) + VITA_ACTIONS; ++i) {
        if (i != which && values[i] == key && key < VITA_KEYS) {
            return i;
        }
    }
    return -1;
}

int Vita_SettingKey(const int* values, int which) {
    int key = values[which];
    if (key == VITA_KEY_USUAL) {
        key = UsualKey(values, which);
        key = ChosenFor(values, which, key) < 0 ? key : VITA_KEY_NONE;
    }
    return key;
}

int Vita_KeyHolder(const int* values, int which) {
    int key;
    if (values[which] != VITA_KEY_USUAL) {
        return -1;
    }
    key = UsualKey(values, which);
    return key == VITA_KEY_NONE ? Vita_KeyHolder(values, which - VITA_ACTIONS)
                                : ChosenFor(values, which, key);
}

void Vita_ChooseKey(int* values, int which, int key) {
    int other;
    while ((other = ChosenFor(values, which, key)) >= 0) {
        values[other] = VITA_KEY_USUAL;
    }
    values[which] = VITA_KEY_USUAL;
    if (Vita_SettingKey(values, which) != key) {
        values[which] = key;
    }
}

unsigned Vita_KeyActions(int view, int key) {
    int values[SET_COUNT];
    unsigned actions = 0;
    memcpy(values + SET_TPS_KEYS, vita_keys, sizeof(vita_keys));
    for (int i = 0; i < VITA_ACTIONS; ++i) {
        if (Vita_SettingKey(values, (view ? SET_FPS_KEYS : SET_TPS_KEYS) + i) == key) {
            actions |= 1u << i;
        }
    }
    return actions;
}

/* ===== args.txt ===== */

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

static const char* LineEnd(const char* line) {
    const char* end = strchr(line, '\n');
    return end ? end : line + strlen(line);
}

/* true for a flag of the settings, an earlier version's and one with a value
 * they do not take included; the value it gives is put in values (or NULL) */
static bool SettingsFlag(const char* token, size_t n, int* values) {
    bool found = false;
    for (int i = 0; i < SET_COUNT; ++i) {
        const VitaSetting* s = &vita_settings[i];
        size_t length = strlen(s->flag);
        if (!s->words ? !TokenIs(token, n, s->flag)
                      : n <= length || memcmp(token, s->flag, length) != 0) {
            continue;
        }
        for (int v = 0; values && s->words && v < s->count; ++v) {
            if (TokenIs(token + length, n - length, s->words[v])) {
                values[i] = v;
            }
        }
        if (values && !s->words) {
            values[i] = 1;
        }
        return true;
    }
    for (unsigned i = 0; i < sizeof(old_flags) / sizeof(old_flags[0]); ++i) {
        if (TokenIs(token, n, old_flags[i].flag)) {
            if (values) {
                values[old_flags[i].which] = old_flags[i].value;
            }
            found = true;
        }
    }
    return found;
}

/* each token of args.txt, whose value for a prefix is copied when there is
 * one to look for, or the settings' values */
static int ScanArgs(int* values, const char* prefix, char* value, size_t size) {
    char* text = ReadArgs();
    int found = 0;
    if (!text) {
        return 0;
    }
    for (const char* line = text; *line;) {
        const char* end = LineEnd(line);
        const char *p = line, *token, *comment = NULL;
        size_t n;
        while ((n = NextToken(&p, end, &token, &comment)) > 0) {
            if (values) {
                SettingsFlag(token, n, values);
            } else if (n > strlen(prefix) && memcmp(token, prefix, strlen(prefix)) == 0) {
                size_t length = n - strlen(prefix) < size - 1 ? n - strlen(prefix) : size - 1;
                memcpy(value, token + strlen(prefix), length);
                value[length] = 0;
                found = 1;
            }
        }
        line = *end ? end + 1 : end;
    }
    free(text);
    return found;
}

int Vita_ArgsValue(const char* prefix, char* value, unsigned int size) {
    return ScanArgs(NULL, prefix, value, size);
}

void Vita_SettingsRead(int* values) {
    Vita_SettingsDefaults(values, VITA_PAGE_ROOT);
    ScanArgs(values, NULL, NULL, 0);
}

/* writes what a line of the old args.txt holds besides the settings' flags:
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
        return; /* the settings' own header */
    }
    while ((n = NextToken(&p, end, &token, &comment)) > 0) {
        owned |= SettingsFlag(token, n, NULL) || TokenIs(token, n, "--resolution");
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
        } else if (TokenIs(token, n, "--resolution")) {
            value_next = true; /* it goes with the aspect ratio */
        } else if (!SettingsFlag(token, n, NULL)) {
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

/* Vita_SettingsWrite removes args.txt before it renames args.txt.new, which
 * it wrote and closed first: a write stopped between the two left the new
 * file complete, taken here at the start */
void Vita_SettingsRecover(void) {
    SceIoStat st;
    if (sceIoGetstat(ARGS_PATH, &st) < 0 && sceIoGetstat(ARGS_PATH ".new", &st) >= 0 &&
        sceIoRename(ARGS_PATH ".new", ARGS_PATH) >= 0) {
        printf("[settings] " ARGS_PATH " taken back from its new copy\n");
    }
}

int Vita_SettingsWrite(const int* values) {
    char* text = ReadArgs();
    FILE* f = fopen(ARGS_PATH ".new", "wb");
    if (!f) {
        free(text);
        return 0;
    }
    fputs(MENU_HEADER " (LiveArea, Options); other lines are kept\n", f);
    fputs(values[SET_ASPECT] ? "--widescreen --resolution 960x544\n" : "--resolution 960x720\n", f);
    for (int i = 0; i < SET_COUNT; ++i) {
        const VitaSetting* s = &vita_settings[i];
        if (i != SET_ASPECT && values[i] != s->def) {
            fprintf(f, "%s%s\n", s->flag, s->words ? s->words[values[i]] : "");
        }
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
        return 0;
    }
    sceIoRemove(ARGS_PATH);
    if (sceIoRename(ARGS_PATH ".new", ARGS_PATH) < 0) {
        return 0;
    }
    printf("[settings] written to " ARGS_PATH "\n");
    return 1;
}
