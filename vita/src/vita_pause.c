/* Settings and actions under the game's pause screen (Start): the view, the
 * third-person follow, the camera speed, the double taps, the touch dead
 * zone and where L2/R2 are, then a quick save, a quick load and back to the
 * title screen. Drawn below "PAUSE" and the area's name with the game's own
 * font: menu/menuman.c calls Vita_PauseFrame on every frame, before the pause
 * screen adds its dimming, so the text is drawn over it.
 *
 * The D-pad or the left stick chooses and changes, Cross or Circle changes a
 * setting or runs an action; the quick load and the title screen, which lose
 * the game in progress, want a second press. The settings take effect at
 * once and are written to args.txt when the pause ends (vita_menu.c). The
 * quick save is a memory card save of the game's own, which replaces the
 * save in use, and the quick load loads that one (vita_card.c): a load
 * resumes at the last area entry, as from a Codec save. */

#include <psp2/ctrl.h>
#include <stdio.h>
#include "vita_port.h"

extern int vita_camera_view, vita_camera_follow, vita_camera_speed, vita_double_tap;
extern int vita_touch_deadzone, vita_l2r2_rear;
int Vita_SaveLiveSettings(void); /* vita_menu.c */
void Vita_ReturnToTitle(void);   /* game/gamed.c */
void MENU_Locate(int xpos, int ypos, int flags); /* menu/menuman.c */
void MENU_Color(int r, int g, int b);
int MENU_Printf(const char* fmt, ...);

typedef struct {
    const char* label;
    int* value; /* NULL: an action */
    int base, count;
    const char* names[5];
} Row;

enum { ROW_QUICK_SAVE = 6, ROW_QUICK_LOAD, ROW_TITLE, ROW_COUNT };

static Row rows[ROW_COUNT] = {
    {"VIEW", &vita_camera_view, 0, 3, {"ORIGINAL", "NEAR", "FAR"}},
    {"FOLLOW", &vita_camera_follow, 1, 5, {"V1 CLASSIC", "V2 NO LIMIT", "V3 RECENTRE", "V4 SMOOTH", "V5 FLUID"}},
    {"CAMERA SPEED", &vita_camera_speed, 1, 4, {"SLOW", "NORMAL", "FAST", "VERY FAST"}},
    {"DOUBLE TAP", &vita_double_tap, 0, 2, {"OFF", "ON"}},
    {"TOUCH DEAD ZONE", &vita_touch_deadzone, 0, 4, {"OFF", "SMALL", "MEDIUM", "LARGE"}},
    {"L2 R2", &vita_l2r2_rear, 0, 2, {"FRONT SCREEN", "REAR PAD"}},
    {"QUICK SAVE", NULL, 0, 0, {NULL}},
    {"QUICK LOAD", NULL, 0, 0, {NULL}},
    {"MAIN MENU", NULL, 0, 0, {NULL}},
};

/* the screen: "PAUSE" is at y 80 and the area's name centred on y 112
 * (menu/jimaku.c), in a 320x224 frame */
#define TOP 124
#define LINE 9
#define ACTIONS_GAP 4
#define LABEL_X 56
#define VALUE_X 196
#define STATUS_FRAMES 90

enum { KEY_UP = 1, KEY_DOWN = 2, KEY_LEFT = 4, KEY_RIGHT = 8, KEY_OK = 16 };

static int was_paused, changed, selected, armed = -1, held;
static const char* status; /* shown instead of an action's empty value */
static int status_row, status_frames;

/* the keys the menu reads: the D-pad or the left stick (the game's margin,
 * libgv/pad.c ANALOG_MARGIN), Cross or Circle */
static int Keys(void) {
    SceCtrlData pad;
    int keys = 0;
    if (sceCtrlPeekBufferPositive(0, &pad, 1) < 1) {
        return 0;
    }
    if ((pad.buttons & SCE_CTRL_UP) || pad.ly < 128 - 64) {
        keys |= KEY_UP;
    } else if ((pad.buttons & SCE_CTRL_DOWN) || pad.ly > 128 + 64) {
        keys |= KEY_DOWN;
    }
    if ((pad.buttons & SCE_CTRL_LEFT) || pad.lx < 128 - 64) {
        keys |= KEY_LEFT;
    } else if ((pad.buttons & SCE_CTRL_RIGHT) || pad.lx > 128 + 64) {
        keys |= KEY_RIGHT;
    }
    if (pad.buttons & (SCE_CTRL_CROSS | SCE_CTRL_CIRCLE)) {
        keys |= KEY_OK;
    }
    return keys;
}

static void Status(int row, const char* text) {
    status = text;
    status_row = row;
    status_frames = STATUS_FRAMES;
}

static void Run(int row) {
    int result;
    if ((row == ROW_QUICK_LOAD || row == ROW_TITLE) && armed != row) {
        armed = row; /* a second press does it */
        Status(row, "PRESS AGAIN");
        return;
    }
    armed = -1;
    switch (row) {
    case ROW_QUICK_SAVE:
        result = Vita_CardQuickSave();
        Status(row, result == VITA_CARD_DONE       ? "SAVED"
                    : result == VITA_CARD_NOT_HERE ? "NOT HERE"
                    : result == VITA_CARD_FULL     ? "CARD FULL"
                                                   : "CARD ERROR");
        break;
    case ROW_QUICK_LOAD:
        result = Vita_CardQuickLoad();
        Status(row, result == VITA_CARD_DONE         ? "LOADING"
                    : result == VITA_CARD_NONE       ? "NO SAVE"
                    : result == VITA_CARD_OTHER_GAME ? "OTHER GAME"
                                                     : "CARD ERROR");
        break;
    default:
        Vita_ReturnToTitle();
        break;
    }
}

static void Draw(void) {
    for (int i = 0; i < ROW_COUNT; ++i) {
        const Row* r = &rows[i];
        int y = TOP + i * LINE + (i >= ROW_QUICK_SAVE ? ACTIONS_GAP : 0);
        int on = i == selected;
        const char* value = NULL;
        MENU_Locate(LABEL_X, y, 0x10);
        if (i == armed) {
            MENU_Color(240, 120, 100);
        } else if (on) {
            MENU_Color(220, 220, 220);
        } else {
            MENU_Color(130, 130, 130);
        }
        MENU_Printf("%s", r->label);
        if (r->value) {
            int index = *r->value - r->base;
            value = index >= 0 && index < r->count ? r->names[index] : "?";
        } else if (status && status_row == i) {
            value = status;
        }
        if (value) {
            MENU_Locate(VALUE_X, y, 0x10);
            if (on) {
                MENU_Color(130, 230, 170);
            } else {
                MENU_Color(80, 150, 110);
            }
            MENU_Printf("%s", value);
        }
    }
}

void Vita_PauseFrame(int paused) {
    int keys, pressed;
    if (!paused) {
        if (was_paused && changed) {
            if (!Vita_SaveLiveSettings()) {
                printf("[pause] could not write the settings to args.txt\n");
            }
        }
        was_paused = changed = 0;
        return;
    }
    keys = Keys();
    if (!was_paused) {
        was_paused = 1;
        armed = -1;
        status = NULL;
        held = keys; /* nothing counts until released */
    }
    pressed = keys & ~held;
    held = keys;
    if (pressed & (KEY_UP | KEY_DOWN)) {
        selected = (selected + (pressed & KEY_UP ? ROW_COUNT - 1 : 1)) % ROW_COUNT;
        armed = -1;
    }
    if (pressed & (KEY_LEFT | KEY_RIGHT | KEY_OK)) {
        Row* r = &rows[selected];
        if (r->value) {
            int index = *r->value - r->base, step = pressed & KEY_LEFT ? -1 : 1;
            index = ((index + step) % r->count + r->count) % r->count;
            *r->value = index + r->base;
            changed = 1;
        } else if (pressed & KEY_OK) {
            Run(selected);
        }
    }
    if (status_frames > 0 && --status_frames == 0) {
        status = NULL;
    }
    Draw();
}
