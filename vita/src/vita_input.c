/* Vita input that SDL's "PSVita Controller" gamepad cannot express.
 *
 * SDL maps the Vita's own buttons and sticks (L and R are the shoulders, so
 * L1 and R1). Metal Gear Solid also needs L2 and R2: held, they open the item
 * and weapon windows, browsed with the D-pad (right or down for the next one,
 * left or up for the previous one; menu/weapon.c stru_8009E544). The handheld
 * has no such buttons: they are the front screen's left and right quarters,
 * held by a touch that starts there (not by one that starts on the very edge:
 * see dead_bands).
 *
 * The game has the pad twice:
 *  - as it is, for its menus (title, Codec, saves...), where L and R are
 *    always L1 and R1, and the screen's sides L2 and R2
 *    (Psyz_PlatformPadButtons);
 *  - through the keys that the player gives to its actions, for all that is
 *    played (Vita_KeyButtons, which libgv/pad.c reads at the same time): the
 *    buttons and the screen's sides above, and the two halves of the rear
 *    touchpad, can each fire, crouch, open a window... (vita_settings.c).
 *    They have one set of keys while Snake is seen from outside, by the
 *    game's cameras or the third-person one, and one in first person, the
 *    same unless chosen otherwise. A key that is held keeps what it did when
 *    it was pressed: R, taking the Stinger in hand, does not fire it because
 *    the view has changed meanwhile.
 *
 * The thumb that opens a window on the front screen cannot reach the D-pad,
 * so sliding it browses: every 60 pixels to the right is a press of right
 * (next), to the left a press of left (previous). While a touch holds a
 * window open, the right stick browses it too, as the D-pad does (the left
 * thumb may be the one on the screen), and neither turns the camera nor aims;
 * the left stick already does (the game reads it as the D-pad, libgv/pad.c
 * AnalogStat).
 *
 * The right stick turns the third-person camera. With the twin-stick aim, it
 * also aims when the game goes to first person from that camera, while the
 * left stick moves Snake (Vita_AimStick, Vita_WalkStick; game/camera.c,
 * Vita_TpsAiming).
 *
 * Double taps in the centre of the front screen, when that setting is on: on
 * its left half they cycle the views (the game's cameras, third person near,
 * far), on its right half the third-person follow modes (game/camera.c).
 *
 * PSY-Z gives port 0's buttons to Psyz_PlatformPadButtons through the
 * PSYZ_PLATFORM_PAD_HOOK hook of sdl3_common.h. */

#include <math.h>
#include <psp2/ctrl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/touch.h>
#include <psyz.h>
#include <libetc.h>
#include "vita_settings.h"

int Vita_FirstPersonView(void); /* game/camera.c */

#define WINDOWS (PADL2 | PADR2) /* held, they open the item and weapon windows */
static unsigned touch_windows;  /* those held by a touch at the last read */

/* the buttons of the game's actions, whatever their keys */
static const unsigned action_buttons[VITA_ACTIONS] = {
    [VITA_FIRE] = PADRleft,        [VITA_PUNCH] = PADRright,   [VITA_CROUCH] = PADRdown,
    [VITA_FIRST_PERSON] = PADRup,  [VITA_QUICK_ITEM] = PADL1,  [VITA_QUICK_WEAPON] = PADR1,
    [VITA_ITEM_WINDOW] = PADL2,    [VITA_WEAPON_WINDOW] = PADR2, [VITA_CODEC] = PADselect};

/* the buttons the keys are for the game's menus; the rear touchpad's, none */
static const unsigned key_buttons[VITA_KEYS] = {
    [VITA_KEY_L] = PADL1,           [VITA_KEY_R] = PADR1,
    [VITA_KEY_SQUARE] = PADRleft,   [VITA_KEY_CROSS] = PADRdown,
    [VITA_KEY_CIRCLE] = PADRright,  [VITA_KEY_TRIANGLE] = PADRup,
    [VITA_KEY_SELECT] = PADselect,  [VITA_KEY_SCREEN_LEFT] = PADL2,
    [VITA_KEY_SCREEN_RIGHT] = PADR2};

#define KEY(key) (1u << (key))
static unsigned keys_down;               /* at the last read, a bit each */
static unsigned key_actions[VITA_KEYS];  /* the buttons each one has held since its press */
static unsigned play_buttons;            /* the pad for what is played */

/* the buttons the keys down hold, those just pressed by the view shown now */
static unsigned KeyActions(unsigned down) {
    int first_person = Vita_FirstPersonView() != 0;
    unsigned buttons = 0;
    for (int key = 0; key < VITA_KEYS; ++key) {
        if (!(down & KEY(key))) {
            key_actions[key] = 0;
            continue;
        }
        if (!(keys_down & KEY(key))) {
            unsigned actions = Vita_KeyActions(first_person, key);
            for (int i = 0; i < VITA_ACTIONS; ++i) {
                key_actions[key] |= actions & (1u << i) ? action_buttons[i] : 0;
            }
        }
        buttons |= key_actions[key];
    }
    keys_down = down;
    return buttons;
}

/* the pad for what is played, where mts_PadRead has it (the second port is
 * the high half, when the Vita's pad is plugged there) */
unsigned int Vita_KeyButtons(void) {
    return Psyz_PadsHostPort(0) ? play_buttons << 16 : play_buttons;
}

/* the panels report x in 0..1919 and y in 0..1087 (front: twice the
 * 960x544 screen) */
#define PANEL_W 1920
#define PANEL_H 1088
/* a touch that starts this close to the left, right or bottom edge of the
 * front screen holds nothing: a thumb on a stick brushes them (panel units,
 * --vita-touch-deadzone=0..3: none, 3.5, 6.5, 10 mm) */
static const int dead_bands[4] = {0, 64, 112, 176};
#define ZONE_W 480     /* a quarter of the screen */
#define STEP 120       /* 60 screen pixels of slide for one item */
#define PULSE_US 60000 /* a press of right or left, then as long released */
#define MAX_STEPS 8
#define MAX_FINGERS 8

enum { FRONT, REAR, PANELS };
static const int panel_ports[PANELS] = {SCE_TOUCH_PORT_FRONT, SCE_TOUCH_PORT_BACK};

typedef struct {
    int id;
    int key;       /* the zone where the touch began, or -1 */
    int x, anchor; /* now, and at the last step */
} Finger;

static int started[PANELS];
static Finger fingers[PANELS][MAX_FINGERS];
static int finger_count[PANELS];
static int pending;           /* steps not pressed yet: > 0 right, < 0 left */
static unsigned pulse;        /* the direction pressed now, or 0 */
static SceInt64 pulse_change; /* when the press or the release began */

static void ReadPanel(int panel, SceTouchData* touch) {
    if (!started[panel]) {
        sceTouchSetSamplingState(panel_ports[panel], SCE_TOUCH_SAMPLING_STATE_START);
        started[panel] = 1;
    }
    if (sceTouchPeek(panel_ports[panel], touch, 1) < 1) {
        touch->reportNum = 0;
    }
}

/* the zone of a touch that starts there */
#define NO_ZONE (-1)
#define CENTRE VITA_KEYS /* the front screen between its outer quarters, the edge included */

static int TouchZone(int panel, int x, int y) {
    int band = dead_bands[vita_touch_deadzone < 0   ? 0
                          : vita_touch_deadzone > 3 ? 3
                                                    : vita_touch_deadzone];
    if (panel == REAR) {
        return x < PANEL_W / 2 ? VITA_KEY_REAR_LEFT : VITA_KEY_REAR_RIGHT;
    }
    if (x >= ZONE_W && x < PANEL_W - ZONE_W) {
        return CENTRE;
    }
    if (x < band || x >= PANEL_W - band || y >= PANEL_H - band) {
        return NO_ZONE; /* the edge: a thumb on a stick */
    }
    return x < ZONE_W ? VITA_KEY_SCREEN_LEFT : VITA_KEY_SCREEN_RIGHT;
}

/* the rear touchpad has an action, in either view */
static int RearUsed(void) {
    for (int view = 0; view < 2; ++view) {
        for (int action = 0; action < VITA_ACTIONS; ++action) {
            if (vita_keys[view][action] == VITA_KEY_REAR_LEFT ||
                vita_keys[view][action] == VITA_KEY_REAR_RIGHT) {
                return 1;
            }
        }
    }
    return 0;
}

/* the keys a panel's fingers hold, each finger known by its id from the touch
 * that began it */
static unsigned PanelKeys(int panel) {
    SceTouchData touch;
    Finger kept[MAX_FINGERS];
    int kept_count = 0;
    unsigned down = 0;
    ReadPanel(panel, &touch);
    for (unsigned i = 0; i < touch.reportNum && kept_count < MAX_FINGERS; ++i) {
        const SceTouchReport* report = &touch.report[i];
        Finger* f = &kept[kept_count++];
        int known = 0;
        for (int j = 0; j < finger_count[panel] && !known; ++j) {
            if (fingers[panel][j].id == report->id) {
                *f = fingers[panel][j];
                known = 1;
            }
        }
        if (!known) {
            f->id = report->id;
            f->key = TouchZone(panel, report->x, report->y);
            f->anchor = report->x;
        }
        f->x = report->x;
        if (f->key != NO_ZONE && f->key != CENTRE) {
            down |= KEY(f->key);
        }
    }
    for (int i = 0; i < kept_count; ++i) {
        fingers[panel][i] = kept[i];
    }
    finger_count[panel] = kept_count;
    return down;
}

/* the slides of the thumbs that hold a window open on the front screen, as
 * presses of right or left, each long enough to be seen by the game (30 or 60
 * pad reads per second) and released in between */
static unsigned SlidePresses(void) {
    SceInt64 now = sceKernelGetProcessTimeWide();
    int steps = 0, window = 0;
    for (int i = 0; i < finger_count[FRONT]; ++i) {
        Finger* f = &fingers[FRONT][i];
        if (f->key == NO_ZONE || f->key == CENTRE || !(key_actions[f->key] & WINDOWS)) {
            continue;
        }
        window = 1;
        while (f->x - f->anchor >= STEP) {
            f->anchor += STEP;
            ++steps;
        }
        while (f->anchor - f->x >= STEP) {
            f->anchor -= STEP;
            --steps;
        }
    }
    if (!window) {
        pending = 0; /* the window closed with the touch: nothing more */
        pulse = 0;
        return 0;
    }
    pending += steps;
    pending = pending > MAX_STEPS ? MAX_STEPS : pending < -MAX_STEPS ? -MAX_STEPS : pending;
    if (pulse) {
        if (now - pulse_change >= PULSE_US) {
            pulse = 0;
            pulse_change = now;
        }
    } else if (pending && now - pulse_change >= PULSE_US) {
        pulse = pending > 0 ? PADLright : PADLleft;
        pending += pending > 0 ? -1 : 1;
        pulse_change = now;
    }
    return pulse;
}

/* the right stick, for the experimental third-person camera (game/camera.c):
 * -128..127 each way (right, down), 0 inside the dead zone. Read from the
 * controller itself: SDL has set the analog sampling mode. */
#define STICK_DEAD 26

void Vita_RightStick(int* x, int* y) {
    SceCtrlData pad;
    int dx, dy;
    *x = *y = 0;
    if (touch_windows) {
        return; /* it browses a window (Psyz_PlatformPadButtons) */
    }
    if (sceCtrlPeekBufferPositive(0, &pad, 1) < 1) {
        return;
    }
    dx = (int)pad.rx - 128;
    dy = (int)pad.ry - 128;
    *x = dx > STICK_DEAD || dx < -STICK_DEAD ? dx : 0;
    *y = dy > STICK_DEAD || dy < -STICK_DEAD ? dy : 0;
}

/* what moves Snake, the same way: the D-pad if it is pressed, else the left
 * stick (the camera keeps a move's frame while it lasts, game/camera.c) */
void Vita_LeftInput(int* x, int* y) {
    SceCtrlData pad;
    int dx, dy;
    *x = *y = 0;
    if (sceCtrlPeekBufferPositive(0, &pad, 1) < 1) {
        return;
    }
    if (pad.buttons & (SCE_CTRL_LEFT | SCE_CTRL_RIGHT | SCE_CTRL_UP | SCE_CTRL_DOWN)) {
        *x = pad.buttons & SCE_CTRL_LEFT ? -127 : pad.buttons & SCE_CTRL_RIGHT ? 127 : 0;
        *y = pad.buttons & SCE_CTRL_UP ? -127 : pad.buttons & SCE_CTRL_DOWN ? 127 : 0;
        return;
    }
    dx = (int)pad.lx - 128;
    dy = (int)pad.ly - 128;
    if (dx * dx + dy * dy > STICK_DEAD * STICK_DEAD) {
        *x = dx;
        *y = dy;
    }
}

/* Aiming in the third-person mode (game/camera.c, Vita_TpsAiming). A stick's
 * tilt past a round dead zone, 1 at full tilt whatever its direction. */
#define STICK_FULL 115

static float StickTilt(int right, float* x, float* y) {
    SceCtrlData pad;
    float dx, dy, r, tilt;
    *x = *y = 0.0f;
    if (sceCtrlPeekBufferPositive(0, &pad, 1) < 1) {
        return 0.0f;
    }
    dx = (float)(right ? pad.rx : pad.lx) - 128.0f;
    dy = (float)(right ? pad.ry : pad.ly) - 128.0f;
    r = sqrtf(dx * dx + dy * dy);
    if (r <= STICK_DEAD) {
        return 0.0f;
    }
    tilt = (r - STICK_DEAD) / (STICK_FULL - STICK_DEAD);
    tilt = tilt > 1.0f ? 1.0f : tilt;
    *x = dx / r * tilt;
    *y = dy / r * tilt;
    return tilt;
}

/* the right stick where the game reads the left one (libgv/pad.c): its aims
 * take a direction from 64 off the centre and turn in proportion to the rest,
 * over which the stick's travel is spread here, finer near the centre */
static unsigned char AimAxis(float tilt) {
    int steps = (int)((tilt < 0.0f ? -tilt : tilt) * 64.0f + 0.5f);
    return (unsigned char)(steps == 0 ? 128 : tilt < 0.0f ? 64 - steps
                                            : 192 + (steps > 63 ? 63 : steps));
}

void Vita_AimStick(unsigned char* x, unsigned char* y) {
    float fx = 0.0f, fy = 0.0f, fine = 0.0f;
    if (!touch_windows) { /* else it browses a window */
        fine = sqrtf(StickTilt(1, &fx, &fy));
    }
    *x = AimAxis(fx * fine);
    *y = AimAxis(fy * fine);
}

/* the left stick alone, which moves Snake meanwhile: -1..1 each way (the
 * D-pad aims, by the game's own steps) */
void Vita_WalkStick(float* x, float* y) {
    StickTilt(0, x, y);
}

/* ===== taps ===== */

/* A tap is a touch lifted within 0.3 s without sliding. Of two, the second
 * one begins within 0.45 s of the first one's end, in the same half of the
 * panel. */
#define TAP_US 300000
#define TAP_SLIDE 60 /* panel units: 30 screen pixels */
#define DOUBLE_TAP_US 450000

typedef struct {
    int started;    /* the fingers down before it was are not new touches */
    int watching;   /* a touch begun in the zone, one at a time: */
    int id, x, y, slid;
    SceInt64 start;
    SceInt64 last; /* when a first tap ended, or 0 */
    int last_half;
    int seen[MAX_FINGERS], seen_count;
} Taps;

/* 1 when a touch begun in that zone is lifted; t has where and when it began,
 * and whether it slid */
static int TouchLifted(Taps* t, int panel, int zone) {
    SceTouchData touch;
    int ids[MAX_FINGERS], count = 0, still_down = 0, lifted;
    ReadPanel(panel, &touch);
    for (unsigned i = 0; i < touch.reportNum && count < MAX_FINGERS; ++i) {
        const SceTouchReport* report = &touch.report[i];
        int known = !t->started;
        ids[count++] = report->id;
        if (t->watching && report->id == t->id) {
            int dx = report->x - t->x, dy = report->y - t->y;
            still_down = 1;
            t->slid |= dx * dx + dy * dy > TAP_SLIDE * TAP_SLIDE;
            continue;
        }
        for (int j = 0; j < t->seen_count; ++j) {
            known |= t->seen[j] == report->id;
        }
        if (!known && !t->watching && TouchZone(panel, report->x, report->y) == zone) {
            t->watching = 1;
            t->id = report->id;
            t->x = report->x;
            t->y = report->y;
            t->slid = 0;
            t->start = sceKernelGetProcessTimeWide();
            still_down = 1;
        }
    }
    lifted = t->watching && !still_down;
    t->watching = still_down;
    t->started = 1;
    for (int i = 0; i < count; ++i) {
        t->seen[i] = ids[i];
    }
    t->seen_count = count;
    return lifted;
}

/* 1 as the second of two taps ends */
static int DoubleTapped(Taps* t, int panel, int zone) {
    SceInt64 now = sceKernelGetProcessTimeWide();
    int half, second;
    if (t->watching && now - t->start > TAP_US) {
        t->watching = 0; /* a finger at rest, not waited for */
        t->last = 0;
    }
    if (!TouchLifted(t, panel, zone)) {
        return 0;
    }
    if (t->slid) {
        t->last = 0;
        return 0;
    }
    half = t->x >= PANEL_W / 2;
    second = t->last && t->start - t->last <= DOUBLE_TAP_US && half == t->last_half;
    t->last = second ? 0 : now;
    t->last_half = half;
    return second;
}

/* double taps in the centre of the front screen: its left half cycles the
 * views, its right half the follow modes (game/camera.c; with the game's own
 * cameras both cycle the views) */
int vita_view_toggle;   /* double taps on the left of the centre, not taken yet */
int vita_follow_toggle; /* the same on the right */

static void CentreDoubleTaps(void) {
    static Taps centre;
    if (DoubleTapped(&centre, FRONT, CENTRE)) {
        ++*(centre.last_half ? &vita_follow_toggle : &vita_view_toggle);
    }
}

/* ===== the key a menu asks for (vita_settings.h) ===== */

#define GIVE_UP (SCE_CTRL_UP | SCE_CTRL_DOWN | SCE_CTRL_LEFT | SCE_CTRL_RIGHT | SCE_CTRL_START)

static unsigned asked_down; /* the buttons down at the last frame */
static Taps asked[VITA_KEYS];

void Vita_AskKey(void) {
    asked_down = ~0u; /* those held now are not its answer */
    for (int key = VITA_KEY_SCREEN_LEFT; key < VITA_KEYS; ++key) {
        asked[key] = (Taps){0};
    }
}

int Vita_AskedKey(void) {
    static const unsigned buttons[] = {
        [VITA_KEY_L] = SCE_CTRL_LTRIGGER,       [VITA_KEY_R] = SCE_CTRL_RTRIGGER,
        [VITA_KEY_SQUARE] = SCE_CTRL_SQUARE,    [VITA_KEY_CROSS] = SCE_CTRL_CROSS,
        [VITA_KEY_CIRCLE] = SCE_CTRL_CIRCLE,    [VITA_KEY_TRIANGLE] = SCE_CTRL_TRIANGLE,
        [VITA_KEY_SELECT] = SCE_CTRL_SELECT};
    SceCtrlData pad;
    unsigned pressed = 0;
    int answer = -1;
    if (sceCtrlPeekBufferPositive(0, &pad, 1) >= 1) {
        pressed = pad.buttons & ~asked_down;
        asked_down = pad.buttons;
    }
    for (int key = VITA_KEY_SCREEN_LEFT; key < VITA_KEYS; ++key) {
        Taps* t = &asked[key];
        int rear = key == VITA_KEY_REAR_LEFT || key == VITA_KEY_REAR_RIGHT;
        if (rear ? DoubleTapped(t, REAR, key) : TouchLifted(t, FRONT, key) && !t->slid) {
            answer = key;
        }
    }
    for (int key = 0; key < VITA_KEY_SCREEN_LEFT; ++key) {
        if (pressed & buttons[key]) {
            answer = key;
        }
    }
    return pressed & GIVE_UP ? VITA_KEY_NONE : answer;
}

/* ===== the pad ===== */

/* the right stick as the D-pad, with the game's own margin for the left one
 * (libgv/pad.c ANALOG_MARGIN): held, one step, as the D-pad held */
#define DPAD_MARGIN 64

static unsigned RightStickAsDpad(void) {
    SceCtrlData pad;
    unsigned bits = 0;
    if (sceCtrlPeekBufferPositive(0, &pad, 1) < 1) {
        return 0;
    }
    if (pad.rx < 128 - DPAD_MARGIN) {
        bits |= PADLleft;
    } else if (pad.rx > 128 + DPAD_MARGIN) {
        bits |= PADLright;
    }
    if (pad.ry < 128 - DPAD_MARGIN) {
        bits |= PADLup;
    } else if (pad.ry > 128 + DPAD_MARGIN) {
        bits |= PADLdown;
    }
    return bits;
}

unsigned int Psyz_PlatformPadButtons(int port, unsigned int pressed) {
    unsigned touched, down, buttons = 0, held, browse;
    if (port != 0) {
        return pressed;
    }
    if (vita_double_tap) {
        CentreDoubleTaps();
    }
    touched = PanelKeys(FRONT) | (RearUsed() ? PanelKeys(REAR) : 0);
    down = touched;
    for (int key = 0; key < VITA_KEYS; ++key) {
        if (pressed & key_buttons[key]) {
            down |= KEY(key);
        }
        if (down & KEY(key)) {
            pressed &= ~key_buttons[key];
            buttons |= key_buttons[key];
        }
    }
    held = KeyActions(down);
    touch_windows = 0;
    for (int key = VITA_KEY_SCREEN_LEFT; key < VITA_KEYS; ++key) {
        touch_windows |= touched & KEY(key) ? key_actions[key] & WINDOWS : 0;
    }
    browse = SlidePresses();
    if (touch_windows) {
        browse |= RightStickAsDpad();
    }
    play_buttons = pressed | held | browse; /* pressed: the D-pad, Start */
    return pressed | buttons | browse;
}

int Psyz_PlatformPadPresent(int port) { return port == 0; }
