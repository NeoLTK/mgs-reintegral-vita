/* The port's settings (vita_settings.c): their names, their values, the pages
 * that show them and their flags in args.txt, the same for the LiveArea's
 * options menu (vita_menu.c) and for the pause menu (vita_pause.c). By
 * default the game plays as the original one does: what the port adds to it
 * is a setting the player turns on.
 *
 * Both menus work on an array of SET_COUNT values, each one an index into
 * its setting's names. */
#ifndef VITA_SETTINGS_H
#define VITA_SETTINGS_H

/* the game's actions whose key the player chooses, in each view: a button of
 * the PS1's pad each */
enum {
    VITA_FIRE,          /* Square */
    VITA_PUNCH,         /* Circle */
    VITA_CROUCH,        /* Cross */
    VITA_FIRST_PERSON,  /* Triangle */
    VITA_QUICK_ITEM,    /* L1 */
    VITA_QUICK_WEAPON,  /* R1 */
    VITA_ITEM_WINDOW,   /* L2 */
    VITA_WEAPON_WINDOW, /* R2 */
    VITA_CODEC,         /* Select */
    VITA_ACTIONS
};

/* the keys they can have */
enum {
    VITA_KEY_L, VITA_KEY_R, VITA_KEY_SQUARE, VITA_KEY_CROSS, VITA_KEY_CIRCLE, VITA_KEY_TRIANGLE,
    VITA_KEY_SELECT,
    VITA_KEY_SCREEN_LEFT, VITA_KEY_SCREEN_RIGHT, /* the front screen's outer quarters */
    VITA_KEY_REAR_LEFT, VITA_KEY_REAR_RIGHT,     /* the rear touchpad's halves */
    VITA_KEYS,
    VITA_KEY_NONE = VITA_KEYS,
    VITA_KEY_USUAL /* none chosen: the action's own button, as above and, for L2 and R2, the
                      front screen's sides; in first person the key it has in the other views */
};

enum {
    /* the third-person mode */
    SET_VIEW, SET_FOLLOW, SET_HEIGHT, SET_TWIN_STICK, SET_DOUBLE_TAP,
    /* the actions' keys (SET_TPS_KEYS + VITA_FIRE...) seen from outside, then in
     * first person */
    SET_TPS_KEYS, SET_FPS_KEYS = SET_TPS_KEYS + VITA_ACTIONS,
    /* the stick's speed in each */
    SET_TPS_SPEED = SET_FPS_KEYS + VITA_ACTIONS, SET_FPS_SPEED,
    /* both views' */
    SET_DEAD_ZONE, SET_FAST_CODEC,
    /* graphics */
    SET_ASPECT, SET_SCALE, SET_GEOMETRY, SET_TEXTURES, SET_THIN_FACES, SET_GPU_THREAD,
    /* sound */
    SET_MIXER, SET_LATENCY,
    SET_AUTOSAVE,
    SET_COUNT
};

#define VITA_SETTING_NAMES (VITA_KEYS + 2)

typedef struct {
    const char* label;
    const char* flag;         /* in args.txt: the start of "--vita-x=word", or "--vita-x"
                                 alone, which is the second value (words NULL) */
    const char* const* words; /* its values there */
    int count, def;
    int* live;                /* the variable the game reads, NULL without one */
    int base;                 /* that variable's value for the first name */
    const char* names[VITA_SETTING_NAMES];
} VitaSetting;

extern const VitaSetting vita_settings[SET_COUNT];

/* ===== the pages ===== */

enum {
    VITA_PAGE_ROOT, VITA_PAGE_TPS_MODE, VITA_PAGE_CONTROLS, VITA_PAGE_TPS, VITA_PAGE_FPS,
    VITA_PAGE_GRAPHICS, VITA_PAGE_SOUND, VITA_PAGES
};

#define VITA_PAGE_ROWS 10
#define VITA_ROW_PAGE(page) (SET_COUNT + (page)) /* a row that opens a page */

typedef struct {
    const char* label; /* the row that opens it */
    const char* title;
    int parent;
    int rows[VITA_PAGE_ROWS]; /* settings, or VITA_ROW_PAGE */
    int count;
} VitaPage;

extern const VitaPage vita_pages[VITA_PAGES];

/* hidden: the pages left out, a bit each (1 << VITA_PAGE_SOUND) */
int Vita_PageRows(int page, unsigned hidden, int* rows); /* their count */
int Vita_PageBeside(int page, unsigned hidden, int step); /* under the same page */

/* ===== the values ===== */

void Vita_SettingsDefaults(int* values, int page); /* that page's settings and its sub-pages' */
void Vita_SettingsRead(int* values);               /* args.txt's, the defaults for the others */
int Vita_SettingsWrite(const int* values); /* args.txt rewritten, its other lines kept; 1 if so */
void Vita_SettingsRecover(void);           /* at the start: a write that stopped, completed */
void Vita_SettingsStart(void);             /* args.txt's values, given to the game */
void Vita_SettingsLive(int* values);       /* the values the game has now */
void Vita_SettingsGive(const int* values); /* given to the game, for those it reads as it runs */
int Vita_SettingValue(int which);          /* one of them, as the game has it */
int Vita_SaveLiveSettings(void);           /* written to args.txt; 1 if so */
int Vita_ArgsValue(const char* prefix, char* value, unsigned int size); /* args.txt's "prefix..." */

/* another value for a setting, step further round its names; those whose
 * value is a key are given one by Vita_ChooseKey */
void Vita_SettingStep(int* values, int which, int step);

/* what a setting needs to have an effect, when it has none now; NULL else */
const char* Vita_SettingNeeds(const int* values, int which);

/* ===== the keys ===== */

int Vita_IsKeySetting(int which);

/* The key an action's setting gives it: the one the player chose, or else its
 * usual one (VITA_KEY_USUAL). A key does one thing in a view: chosen for an
 * action, it is no longer another's usual one, which has none (VITA_KEY_NONE)
 * until that key is free again. */
int Vita_SettingKey(const int* values, int which);

/* Gives a key to an action. The action of the same view for which that key
 * had been chosen goes back to its usual one; no other choice changes. */
void Vita_ChooseKey(int* values, int which, int key);

/* for an action whose usual key was chosen for another: that other one's
 * setting; -1 for the others */
int Vita_KeyHolder(const int* values, int which);

/* what a key does in the running game, seen from outside (0) or in first
 * person (1): a bit for each action (1 << VITA_FIRE) */
unsigned Vita_KeyActions(int view, int key);

/* The key the player presses, for the menus that ask for one (vita_input.c):
 * Vita_AskKey, then Vita_AskedKey on each frame, -1 until there is one and
 * VITA_KEY_NONE when the D-pad or Start gives up. A button counts as it is
 * pressed, a side of the front screen as the finger leaves it, a side of the
 * rear touchpad, where fingers rest, with two taps. */
void Vita_AskKey(void);
int Vita_AskedKey(void);

/* ===== what the game and the port read ===== */

extern int vita_camera_view;    /* 0 the game's cameras, 1 third person, 2 farther (game/camera.c) */
extern int vita_camera_follow;  /* 1..5: classic, no limit, recentre, smooth, fluid */
extern int vita_camera_height;  /* 0 the head, 1 smooth, 2 steady */
extern int vita_camera_speed;   /* 1..4: 60, 100, 150, 200 % */
extern int vita_aim_speed;      /* the same for the aim, 5: the camera's speed */
extern int vita_twin_stick;     /* aiming in third person: the right stick aims, the left one
                                   moves Snake */
extern int vita_double_tap;     /* double taps on the front screen change the view */
extern int vita_touch_deadzone; /* 0..3: the screen's edges that hold nothing (vita_input.c) */
extern int vita_fast_codec;     /* Triangle held runs through a Codec call (menu/radio.c) */
extern int vita_keys[2][VITA_ACTIONS]; /* the actions' keys: seen from outside, first person */
extern int vita_button_type;    /* the one of the game's OPTION screen: 0 A, 1 B, 2 C (libgv/pad.c) */

#endif
