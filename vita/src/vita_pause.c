/* The Vita's page of the game's pause screen (Start): SETTINGS, a quick save,
 * a quick load and back to the title screen. Drawn below "PAUSE" and the
 * area's name with the game's own font: menu/menuman.c calls Vita_PauseFrame
 * on every frame, before the pause screen adds its dimming, so the text is
 * drawn over it.
 *
 * The D-pad or the left stick chooses, Cross or Circle runs an action; the
 * quick load and the title screen, which lose the game in progress, want a
 * second press. The quick save is a memory card save of the game's own,
 * which replaces the save in use, and the quick load loads that one
 * (vita_card.c): a load resumes at the last area entry, as from a Codec save.
 *
 * SETTINGS (Right, Cross or Circle) opens the settings that change in game,
 * on two pages. The camera and the controls: the view, the third-person
 * follow, the camera speed and height, the double taps, the touch dead zone
 * and where L2/R2 are. The picture and the save: RE:INTEGRAL's precise
 * geometry (subpixel geometry and perspective-correct textures, set up again
 * at once by vita_texture_correction.c, and where its thin faces are drawn)
 * and the automatic save. Up and Down go round a page, L1 or R1 shows the
 * other one; Left, Right, Cross or Circle change the setting selected,
 * Triangle comes back. They take effect at once and are written to args.txt
 * when the pause ends (vita_menu.c), as the LiveArea's options menu writes
 * them.
 *
 * While the game reads the second controller port (Psycho Mantis), the first
 * page ends with CONTROLLER PORT, which moves the controls to port 2 and back:
 * the PS1's controller plugged into the other port, which RE:INTEGRAL does
 * with F2 or L3+R3. It is not written to args.txt, and the controls return
 * to port 1 by themselves once the game stops reading port 2.
 *
 * Right on the quick save or the quick load (a triangle marks them, as it
 * marks SETTINGS) opens a page listing the game's saves on a card, the one in
 * use marked: on the save page the automatic save's setting, a new save, or a
 * save to save over; on the load page the save to load. Cross or Circle does
 * it, with a second press for what loses something (saving over a save,
 * loading); Square erases a save (a second press too), L1 or R1 shows the
 * other card, Left or Triangle comes back. The automatic save
 * (vita_autosave.c) is marked AUTO, listed first, and only its own saves
 * write over it.
 *
 * The automatic save's question (Vita_AskOpen) is drawn here too: when it
 * holds progress no other save has, before what would replace it with less.
 * In the pause screen, in place of the page: before loading another save
 * with the feature on, before turning it on while the game in progress is
 * behind. Out of it, in a box over the game's own menus: the title screen's
 * NEW GAME (onoda/open/open.c), its list's load (menu/datasave.c), which
 * wait for the answer. There the game's keys answer (Circle, Cross
 * cancels), here the pause menu's (Cross or Circle, Triangle cancels). A
 * notice (Vita_Notice) says why the Codec cannot save over the automatic
 * save. Without the disc a disc-change screen asks for, or with an image of
 * it that cannot be used, a message says what to copy where: over the
 * original screen, which waits for a drive the Vita cannot open
 * (src/mgs_disc.c), and on the title screen when Continue's save needs Disc
 * 2 (vita_main.c). Every frame out of the pause screen also runs the
 * automatic save (Vita_AutosaveFrame). */

#include <psp2/ctrl.h>
#include <psp2/kernel/processmgr.h>
#include <psyz/input.h>
#include <stdio.h>
#include <string.h>
#include "mgs_disc.h"
#include "mgs_texture_correction.h"
#include "vita_port.h"

extern int vita_camera_view, vita_camera_follow, vita_camera_speed, vita_camera_height;
extern int vita_double_tap, vita_touch_deadzone, vita_l2r2_rear;
int Vita_SaveLiveSettings(void); /* vita_menu.c */
void Vita_ReturnToTitle(void);   /* game/gamed.c */
void MENU_Locate(int xpos, int ypos, int flags); /* menu/menuman.c */
void MENU_Color(int r, int g, int b);
int MENU_Printf(const char* fmt, ...);
void MENU_Triangle(int x0, int y0, int x1, int y1, int x2, int y2, int r, int g, int b);
void MENU_Box(int x, int y, int w, int h, int r, int g, int b);
void GM_SeSet2(int pan, int vol, int se_id); /* game/sound.c */
extern int GM_PlayerStatus;                   /* game/gamed.c */
#define PLAYER_SECOND_AVAILABLE 0x10000000    /* game/g_define.h */
#define SE_MENU_CURSOR 31 /* sound/g_sound.h */
#define SE_MENU_SELECT 32
#define SE_MENU_EXIT 33

typedef struct {
    const char* label;
    int* value; /* NULL: an action */
    int base, count;
    const char* names[5];
} Row;

/* the main page: the settings' page, then the actions */
enum { MAIN_SETTINGS, MAIN_QUICK_SAVE, MAIN_QUICK_LOAD, MAIN_TITLE, MAIN_COUNT };
static const char* const main_labels[MAIN_COUNT] = {"SETTINGS", "QUICK SAVE", "QUICK LOAD",
                                                    "MAIN MENU"};

/* the settings; the precise geometry as set up (vita_texture_correction.c),
 * the controller's port as it is (see SET_PORT) */
enum { SET_GEOMETRY = 7, SET_TEXTURES, SET_THIN_FACES, SET_AUTOSAVE, SET_PORT, SET_COUNT };
static int geometry_on, textures_on, port_two;

static Row settings[SET_COUNT] = {
    {"VIEW", &vita_camera_view, 0, 3, {"ORIGINAL", "NEAR", "FAR"}},
    {"FOLLOW", &vita_camera_follow, 1, 5, {"V1 CLASSIC", "V2 NO LIMIT", "V3 RECENTRE", "V4 SMOOTH", "V5 FLUID"}},
    {"CAMERA SPEED", &vita_camera_speed, 1, 4, {"SLOW", "NORMAL", "FAST", "VERY FAST"}},
    {"CAMERA HEIGHT", &vita_camera_height, 0, 3, {"HEAD", "SMOOTH", "STEADY"}},
    {"DOUBLE TAP", &vita_double_tap, 0, 2, {"OFF", "ON"}},
    {"TOUCH DEAD ZONE", &vita_touch_deadzone, 0, 4, {"OFF", "SMALL", "MEDIUM", "LARGE"}},
    {"L2 R2", &vita_l2r2_rear, 0, 2, {"FRONT SCREEN", "REAR PAD"}},
    {"SUBPIXEL GEOMETRY", &geometry_on, 0, 2, {"OFF", "ON"}},
    {"PERSPECTIVE TEXTURES", &textures_on, 0, 2, {"OFF", "ON"}},
    {"THIN FACES", &vita_geometry_thin_faces, 0, 4, {"OFF", "SNAKE", "SNAKE + NPC", "ALL"}},
    {"AUTO SAVE", &vita_autosave, 0, 2, {"OFF", "ON"}},
    {"CONTROLLER PORT", &port_two, 0, 2, {"1", "2"}},
};

/* the settings' pages: the camera and the controls, then the picture and the
 * save; the controller's port only while the game reads port 2 */
#define SET_PAGES 2
#define SET_PAGE_ROWS 8
static const int set_page_rows[SET_PAGES][SET_PAGE_ROWS] = {
    {0, 1, 2, 3, 4, 5, 6, SET_PORT},
    {SET_GEOMETRY, SET_TEXTURES, SET_THIN_FACES, SET_AUTOSAVE},
};
static const int set_page_count[SET_PAGES] = {8, 4};
static const char* const set_page_titles[SET_PAGES] = {"CAMERA AND CONTROLS", "PICTURE AND SAVE"};

static int SecondPortOpen(void) { return (GM_PlayerStatus & PLAYER_SECOND_AVAILABLE) != 0; }

/* the rows a settings' page shows now, as indices into settings; their count */
static int SettingRows(int which, int* rows) {
    int n = 0;
    for (int i = 0; i < set_page_count[which]; ++i) {
        int row = set_page_rows[which][i];
        if (row != SET_PORT || SecondPortOpen()) {
            rows[n++] = row;
        }
    }
    return n;
}

/* the screen: "PAUSE" is at y 80 and the area's name centred on y 112
 * (menu/jimaku.c), in a 320x224 frame; the font's letters are 6 high */
#define TOP 124
#define LINE 9
#define ACTIONS_GAP 4
#define LABEL_X 56
#define VALUE_X 196
#define MARK_X 300 /* the triangle of the rows that open a page */
#define STATUS_FRAMES 90
/* the settings' pages, laid out as the save pages (a title, then rows 9
 * apart): the longest label, PERSPECTIVE TEXTURES (171 pixels), ends 13
 * pixels before the values, the longest of which, FRONT SCREEN (103), ends 7
 * pixels inside the frame */
#define SET_LABEL_X 26
#define SET_VALUE_X 210
/* the pages */
#define PAGE_X 44          /* a save's place */
#define PAGE_TIME_X 212    /* its play time, or what was done */
#define PAGE_LEVEL_X 258   /* its difficulty */
#define PAGE_LIST_Y (TOP + 12)
#define PAGE_ROWS 8
#define PAGE_PLACE_W 160   /* the widest place shown, in pixels */
#define HINT_Y 214
#define REPEAT_DELAY 400000 /* us: Up or Down held repeats after this... */
#define REPEAT_EVERY 90000  /* ...at this pace */
/* the automatic save's colours */
#define AUTO_R 230
#define AUTO_G 180
#define AUTO_B 90

/* the automatic save's question: its columns, and where it stands out of
 * the pause screen (over the game's menus, in a box) */
#define ASK_X 26
#define ASK_PLACE_X 112
#define ASK_TIME_X 230
#define ASK_LEVEL_X 274
#define ASK_GAME_TOP 66
#define ASK_BOX_X 14
#define ASK_BOX_W (320 - 2 * ASK_BOX_X)
#define ASK_BOX_H 108
#define NOTICE_FRAMES 75

/* KEY_OK: Cross or Circle (KEY_CROSS, KEY_CIRCLE) */
enum {
    KEY_UP = 1, KEY_DOWN = 2, KEY_LEFT = 4, KEY_RIGHT = 8, KEY_OK = 16,
    KEY_SQUARE = 32, KEY_BACK = 64, KEY_CARD = 128, KEY_CROSS = 256, KEY_CIRCLE = 512,
};

/* the game's pad bits (libgv/libgv.h) */
enum {
    PAD_UP = 0x1000, PAD_DOWN = 0x4000, PAD_CIRCLE = 0x0020, PAD_CROSS = 0x0040,
    PAD_TRIANGLE = 0x0010,
};

static int was_paused, changed, selected, armed = -1, held;
static const char* status; /* shown instead of an action's empty value */
static int status_row, status_frames;
static SceUInt64 repeat_at;

/* the pages: which, the card shown and its saves */
enum { PAGE_MAIN, PAGE_SAVE, PAGE_LOAD, PAGE_SETTINGS };
static int page = PAGE_MAIN, card;
static int setting, set_page; /* the setting selected (in settings), its page */
static VitaCardSave saves[VITA_CARD_SAVES];
static int save_count, free_blocks; /* save_count < 0: the card failed */
static int cursor, scroll;          /* the page's selection, its first row shown */
static int armed_entry = -1, armed_erase; /* the entry waiting for a second press */

/* the pause menu's own use of the question: what its answer goes on with */
enum { PROMPT_NONE, PROMPT_LOAD, PROMPT_QUICK_LOAD, PROMPT_TURN_ON };
static int prompt, prompt_port;
static char prompt_name[24];

/* the question (Vita_AskOpen), and the notice */
static int ask_open, ask_kind, ask_choice, ask_result = -1, ask_in_pause;
static VitaCardSave ask_auto, ask_other;
static const char *notice_title, *notice_text;
static int notice_frames;

/* the keys the menu reads: the D-pad or the left stick (the game's margin,
 * libgv/pad.c ANALOG_MARGIN), Cross or Circle, Square, Triangle, L1 or R1 */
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
    if (pad.buttons & SCE_CTRL_CROSS) {
        keys |= KEY_OK | KEY_CROSS;
    }
    if (pad.buttons & SCE_CTRL_CIRCLE) {
        keys |= KEY_OK | KEY_CIRCLE;
    }
    if (pad.buttons & SCE_CTRL_SQUARE) {
        keys |= KEY_SQUARE;
    }
    if (pad.buttons & SCE_CTRL_TRIANGLE) {
        keys |= KEY_BACK;
    }
    if (pad.buttons & (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_L1 | SCE_CTRL_R1)) {
        keys |= KEY_CARD;
    }
    return keys;
}

/* the game's presses of a frame (GV_PAD press) as the menu's keys */
static int GameKeys(unsigned int press) {
    return (press & PAD_UP ? KEY_UP : 0) | (press & PAD_DOWN ? KEY_DOWN : 0) |
           (press & PAD_CIRCLE ? KEY_OK | KEY_CIRCLE : 0) |
           (press & PAD_CROSS ? KEY_OK | KEY_CROSS : 0) | (press & PAD_TRIANGLE ? KEY_BACK : 0);
}

static void Status(int row, const char* text) {
    status = text;
    status_row = row;
    status_frames = STATUS_FRAMES;
}

static const char* SaveResult(int result) {
    return result == VITA_CARD_DONE       ? "SAVED"
           : result == VITA_CARD_NOT_HERE ? "NOT HERE"
           : result == VITA_CARD_FULL     ? "CARD FULL"
                                          : "CARD ERROR";
}

static const char* LoadResult(int result) {
    return result == VITA_CARD_DONE         ? "LOADING"
           : result == VITA_CARD_NONE       ? "NO SAVE"
           : result == VITA_CARD_OTHER_GAME ? "OTHER GAME"
                                            : "CARD ERROR";
}

static void Print(int x, int y, int r, int g, int b, const char* text) {
    MENU_Locate(x, y, 0x10);
    MENU_Color(r, g, b);
    MENU_Printf("%s", text);
}

/* the width of a character in the game's large menu font (menu/radio.c
 * _menu_number_draw_string2, menu_string_format_8009E714) */
static int CharWidth(char c) {
    if (c == ' ') {
        return 4;
    }
    if (c == 'i' || c == 'I') {
        return 5;
    }
    if (c == '.' || c == ':' || c == '!') {
        return 2;
    }
    return 9;
}

/* as much of a text as fits in max pixels */
static void FitText(char* out, size_t size, const char* text, int max) {
    size_t n = 0;
    int width = 0;
    while (text[n] && n + 1 < size && width + CharWidth(text[n]) <= max) {
        width += CharWidth(text[n]);
        out[n] = text[n];
        ++n;
    }
    while (n > 0 && out[n - 1] == ' ') {
        --n;
    }
    out[n] = 0;
}

static int TextWidth(const char* text) {
    int width = 0;
    while (*text) {
        width += CharWidth(*text++);
    }
    return width;
}

/* an opaque box with a thin frame, added after the text it holds (so drawn
 * under it: the menu's primitives draw in the reverse order of their adding) */
static void Box(int x, int y, int w, int h) {
    MENU_Box(x, y, w, 1, 120, 90, 45);
    MENU_Box(x, y + h - 1, w, 1, 120, 90, 45);
    MENU_Box(x, y, 1, h, 120, 90, 45);
    MENU_Box(x + w - 1, y, 1, h, 120, 90, 45);
    MENU_Box(x, y, w, h, 0, 0, 0);
}

/* ===== the automatic save's question ===== */

void Vita_AskOpen(int kind, const VitaCardSave* autosave, const VitaCardSave* other, int in_pause) {
    ask_open = 1;
    ask_kind = kind;
    ask_choice = 0;
    ask_result = -1;
    ask_in_pause = in_pause;
    ask_auto = *autosave;
    if (other) {
        ask_other = *other;
    } else {
        memset(&ask_other, 0, sizeof(ask_other));
    }
    notice_frames = 0;
}

int Vita_AskResult(void) {
    return ask_open ? -1 : ask_result;
}

void Vita_AskClose(void) {
    if (ask_open) {
        ask_open = 0;
        ask_result = VITA_AUTOSAVE_CANCEL;
    }
}

void Vita_Notice(const char* title, const char* text) {
    notice_title = title;
    notice_text = text;
    notice_frames = NOTICE_FRAMES;
}

/* ===== a disc missing or unreadable ===== */

#define DISC_TOP 22 /* above the logo of the disc-change and title screens */
#define DISC_NOTICE_FRAMES 450 /* game frames (30 a second): 15 s */
static int disc_notice_armed, disc_notice_frames;

void Vita_NoticeDiscTwo(void) {
    disc_notice_armed = 1; /* before the game starts: shown on its first frames */
}

static void DrawDisc(const char* title, const char* const lines[3]) {
    int w = TextWidth(title), y = DISC_TOP, i;
    Print(160 - w / 2, y, AUTO_R, AUTO_G, AUTO_B, title);
    for (i = 0; i < 3; ++i) {
        int line = TextWidth(lines[i]);
        Print(160 - line / 2, y + 16 + 12 * i, 200, 200, 200, lines[i]);
        if (line > w) {
            w = line;
        }
    }
    w += 28;
    Box(160 - w / 2, y - 10, w, 64);
}

/* at a disc-change screen for as long as it waits (the player closes the
 * game from the LiveArea); on the title screen for a while or until a key */
static void DiscFrame(unsigned int game_press) {
    static const char* const resume[3] = {"COPY DISC2.CUE AND DISC2.BIN", "TO UX0:DATA/MGS",
                                          "AND CHOOSE CONTINUE AGAIN"};
    static char title[32], files[40];
    const char* lines[3];
    int disc = 0, problem = MgsDiscProblem(&disc);
    if (problem) {
        int missing = problem == MGS_DISC_MISSING;
        snprintf(title, sizeof(title), missing ? "DISC %d NOT FOUND" : "DISC %d COULD NOT BE READ", disc);
        snprintf(files, sizeof(files), "%s DISC%d.CUE AND DISC%d.BIN", missing ? "COPY" : "CHECK", disc, disc);
        lines[0] = files;
        lines[1] = missing ? "TO UX0:DATA/MGS" : "IN UX0:DATA/MGS";
        lines[2] = "AND START THE GAME AGAIN";
        DrawDisc(title, lines);
        return;
    }
    if (disc_notice_armed) {
        disc_notice_armed = 0;
        disc_notice_frames = DISC_NOTICE_FRAMES;
    }
    if (disc_notice_frames > 0) {
        if (GameKeys(game_press)) {
            disc_notice_frames = 0;
            return;
        }
        --disc_notice_frames;
        DrawDisc("THE LAST SAVE NEEDS DISC 2", resume);
    }
}

static void AskDone(int answer) {
    static const char* const names[] = {"go on", "go on with automatic saves off", "cancel"};
    ask_open = 0;
    ask_result = answer;
    printf("[ask] %s\n", names[answer]);
    if (!ask_in_pause) {
        GM_SeSet2(0, 63, answer == VITA_AUTOSAVE_CANCEL ? SE_MENU_EXIT : SE_MENU_SELECT);
    }
}

static void AskInput(int pressed) {
    int ok = ask_in_pause ? KEY_OK : KEY_CIRCLE;
    int cancel = ask_in_pause ? KEY_BACK : KEY_CROSS | KEY_BACK;
    if (pressed & (KEY_UP | KEY_DOWN)) {
        ask_choice = (ask_choice + (pressed & KEY_UP ? 2 : 1)) % 3;
        if (!ask_in_pause) {
            GM_SeSet2(0, 63, SE_MENU_CURSOR);
        }
    }
    if (pressed & ok) {
        AskDone(ask_choice);
    } else if (pressed & cancel) {
        AskDone(VITA_AUTOSAVE_CANCEL);
    }
}

/* "AUTO SAVE  Cell  01:19  NM" */
static void AskSave(int y, const char* label, const VitaCardSave* save, int r, int g, int b) {
    char place[32];
    Print(ASK_X, y, r, g, b, label);
    FitText(place, sizeof(place), save->place, ASK_TIME_X - ASK_PLACE_X - 6);
    Print(ASK_PLACE_X, y, r, g, b, place);
    Print(ASK_TIME_X, y, r, g, b, save->time);
    Print(ASK_LEVEL_X, y, r, g, b, save->level);
}

static void DrawAsk(void) {
    static const char* const answers[2][3] = {
        {"CONTINUE - REPLACE IT LATER", "CONTINUE - AUTO SAVE OFF", "CANCEL"},
        {"TURN IT ON - REPLACE IT LATER", "KEEP AUTO SAVE OFF", "CANCEL"},
    };
    int top = ask_in_pause ? TOP : ASK_GAME_TOP, turn_on = ask_kind == VITA_ASK_TURN_ON;
    Print(ASK_X, top, AUTO_R, AUTO_G, AUTO_B, "YOUR AUTO SAVE IS FURTHER ALONG");
    AskSave(top + 14, "AUTO SAVE", &ask_auto, AUTO_R, AUTO_G, AUTO_B);
    AskSave(top + 24,
            ask_kind == VITA_ASK_NEW_GAME ? "NEW GAME"
            : ask_kind == VITA_ASK_LOAD   ? "THIS SAVE"
                                          : "THIS GAME",
            &ask_other, 200, 200, 200);
    Print(ASK_X, top + 38, 150, 150, 150, "THE NEXT AREA WILL REPLACE IT");
    for (int i = 0; i < 3; ++i) {
        int y = top + 52 + i * (LINE + 1), on = i == ask_choice;
        Print(ASK_X + 12, y, on ? 230 : 130, on ? 230 : 130, on ? 230 : 130, answers[turn_on][i]);
        if (on) {
            MENU_Triangle(ASK_X, y, ASK_X, y + 6, ASK_X + 4, y + 3, 230, 230, 230);
        }
    }
    Print(ASK_X, top + 86, 110, 110, 110, ask_in_pause ? "TRIANGLE CANCEL" : "* CANCEL");
    if (!ask_in_pause) {
        Box(ASK_BOX_X, top - 10, ASK_BOX_W, ASK_BOX_H);
    }
}

/* the Codec's refusal to save over the automatic save (menu/datasave.c) */
static void DrawNotice(void) {
    int w1 = TextWidth(notice_title), w2 = TextWidth(notice_text);
    int w = (w1 > w2 ? w1 : w2) + 28, y = 112;
    Print(160 - w1 / 2, y, AUTO_R, AUTO_G, AUTO_B, notice_title);
    Print(160 - w2 / 2, y + 12, 200, 200, 200, notice_text);
    Box(160 - w / 2, y - 10, w, 36);
}

/* ===== the pause menu's questions ===== */

static void TurnAutosave(int on) {
    vita_autosave = on;
    changed = 1;
}

/* the question open, for which: 1, or 0 when nothing needs asking */
static int Ask(int which, int port, const char* name) {
    int open = which == PROMPT_TURN_ON ? Vita_AutosaveAskTurnOn()
                                       : Vita_AutosaveAskLoad(port, name, 1);
    if (open) {
        prompt = which;
        prompt_port = port;
        snprintf(prompt_name, sizeof(prompt_name), "%s", name ? name : "");
        armed = armed_entry = -1;
    }
    return open;
}

static void Answer(int answer) {
    int which = prompt, result;
    prompt = PROMPT_NONE;
    if (which == PROMPT_TURN_ON) {
        if (answer == VITA_AUTOSAVE_KEEP_ON) {
            TurnAutosave(1);
        }
        return;
    }
    if (answer == VITA_AUTOSAVE_CANCEL) {
        return;
    }
    if (answer == VITA_AUTOSAVE_TURN_OFF) {
        TurnAutosave(0); /* written when the load closes the pause screen */
    }
    if (which == PROMPT_QUICK_LOAD) {
        Status(MAIN_QUICK_LOAD, LoadResult(Vita_CardQuickLoad()));
    } else {
        result = Vita_CardLoadFrom(prompt_port, prompt_name);
        Status(cursor, LoadResult(result)); /* loading closes the pause screen */
    }
}

/* ===== the save and load pages ===== */

/* the page's entries: on the save page, the automatic save's setting and
 * "NEW SAVE", then the saves */
enum { ENTRY_AUTOSAVE = -2, ENTRY_NEW = -1 };

static int Entries(void) {
    return (page == PAGE_SAVE ? 2 : 0) + (save_count > 0 ? save_count : 0);
}

/* the save of an entry, or ENTRY_AUTOSAVE, ENTRY_NEW */
static int SaveOf(int entry) {
    return page == PAGE_SAVE ? entry - 2 : entry;
}

static void ScrollToCursor(void) {
    if (cursor < scroll) {
        scroll = cursor;
    }
    if (cursor >= scroll + PAGE_ROWS) {
        scroll = cursor - PAGE_ROWS + 1;
    }
    if (scroll < 0) {
        scroll = 0;
    }
}

/* reads the card's saves again; on_current: the cursor on the save in use
 * (without one: "NEW SAVE", or the first save) */
static void LoadList(int on_current) {
    int n;
    save_count = Vita_CardSaves(card, saves, &free_blocks);
    if (on_current) {
        cursor = page == PAGE_SAVE ? 1 : 0;
        for (int i = 0; i < save_count; ++i) {
            if (saves[i].current) {
                cursor = i + (page == PAGE_SAVE ? 2 : 0);
            }
        }
    }
    n = Entries();
    if (cursor >= n) {
        cursor = n > 0 ? n - 1 : 0;
    }
    ScrollToCursor();
}

static void OpenPage(int which) {
    int port = Vita_CardCurrentPort();
    page = which;
    card = port >= 0 ? port : 0;
    scroll = 0;
    armed_entry = -1;
    status = NULL;
    LoadList(1);
}

/* Cross or Circle (erase 0), Square (erase 1) on the selected entry */
static void PageAction(int erase) {
    int index = SaveOf(cursor), result;
    if (cursor >= Entries() || (erase && index < 0)) {
        return; /* no save there, or Square on a setting or "NEW SAVE" */
    }
    if (index == ENTRY_AUTOSAVE) {
        if (vita_autosave) {
            TurnAutosave(0); /* the automatic save stays */
        } else if (!Ask(PROMPT_TURN_ON, 0, NULL)) {
            TurnAutosave(1);
        }
        return;
    }
    if (!erase && page == PAGE_SAVE && index >= 0 && saves[index].autosave) {
        Status(cursor, "AUTO ONLY"); /* only automatic saves replace it */
        return;
    }
    if (!erase && page == PAGE_LOAD && Ask(PROMPT_LOAD, card, saves[index].name)) {
        return; /* the question confirms it */
    }
    if (index >= 0 && (armed_entry != cursor || armed_erase != erase)) {
        armed_entry = cursor; /* a second press does it */
        armed_erase = erase;
        Status(cursor, erase ? "ERASE? AGAIN" : "PRESS AGAIN");
        return;
    }
    armed_entry = -1;
    if (erase) {
        result = Vita_CardEraseSave(card, saves[index].name);
        LoadList(0);
        /* in the header: the row now shows the next save */
        Status(-1, result == VITA_CARD_DONE ? "ERASED" : "CARD ERROR");
    } else if (page == PAGE_SAVE) {
        result = Vita_CardSaveTo(card, index >= 0 ? saves[index].name : NULL);
        LoadList(result == VITA_CARD_DONE); /* on the new save */
        Status(cursor, SaveResult(result));
    } else {
        result = Vita_CardLoadFrom(card, saves[index].name);
        Status(cursor, LoadResult(result)); /* loading closes the pause screen */
    }
}

static void PageInput(int pressed) {
    int n = Entries();
    if (pressed & (KEY_LEFT | KEY_BACK)) {
        if ((pressed & KEY_LEFT) && SaveOf(cursor) == ENTRY_AUTOSAVE) {
            PageAction(0); /* Left changes the setting there, as Right does */
            return;
        }
        selected = page == PAGE_SAVE ? MAIN_QUICK_SAVE : MAIN_QUICK_LOAD;
        page = PAGE_MAIN;
        armed_entry = -1;
        status = NULL;
        return;
    }
    if (pressed & KEY_CARD) {
        card ^= 1;
        scroll = 0;
        armed_entry = -1;
        status = NULL;
        LoadList(1);
        return;
    }
    if ((pressed & (KEY_UP | KEY_DOWN)) && n > 0) {
        cursor = (cursor + (pressed & KEY_UP ? n - 1 : 1)) % n;
        armed_entry = -1;
        ScrollToCursor();
    }
    if ((pressed & KEY_RIGHT) && SaveOf(cursor) == ENTRY_AUTOSAVE) {
        PageAction(0);
    } else if (pressed & KEY_OK) {
        PageAction(0);
    } else if (pressed & KEY_SQUARE) {
        PageAction(1);
    }
}

static void DrawPage(void) {
    char text[48];
    int n = Entries();
    snprintf(text, sizeof(text), "%s  CARD %d", page == PAGE_SAVE ? "SAVE" : "LOAD", card + 1);
    Print(PAGE_X, TOP, 200, 200, 200, text);
    if (status && status_row < 0) {
        Print(PAGE_TIME_X, TOP, 130, 230, 170, status); /* an erase */
    } else if (save_count >= 0) {
        snprintf(text, sizeof(text), "%d FREE", free_blocks);
        Print(PAGE_TIME_X, TOP, 100, 160, 130, text);
    }
    if (save_count < 0 || n == 0) {
        Print(PAGE_X, PAGE_LIST_Y, 130, 130, 130, save_count < 0 ? "CARD ERROR" : "NO SAVE ON THIS CARD");
    }
    for (int i = scroll; i < n && i < scroll + PAGE_ROWS; ++i) {
        int y = PAGE_LIST_Y + (i - scroll) * LINE, index = SaveOf(i), on = i == cursor;
        const VitaCardSave* save = index >= 0 ? &saves[index] : NULL;
        int r = on ? 220 : 130, g = on ? 220 : 130, b = on ? 220 : 130;
        int vr = on ? 130 : 80, vg = on ? 230 : 150, vb = on ? 170 : 110;
        if (i == armed_entry) {
            r = 240, g = 120, b = 100;
        } else if (save && !save->disc) {
            r = g = b = on ? 150 : 90; /* unreadable */
        } else if (save && save->autosave) {
            r = on ? 250 : AUTO_R, g = on ? 210 : AUTO_G, b = on ? 130 : AUTO_B;
        }
        if (save) {
            char place[40];
            snprintf(place, sizeof(place), "%s%s", save->autosave ? "AUTO  " : "",
                     save->place[0] ? save->place : "NO PLACE");
            FitText(text, sizeof(text), place, PAGE_PLACE_W);
        } else {
            snprintf(text, sizeof(text), "%s", index == ENTRY_AUTOSAVE ? "AUTO SAVE" : "NEW SAVE");
        }
        Print(PAGE_X, y, r, g, b, text);
        if (save && save->current) {
            /* the save in use: a small square before its place */
            MENU_Triangle(PAGE_X - 9, y + 1, PAGE_X - 5, y + 1, PAGE_X - 9, y + 5, 130, 230, 170);
            MENU_Triangle(PAGE_X - 5, y + 1, PAGE_X - 5, y + 5, PAGE_X - 9, y + 5, 130, 230, 170);
        }
        if (status && status_row == i) {
            Print(PAGE_TIME_X, y, vr, vg, vb, status);
        } else if (index == ENTRY_AUTOSAVE) {
            Print(PAGE_TIME_X, y, vr, vg, vb, vita_autosave ? "ON" : "OFF");
        } else if (save) {
            Print(PAGE_TIME_X, y, vr, vg, vb, save->time);
            Print(PAGE_LEVEL_X, y, vr, vg, vb, save->level);
        } else if (!free_blocks) {
            Print(PAGE_TIME_X, y, 80, 150, 110, "CARD FULL");
        }
    }
    /* more above or below */
    if (scroll > 0) {
        MENU_Triangle(MARK_X, PAGE_LIST_Y + 4, MARK_X + 6, PAGE_LIST_Y + 4, MARK_X + 3,
                      PAGE_LIST_Y, 130, 130, 130);
    }
    if (scroll + PAGE_ROWS < n) {
        int y = PAGE_LIST_Y + (PAGE_ROWS - 1) * LINE;
        MENU_Triangle(MARK_X, y + 1, MARK_X + 6, y + 1, MARK_X + 3, y + 5, 130, 130, 130);
    }
    Print(PAGE_X, HINT_Y, 110, 110, 110, "SQUARE ERASE  L1 R1 CARD  LEFT BACK");
}

/* ===== the settings' page ===== */

/* the controls to the other port (see SET_PORT) */
static void SwitchPort(void) {
    int port = !Psyz_PadsHostPort(0);
    Psyz_PadsSetHostPortSwap(port);
    printf("[pause] controller on port %d\n", port + 1);
}

/* the selected setting on the page shown, or the page's last row if it is
 * not there any more (the controller's port, once the game stops reading
 * port 2) */
static int SettingAt(const int* rows, int n) {
    int at = 0;
    while (at < n && rows[at] != setting) {
        ++at;
    }
    if (at == n) {
        at = n - 1;
        setting = rows[at];
    }
    return at;
}

static void OpenSettings(void) {
    int rows[SET_PAGE_ROWS];
    Vita_GeometryGet(&textures_on, &geometry_on); /* as the game set it up */
    page = PAGE_SETTINGS;
    status = NULL;
    /* the page of the setting selected last */
    set_page = 0;
    for (int p = 0; p < SET_PAGES; ++p) {
        for (int i = 0, n = SettingRows(p, rows); i < n; ++i) {
            set_page = rows[i] == setting ? p : set_page;
        }
    }
}

/* Left -1, Right, Cross or Circle +1 on the selected setting */
static void ChangeSetting(int step) {
    Row* r = &settings[setting];
    int old = *r->value, index = old - r->base;
    if (setting == SET_PORT) {
        SwitchPort(); /* not a setting of args.txt */
        return;
    }
    if (setting == SET_AUTOSAVE) {
        /* as on the save page: turning it on may ask first */
        if (vita_autosave) {
            TurnAutosave(0);
        } else if (!Ask(PROMPT_TURN_ON, 0, NULL)) {
            TurnAutosave(1);
        }
        return;
    }
    index = ((index + step) % r->count + r->count) % r->count;
    *r->value = index + r->base;
    if (setting == SET_GEOMETRY || setting == SET_TEXTURES) {
        /* set up again at once; refused (the corrected textures' programs
         * could not be loaded): as it was */
        if (!MgsTextureCorrectionConfigure(textures_on, geometry_on, 0)) {
            *r->value = old;
            Status(setting, "UNAVAILABLE");
            return;
        }
    }
    changed = 1;
}

static void SettingsInput(int pressed) {
    int rows[SET_PAGE_ROWS], n = SettingRows(set_page, rows), at = SettingAt(rows, n);
    if (pressed & KEY_BACK) {
        selected = MAIN_SETTINGS;
        page = PAGE_MAIN;
        status = NULL;
        return;
    }
    if (pressed & KEY_CARD) {
        /* L1 or R1: the other page, on the same line or its last */
        set_page = (set_page + 1) % SET_PAGES;
        n = SettingRows(set_page, rows);
        setting = rows[at < n ? at : n - 1];
        status = NULL;
        return;
    }
    if (pressed & (KEY_UP | KEY_DOWN)) {
        setting = rows[(at + (pressed & KEY_UP ? n - 1 : 1)) % n];
    }
    if (pressed & KEY_LEFT) {
        ChangeSetting(-1);
    } else if (pressed & (KEY_RIGHT | KEY_OK)) {
        ChangeSetting(1);
    }
}

static void DrawSettings(void) {
    int rows[SET_PAGE_ROWS], n = SettingRows(set_page, rows);
    char text[16];
    port_two = Psyz_PadsHostPort(0);
    SettingAt(rows, n);
    Print(SET_LABEL_X, TOP, 200, 200, 200, set_page_titles[set_page]);
    snprintf(text, sizeof(text), "PAGE %d OF %d", set_page + 1, SET_PAGES);
    Print(SET_VALUE_X, TOP, 100, 160, 130, text);
    for (int i = 0; i < n; ++i) {
        const Row* r = &settings[rows[i]];
        int y = PAGE_LIST_Y + i * LINE, on = rows[i] == setting, index = *r->value - r->base;
        const char* value = index >= 0 && index < r->count ? r->names[index] : "?";
        if (status && status_row == rows[i]) {
            value = status;
        }
        Print(SET_LABEL_X, y, on ? 220 : 130, on ? 220 : 130, on ? 220 : 130, r->label);
        Print(SET_VALUE_X, y, on ? 130 : 80, on ? 230 : 150, on ? 170 : 110, value);
    }
    Print(SET_LABEL_X, HINT_Y, 110, 110, 110, "L1 R1 PAGE  TRIANGLE BACK");
}

/* ===== the main page ===== */

static void Run(int row) {
    int result;
    if (row == MAIN_SETTINGS) {
        OpenSettings();
        return;
    }
    if (row == MAIN_QUICK_LOAD && Vita_CardCurrentPort() >= 0 &&
        Ask(PROMPT_QUICK_LOAD, Vita_CardCurrentPort(), Vita_CardCurrentName())) {
        return; /* the question confirms it */
    }
    if ((row == MAIN_QUICK_LOAD || row == MAIN_TITLE) && armed != row) {
        armed = row; /* a second press does it */
        Status(row, "PRESS AGAIN");
        return;
    }
    armed = -1;
    switch (row) {
    case MAIN_QUICK_SAVE:
        result = Vita_CardQuickSave();
        Status(row, SaveResult(result));
        break;
    case MAIN_QUICK_LOAD:
        result = Vita_CardQuickLoad();
        Status(row, LoadResult(result));
        break;
    default:
        Vita_ReturnToTitle();
        break;
    }
}

static void Draw(void) {
    for (int i = 0; i < MAIN_COUNT; ++i) {
        int y = TOP + i * LINE + (i >= MAIN_QUICK_SAVE ? ACTIONS_GAP : 0);
        int on = i == selected, cr, cg, cb;
        if (i == armed) {
            cr = 240, cg = 120, cb = 100;
        } else if (on) {
            cr = cg = cb = 220;
        } else {
            cr = cg = cb = 130;
        }
        Print(LABEL_X, y, cr, cg, cb, main_labels[i]);
        if (i != MAIN_TITLE) {
            /* Right opens its page */
            MENU_Triangle(MARK_X, y, MARK_X, y + 6, MARK_X + 4, y + 3, cr, cg, cb);
        }
        if (status && status_row == i) {
            Print(VALUE_X, y, on ? 130 : 80, on ? 230 : 150, on ? 170 : 110, status);
        }
    }
}

void Vita_PauseFrame(int paused, unsigned int game_press) {
    /* the keys pressed since the last frame: one held when the pause screen
     * opens counts once released and pressed again */
    int keys = Keys(), pressed = keys & ~held;
    held = keys;
    if (Psyz_PadsHostPort(0) && !SecondPortOpen()) {
        /* the game no longer reads port 2 (see SET_PORT) */
        Psyz_PadsSetHostPortSwap(0);
        printf("[pause] controller back on port 1\n");
    }
    if (keys & (KEY_UP | KEY_DOWN)) {
        /* Up or Down held: repeated */
        SceUInt64 now = sceKernelGetProcessTimeWide();
        if (pressed & (KEY_UP | KEY_DOWN)) {
            repeat_at = now + REPEAT_DELAY;
        } else if (now >= repeat_at) {
            pressed |= keys & (KEY_UP | KEY_DOWN);
            repeat_at = now + REPEAT_EVERY;
        }
    }
    if (!paused) {
        if (was_paused && changed) {
            if (!Vita_SaveLiveSettings()) {
                printf("[pause] could not write the settings to args.txt\n");
            }
        }
        was_paused = changed = 0;
        page = PAGE_MAIN;
        if (prompt != PROMPT_NONE) {
            prompt = PROMPT_NONE; /* the pause screen closed under its question */
            Vita_AskClose();
        }
        if (ask_open) {
            /* the title screen's or the load list's question, which waits
             * for the answer and so never sees the presses taken here */
            AskInput(GameKeys(game_press));
            if (ask_open) {
                DrawAsk();
            }
        } else if (notice_frames > 0) {
            if (GameKeys(game_press)) {
                notice_frames = 0;
            } else {
                --notice_frames;
                DrawNotice();
            }
        }
        DiscFrame(game_press);
        Vita_AutosaveFrame();
        return;
    }
    if (!was_paused) {
        was_paused = 1;
        armed = -1;
        armed_entry = -1;
        status = NULL;
        page = PAGE_MAIN;
        prompt = PROMPT_NONE;
        pressed = 0;
    }
    if (ask_open) {
        AskInput(pressed);
        if (!ask_open && prompt != PROMPT_NONE) {
            Answer(ask_result);
        }
    } else if (page == PAGE_SETTINGS) {
        SettingsInput(pressed);
    } else if (page != PAGE_MAIN) {
        PageInput(pressed);
    } else {
        if (pressed & (KEY_UP | KEY_DOWN)) {
            selected = (selected + (pressed & KEY_UP ? MAIN_COUNT - 1 : 1)) % MAIN_COUNT;
            armed = -1;
        }
        if ((pressed & KEY_RIGHT) && selected == MAIN_SETTINGS) {
            OpenSettings();
        } else if ((pressed & KEY_RIGHT) &&
                   (selected == MAIN_QUICK_SAVE || selected == MAIN_QUICK_LOAD)) {
            OpenPage(selected == MAIN_QUICK_SAVE ? PAGE_SAVE : PAGE_LOAD);
        } else if (pressed & KEY_OK) {
            Run(selected);
        }
    }
    if (status_frames > 0 && --status_frames == 0) {
        status = NULL;
    }
    if (ask_open) {
        DrawAsk();
    } else if (page == PAGE_SETTINGS) {
        DrawSettings();
    } else if (page != PAGE_MAIN) {
        DrawPage();
    } else {
        Draw();
    }
}
