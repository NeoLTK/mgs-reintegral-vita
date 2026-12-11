/* Vita input that SDL's "PSVita Controller" gamepad cannot express.
 *
 * SDL maps the Vita's own buttons and sticks (L and R are the shoulders, so
 * L1/R1). Metal Gear Solid also needs L2 and R2: held, they open the item and
 * weapon windows, browsed with the D-pad (right or down for the next one,
 * left or up for the previous one; menu/weapon.c stru_8009E544). The handheld
 * has no such buttons:
 *
 *  - front screen (default): a touch that starts in the left quarter of the
 *    screen holds L2, one that starts in the right quarter holds R2 (not one
 *    that starts on the very edge: see dead_bands); the
 *    centre does nothing. The thumb holding the trigger cannot reach the
 *    D-pad, so sliding it browses the window: every 60 pixels to the right is
 *    a press of right (next), to the left a press of left (previous).
 *  - rear panel (--vita-l2r2-rear, options menu): left half L2, right half R2.
 *
 * While L2 is held that way, the right stick browses the item window as the
 * D-pad does (the left thumb holds L2); with R2 the left stick already does
 * (the game reads it as the D-pad, libgv/pad.c AnalogStat). The third-person
 * camera leaves the right stick alone meanwhile.
 *
 * Double taps in the centre of the front screen: on its left half they cycle
 * the views (the game's cameras, third person near, far), on its right half
 * the third-person follow modes (game/camera.c; an option turns them off).
 *
 * PSY-Z merges these bits into port 0 through the PSYZ_PLATFORM_PAD_HOOK hook
 * of sdl3_common.h. */

#include <psp2/ctrl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/touch.h>
#include <psyz.h>
#include <libetc.h>

int vita_l2r2_rear;      /* --vita-l2r2-rear */
static unsigned touch_triggers; /* PADL2, PADR2: held by a touch at the last read */

/* the panels report x in 0..1919 and y in 0..1087 (front: twice the
 * 960x544 screen) */
#define PANEL_W 1920
#define PANEL_H 1088
/* a touch that starts this close to the left, right or bottom edge of the
 * front screen holds nothing: a thumb on a stick brushes them (panel units,
 * --vita-touch-deadzone=0..3: none, 3.5, 6.5, 10 mm) */
extern int vita_touch_deadzone; /* vita_main.c */
static const int dead_bands[4] = {0, 64, 112, 176};
#define ZONE_W 480     /* a quarter of the screen */
#define STEP 120       /* 60 screen pixels of slide for one item */
#define PULSE_US 60000 /* a press of right or left, then as long released */
#define MAX_STEPS 8
#define MAX_FINGERS 8

typedef struct {
    int id;
    unsigned button; /* PADL2, PADR2 or 0 (a touch in the centre) */
    int anchor;      /* x of the last step */
} Finger;

static int started_front, started_back;
static Finger fingers[MAX_FINGERS];
static int finger_count;
static int pending;           /* steps not pressed yet: > 0 right, < 0 left */
static unsigned pulse;        /* the direction pressed now, or 0 */
static SceInt64 pulse_change; /* when the press or the release began */

static unsigned RearButtons(void) {
    SceTouchData touch;
    unsigned pressed = 0;
    if (!started_back) {
        sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
        started_back = 1;
    }
    if (sceTouchPeek(SCE_TOUCH_PORT_BACK, &touch, 1) < 1) {
        return 0;
    }
    for (unsigned i = 0; i < touch.reportNum; ++i) {
        pressed |= touch.report[i].x < PANEL_W / 2 ? PADL2 : PADR2;
    }
    return pressed;
}

static unsigned FrontButtons(void) {
    SceTouchData touch;
    Finger kept[MAX_FINGERS];
    int kept_count = 0, steps = 0;
    unsigned pressed = 0;
    SceInt64 now;
    if (!started_front) {
        sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
        started_front = 1;
    }
    if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &touch, 1) < 1) {
        touch.reportNum = 0;
    }
    /* the fingers down now, each known by its id from the touch that began it */
    for (unsigned i = 0; i < touch.reportNum && kept_count < MAX_FINGERS; ++i) {
        const SceTouchReport* report = &touch.report[i];
        Finger* f = &kept[kept_count++];
        int x = report->x, known = 0;
        for (int j = 0; j < finger_count; ++j) {
            if (fingers[j].id == report->id) {
                *f = fingers[j];
                known = 1;
                break;
            }
        }
        if (!known) {
            int band = dead_bands[vita_touch_deadzone < 0 ? 0 : vita_touch_deadzone > 3 ? 3
                                                                       : vita_touch_deadzone];
            f->id = report->id;
            f->button = x < ZONE_W ? PADL2 : x >= PANEL_W - ZONE_W ? PADR2 : 0;
            if (x < band || x >= PANEL_W - band || report->y >= PANEL_H - band) {
                f->button = 0; /* the edge: a thumb on a stick */
            }
            f->anchor = x;
        }
        if (!f->button) {
            continue;
        }
        pressed |= f->button;
        while (x - f->anchor >= STEP) {
            f->anchor += STEP;
            ++steps;
        }
        while (f->anchor - x >= STEP) {
            f->anchor -= STEP;
            --steps;
        }
    }
    for (int i = 0; i < kept_count; ++i) {
        fingers[i] = kept[i];
    }
    finger_count = kept_count;

    /* the steps as presses of right or left, each long enough to be seen
     * by the game (30 or 60 pad reads per second) and released in between */
    now = sceKernelGetProcessTimeWide();
    if (!pressed) {
        pending = 0; /* the window closed with the trigger: nothing more */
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
    return pressed | pulse;
}

/* the right stick, for the experimental third-person camera (game/camera.c):
 * -128..127 each way (right, down), 0 inside the dead zone. Read from the
 * controller itself: SDL has set the analog sampling mode. */
#define STICK_DEAD 26

void Vita_RightStick(int* x, int* y) {
    SceCtrlData pad;
    int dx, dy;
    *x = *y = 0;
    if (touch_triggers) {
        return; /* it browses the item window (Psyz_PlatformPadButtons) */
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

/* double taps in the centre of the front screen (between the trigger
 * zones): its left half cycles the views, its right half the follow modes
 * (game/camera.c; with the game's own cameras both cycle the views). A tap
 * is a touch lifted within 0.3 s without sliding; the second one begins
 * within 0.45 s of the first one's end, in the same half. */
#define TAP_US 300000
#define TAP_SLIDE 60 /* panel units: 30 screen pixels */
#define DOUBLE_TAP_US 450000

int vita_view_toggle;       /* double taps on the left of the centre, not taken yet */
int vita_follow_toggle;     /* the same on the right */
extern int vita_double_tap; /* vita_main.c: the option */
static int tap_id = -1;     /* the touch being watched, or -1 */
static int tap_x, tap_y, tap_slid, tap_half, last_half;
static SceInt64 tap_start, tap_last;
static int seen_ids[MAX_FINGERS], seen_count;

static void CentreDoubleTaps(void) {
    SceTouchData touch;
    SceInt64 now = sceKernelGetProcessTimeWide();
    int ids[MAX_FINGERS], count = 0, still_down = 0;
    if (!started_front) {
        sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
        started_front = 1;
    }
    if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &touch, 1) < 1) {
        touch.reportNum = 0;
    }
    for (unsigned i = 0; i < touch.reportNum && count < MAX_FINGERS; ++i) {
        const SceTouchReport* report = &touch.report[i];
        int known = 0;
        ids[count++] = report->id;
        if (report->id == tap_id) {
            int dx = report->x - tap_x, dy = report->y - tap_y;
            still_down = 1;
            tap_slid |= dx * dx + dy * dy > TAP_SLIDE * TAP_SLIDE;
            continue;
        }
        for (int j = 0; j < seen_count; ++j) {
            known |= seen_ids[j] == report->id;
        }
        /* a new touch in the centre */
        if (!known && tap_id < 0 && report->x >= ZONE_W && report->x < PANEL_W - ZONE_W) {
            tap_id = report->id;
            tap_x = report->x;
            tap_y = report->y;
            tap_slid = 0;
            tap_half = report->x >= PANEL_W / 2;
            tap_start = now;
            still_down = 1;
        }
    }
    if (tap_id >= 0 && !still_down) {
        if (!tap_slid && now - tap_start <= TAP_US) {
            if (tap_last && tap_start - tap_last <= DOUBLE_TAP_US && tap_half == last_half) {
                ++*(tap_half ? &vita_follow_toggle : &vita_view_toggle);
                tap_last = 0;
            } else {
                tap_last = now;
                last_half = tap_half;
            }
        } else {
            tap_last = 0;
        }
        tap_id = -1;
    }
    for (int i = 0; i < count; ++i) {
        seen_ids[i] = ids[i];
    }
    seen_count = count;
}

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

unsigned int Psyz_PlatformPadButtons(int port) {
    unsigned buttons;
    if (port != 0) {
        return 0;
    }
    buttons = vita_l2r2_rear ? RearButtons() : FrontButtons();
    touch_triggers = buttons & (PADL2 | PADR2);
    if (buttons & PADL2) {
        buttons |= RightStickAsDpad();
    }
    if (vita_double_tap) {
        CentreDoubleTaps();
    }
    return buttons;
}

int Psyz_PlatformPadPresent(int port) { return port == 0; }
