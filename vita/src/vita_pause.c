/* The Vita's page of the game's pause screen (Start): SETTINGS, a quick save,
 * a quick load and back to the title screen. Drawn below "PAUSE" and the
 * area's name with the game's own font: menu/menuman.c calls Vita_PauseFrame
 * on every frame, before the pause screen adds its dimming, so the text is
 * drawn over it.
 *
 * The D-pad or the left stick chooses; as in the game's own menus, Circle
 * runs an action and Cross goes back (so does Triangle). The quick load and
 * the title screen, which lose the game in progress, want a second press. The
 * quick save is a memory card save of the game's own, which replaces the save
 * in use, and the quick load loads that one (vita_card.c): a load resumes at
 * the last area entry, as from a Codec save.
 *
 * SETTINGS (Right or Circle) opens the settings' pages, those of the
 * LiveArea's options menu (vita_settings.c) but the sound's, always on the
 * first one: the TPS mode, the controls, with a page for each view, and the
 * graphics. Right or Circle on a page's row opens it, Left or Cross comes
 * back to the page above; on a setting Left, Right or Circle change it. Up
 * and Down go round a page, L and R show the one beside it, and a line under
 * the rows says what the selected one does. The settings take effect at once,
 * the internal resolution and the render thread from the game's next start,
 * and are written to args.txt when the pause ends.
 *
 * On the two views' pages each row is an action of the game and its key.
 * Circle asks for another one, which is the next button pressed or zone
 * touched (Vita_AskedKey): no other row changes, but the one of the action
 * that had that key. Select, pressed twice, puts back the page's own keys.
 *
 * While the game reads the second controller port (Psycho Mantis), SETTINGS
 * opens on CONTROLLER PORT, its first row then, which moves the controls to
 * port 2 and back: the PS1's controller plugged into the other port, which
 * RE:INTEGRAL does with F2 or L3+R3. It is not written to args.txt, and the
 * controls return to port 1 by themselves once the game stops reading port 2.
 *
 * Right on the quick save or the quick load (a triangle marks them, as it
 * marks SETTINGS) opens a page listing the game's saves on a card, the one in
 * use marked: on the save page the automatic save's setting, a new save, or a
 * save to save over; on the load page the save to load. Circle does it, with
 * a second press for what loses something (saving over a save, loading);
 * Square erases a save (a second press too), L or R shows the other card,
 * Left or Cross comes back. The automatic save
 * (vita_autosave.c) is marked AUTO, listed first, and only its own saves
 * write over it.
 *
 * The automatic save's question (Vita_AskOpen) is drawn here too: when it
 * holds progress no other save has, before what would replace it with less.
 * In the pause screen, in place of the page: before loading another save
 * with the feature on, before turning it on while the game in progress is
 * behind. Out of it, in a box over the game's own menus: the title screen's
 * NEW GAME (onoda/open/open.c), its list's load (menu/datasave.c), which
 * wait for the answer. A notice (Vita_Notice) says why the Codec cannot save
 * over the automatic save. Without the disc a disc-change screen asks for, or with an image of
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
#include "mgs_video.h"
#include "vita_gpu_thread.h"
#include "vita_port.h"
#include "vita_settings.h"

void Vita_ReturnToTitle(void);                   /* game/gamed.c */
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

/* the main page: the settings' page, then the actions */
enum { MAIN_SETTINGS, MAIN_QUICK_SAVE, MAIN_QUICK_LOAD, MAIN_TITLE, MAIN_COUNT };
static const char* const main_labels[MAIN_COUNT] = {"SETTINGS", "QUICK SAVE", "QUICK LOAD",
                                                    "MAIN MENU"};

/* the settings' pages (vita_settings.c) without the sound's, whose settings
 * are the next start's; the controller's port is this menu's own row, on the
 * first page while the game reads port 2 */
#define HIDDEN_PAGES (1u << VITA_PAGE_SOUND)
#define ROW_PORT (SET_COUNT + VITA_PAGES)
#define SET_ROWS (VITA_PAGE_ROWS + 1)

static int SecondPortOpen(void) { return (GM_PlayerStatus & PLAYER_SECOND_AVAILABLE) != 0; }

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
 * pixels before the values, the longest of which, V2 NO LIMIT (94), ends 16
 * pixels inside the frame; under them, what the selected row does */
#define SET_LABEL_X 26
#define SET_VALUE_X 210
#define SET_HELP_Y 203
/* the two views' pages have more rows: they start higher, in the place of the
 * area's name (menu/jimaku.c leaves it out meanwhile). Their labels are
 * shorter, and REAR PAD RIGHT (112) the longest key */
#define KEYS_TOP 92
#define KEYS_VALUE_X 190
int vita_pause_hides_area;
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

/* KEY_OK: Circle; KEY_BACK: Cross or Triangle */
enum {
    KEY_UP = 1, KEY_DOWN = 2, KEY_LEFT = 4, KEY_RIGHT = 8, KEY_OK = 16,
    KEY_SQUARE = 32, KEY_BACK = 64, KEY_L = 128, KEY_R = 256, KEY_SELECT = 512,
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
static int set_page;            /* the settings' page shown (VITA_PAGE_*) */
static int set_row[VITA_PAGES]; /* the row selected on each one */
static int values[SET_COUNT];   /* the settings */
static int asking = -1;         /* the action waiting for its key, or -1 */
static int armed_reset;         /* the page's keys put back by a second press */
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
 * libgv/pad.c ANALOG_MARGIN) and the buttons, whatever they do in the game */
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
    if (pad.buttons & SCE_CTRL_CIRCLE) {
        keys |= KEY_OK;
    }
    if (pad.buttons & (SCE_CTRL_CROSS | SCE_CTRL_TRIANGLE)) {
        keys |= KEY_BACK;
    }
    if (pad.buttons & SCE_CTRL_SQUARE) {
        keys |= KEY_SQUARE;
    }
    if (pad.buttons & SCE_CTRL_SELECT) {
        keys |= KEY_SELECT;
    }
    if (pad.buttons & (SCE_CTRL_LTRIGGER | SCE_CTRL_L1)) {
        keys |= KEY_L;
    }
    if (pad.buttons & (SCE_CTRL_RTRIGGER | SCE_CTRL_R1)) {
        keys |= KEY_R;
    }
    return keys;
}

/* the game's presses of a frame (GV_PAD press) as the menu's keys */
static int GameKeys(unsigned int press) {
    return (press & PAD_UP ? KEY_UP : 0) | (press & PAD_DOWN ? KEY_DOWN : 0) |
           (press & PAD_CIRCLE ? KEY_OK : 0) | (press & (PAD_CROSS | PAD_TRIANGLE) ? KEY_BACK : 0);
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
        return 4;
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
    if (pressed & (KEY_UP | KEY_DOWN)) {
        ask_choice = (ask_choice + (pressed & KEY_UP ? 2 : 1)) % 3;
        if (!ask_in_pause) {
            GM_SeSet2(0, 63, SE_MENU_CURSOR);
        }
    }
    if (pressed & KEY_OK) {
        AskDone(ask_choice);
    } else if (pressed & KEY_BACK) {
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
    Print(ASK_X, top + 86, 110, 110, 110, "* CANCEL");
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
    vita_autosave = values[SET_AUTOSAVE] = on;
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

/* Circle (erase 0), Square (erase 1) on the selected entry */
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
    if (pressed & (KEY_L | KEY_R)) {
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
    Print(PAGE_X, HINT_Y, 110, 110, 110, "SQUARE ERASE  L R CARD  * BACK");
}

/* ===== the settings' pages ===== */

/* what each row does, in at most 280 pixels of the game's font */
static const char* const row_help[ROW_PORT + 1] = {
    [SET_VIEW] = "GAME CAMERAS OR ONE BEHIND SNAKE",
    [SET_FOLLOW] = "HOW THE CAMERA COMES BEHIND SNAKE",
    [SET_HEIGHT] = "WHAT THE CAMERA HEIGHT FOLLOWS",
    [SET_TWIN_STICK] = "RIGHT STICK AIMS - LEFT STICK MOVES",
    [SET_DOUBLE_TAP] = "TWO TAPS ON THE SCREEN: NEXT VIEW",
    [SET_TPS_SPEED] = "THE RIGHT STICK TURNING THE CAMERA",
    [SET_FPS_SPEED] = "THE RIGHT STICK AIMING",
    [SET_DEAD_ZONE] = "SCREEN EDGES THAT IGNORE TOUCHES",
    [SET_FAST_CODEC] = "TRIANGLE HELD RUNS THROUGH A CALL",
    [SET_ASPECT] = "16:9 SHOWS MORE ON BOTH SIDES",
    [SET_SCALE] = "FROM THE NEXT START OF THE GAME",
    [SET_GEOMETRY] = "STEADY MODELS - NO PS1 JITTER",
    [SET_TEXTURES] = "TEXTURES THAT DO NOT BEND",
    [SET_THIN_FACES] = "NO HAIRLINES AT THE MODELS JOINTS",
    [SET_GPU_THREAD] = "FROM THE NEXT START OF THE GAME",
    [SET_AUTOSAVE] = "A SAVE AT EACH NEW AREA",
    [VITA_ROW_PAGE(VITA_PAGE_TPS_MODE)] = "A CAMERA BEHIND SNAKE AND ITS AIM",
    [VITA_ROW_PAGE(VITA_PAGE_CONTROLS)] = "THE KEY OF EACH ACTION",
    [VITA_ROW_PAGE(VITA_PAGE_GRAPHICS)] = "PICTURE FORMAT AND PRECISION",
    [VITA_ROW_PAGE(VITA_PAGE_TPS)] = "WHILE SNAKE IS SEEN FROM OUTSIDE",
    [VITA_ROW_PAGE(VITA_PAGE_FPS)] = "WHILE LOOKING THROUGH HIS EYES",
    [ROW_PORT] = "PORT 2: THE OTHER CONTROLLER PORT",
};

/* the actions */
static const char* const action_help[VITA_ACTIONS] = {
    [VITA_FIRE] = "FIRES - GRABS AN ENEMY BARE-HANDED",
    [VITA_PUNCH] = "PUNCHES - KNOCKS ON WALLS - CLIMBS",
    [VITA_CROUCH] = "CROUCHES - CRAWLS ON THE MOVE",
    [VITA_FIRST_PERSON] = "THROUGH HIS EYES WHILE HELD",
    [VITA_QUICK_ITEM] = "THE ITEM PUT AWAY OR TAKEN BACK",
    [VITA_QUICK_WEAPON] = "THE WEAPON PUT AWAY OR TAKEN BACK",
    [VITA_ITEM_WINDOW] = "THE ITEMS TO CHOOSE FROM WHILE HELD",
    [VITA_WEAPON_WINDOW] = "THE WEAPONS TO CHOOSE FROM",
    [VITA_CODEC] = "CALLS - SAVES THE GAME"};

static void RowHelp(int row, char* text, size_t size) {
    const char* needs = row < SET_COUNT ? Vita_SettingNeeds(values, row) : NULL;
    if (asking >= 0) {
        snprintf(text, size, "PRESS A BUTTON OR TAP A SCREEN SIDE");
    } else if (needs) {
        snprintf(text, size, "NEEDS %s", needs);
    } else if (Vita_IsKeySetting(row)) {
        int fps = row >= SET_FPS_KEYS, holder = Vita_KeyHolder(values, row);
        if (holder < 0) {
            snprintf(text, size, "%s", action_help[(row - SET_TPS_KEYS) % VITA_ACTIONS]);
        } else if (fps && holder < SET_FPS_KEYS) {
            snprintf(text, size, "NO KEY - AS IN THE TPS VIEW");
        } else {
            snprintf(text, size, "%s TAKEN BY %s", vita_settings[holder].names[values[holder]],
                     vita_settings[holder].label);
        }
    } else {
        snprintf(text, size, "%s", row_help[row] ? row_help[row] : "");
    }
}

/* the two views' pages */
static int KeysPage(void) {
    return set_page == VITA_PAGE_TPS || set_page == VITA_PAGE_FPS;
}

/* the rows of the page shown; their count */
static int SettingRows(int* rows) {
    int n = 0;
    if (set_page == VITA_PAGE_ROOT && SecondPortOpen()) {
        rows[n++] = ROW_PORT;
    }
    return n + Vita_PageRows(set_page, HIDDEN_PAGES, rows + n);
}

/* the line of the page's selected row, its first one if that row is not
 * there (none was selected yet, or the controller's port, once the game stops
 * reading port 2) */
static int SettingAt(const int* rows, int n) {
    for (int i = 0; i < n; ++i) {
        if (rows[i] == set_row[set_page]) {
            return i;
        }
    }
    set_row[set_page] = rows[0];
    return 0;
}

static void ShowSettings(int which) {
    set_page = which;
    status = NULL;
}

/* from the first page, each with its first row selected */
static void OpenSettings(void) {
    Vita_SettingsLive(values);
    page = PAGE_SETTINGS;
    for (int i = 0; i < VITA_PAGES; ++i) {
        set_row[i] = -1;
    }
    ShowSettings(VITA_PAGE_ROOT);
}

/* the controls to the other port */
static void SwitchPort(void) {
    int port = !Psyz_PadsHostPort(0);
    Psyz_PadsSetHostPortSwap(port);
    printf("[pause] controller on port %d\n", port + 1);
}

/* what has to be set up again for a setting just changed; 0 when refused */
static int SetUpAgain(int which) {
    if (which == SET_GEOMETRY || which == SET_TEXTURES) {
        /* refused when the corrected textures' programs cannot be loaded */
        return MgsTextureCorrectionConfigure(values[SET_TEXTURES], values[SET_GEOMETRY], 0);
    }
    if (which == SET_ASPECT) {
        Vita_GpuThreadDrain(); /* the frames on their way were drawn for the other format */
        return MgsVideoSetProjection(960, values[SET_ASPECT] ? 544 : 720, values[SET_ASPECT]);
    }
    return 1;
}

/* Left -1, Right or Circle +1 on the selected setting */
static void ChangeSetting(int which, int step) {
    int old[SET_COUNT];
    if (which == ROW_PORT) {
        SwitchPort(); /* not a setting of args.txt */
        return;
    }
    if (which == SET_AUTOSAVE) {
        /* as on the save page: turning it on may ask first */
        if (vita_autosave) {
            TurnAutosave(0);
        } else if (!Ask(PROMPT_TURN_ON, 0, NULL)) {
            TurnAutosave(1);
        }
        return;
    }
    memcpy(old, values, sizeof(old));
    Vita_SettingStep(values, which, step);
    if (!SetUpAgain(which)) {
        memcpy(values, old, sizeof(values));
        Status(which, "UNAVAILABLE");
        return;
    }
    Vita_SettingsGive(values);
    changed = 1;
}

/* the key that the selected action waits for */
static void KeyInput(void) {
    int key = Vita_AskedKey();
    if (key < 0) {
        return;
    }
    if (key < VITA_KEYS) {
        Vita_ChooseKey(values, asking, key);
        Vita_SettingsGive(values);
        changed = 1;
    }
    asking = -1;
    /* what answered is not a key of the menu, until it is pressed again */
    held = ~0;
    repeat_at = ~(SceUInt64)0;
}

static void SettingsInput(int pressed) {
    int rows[SET_ROWS], n = SettingRows(rows), at = SettingAt(rows, n), row = rows[at];
    int opens = row >= SET_COUNT && row != ROW_PORT;
    if (asking >= 0) {
        KeyInput();
        return;
    }
    if ((pressed & KEY_SELECT) && KeysPage()) {
        if (!armed_reset) {
            armed_reset = 1;
            Status(-1, "PRESS AGAIN");
        } else {
            armed_reset = 0;
            Vita_SettingsDefaults(values, set_page);
            Vita_SettingsGive(values);
            changed = 1;
            Status(-1, "DONE");
        }
        return;
    }
    if (pressed && armed_reset) {
        armed_reset = 0;
        status = NULL;
    }
    if ((pressed & KEY_BACK) || (opens && (pressed & KEY_LEFT))) {
        int parent = vita_pages[set_page].parent;
        if (parent < 0) {
            selected = MAIN_SETTINGS;
            page = PAGE_MAIN;
            status = NULL;
        } else {
            set_row[parent] = VITA_ROW_PAGE(set_page);
            ShowSettings(parent);
        }
        return;
    }
    if (pressed & (KEY_L | KEY_R)) {
        int beside = Vita_PageBeside(set_page, HIDDEN_PAGES, pressed & KEY_L ? -1 : 1);
        if (vita_pages[beside].parent == VITA_PAGE_CONTROLS) {
            set_row[beside] = vita_pages[beside].rows[at]; /* the same action in the other view */
        }
        ShowSettings(beside);
        return;
    }
    if (pressed & (KEY_UP | KEY_DOWN)) {
        set_row[set_page] = rows[(at + (pressed & KEY_UP ? n - 1 : 1)) % n];
        return;
    }
    if (Vita_IsKeySetting(row)) {
        if (pressed & KEY_OK) {
            asking = row;
            status = NULL;
            Vita_AskKey();
        }
    } else if (opens && (pressed & (KEY_RIGHT | KEY_OK))) {
        ShowSettings(row - SET_COUNT);
    } else if (pressed & KEY_LEFT) {
        ChangeSetting(row, -1);
    } else if (pressed & (KEY_RIGHT | KEY_OK)) {
        ChangeSetting(row, 1);
    }
}

/* an action's key: green, grey for the one of the TPS view on the other's
 * page, amber for none */
static void DrawKey(int row, int y, int on) {
    int key = Vita_SettingKey(values, row);
    if (row == asking) {
        Print(KEYS_VALUE_X, y, 250, 210, 130, "PRESS A KEY");
    } else if (key == VITA_KEY_NONE) {
        Print(KEYS_VALUE_X, y, on ? 250 : 170, on ? 200 : 130, on ? 110 : 65, "NONE");
    } else if (row >= SET_FPS_KEYS && values[row] == VITA_KEY_USUAL) {
        int ink = on ? 190 : 105;
        Print(KEYS_VALUE_X, y, ink, ink, ink, vita_settings[row].names[key]);
    } else {
        Print(KEYS_VALUE_X, y, on ? 130 : 80, on ? 230 : 150, on ? 170 : 110,
              vita_settings[row].names[key]);
    }
}

static void DrawSettings(void) {
    int rows[SET_ROWS], n = SettingRows(rows), at = SettingAt(rows, n);
    int top = KeysPage() ? KEYS_TOP : TOP, value_x = KeysPage() ? KEYS_VALUE_X : SET_VALUE_X;
    char text[64];
    vita_pause_hides_area = KeysPage();
    Print(SET_LABEL_X, top, 200, 200, 200, vita_pages[set_page].title);
    if (status && status_row < 0) {
        Print(value_x, top, 240, 120, 100, status);
    } else if (set_page == VITA_PAGE_FPS) {
        Print(value_x, top, 105, 105, 105, "GREY: AS TPS");
    }
    for (int i = 0; i < n; ++i) {
        int row = rows[i], y = top + (PAGE_LIST_Y - TOP) + i * LINE, on = i == at;
        /* darker: without effect for now */
        int idle = row < SET_COUNT && Vita_SettingNeeds(values, row) != NULL;
        int ink = on ? (idle ? 150 : 220) : idle ? 85 : 130;
        const char* value = status && status_row == row ? status
                            : row == ROW_PORT           ? (Psyz_PadsHostPort(0) ? "2" : "1")
                            : Vita_IsKeySetting(row)    ? ""
                            : row < SET_COUNT           ? vita_settings[row].names[values[row]]
                                                        : NULL;
        Print(SET_LABEL_X, y, ink, ink, ink,
              row == ROW_PORT   ? "CONTROLLER PORT"
              : row < SET_COUNT ? vita_settings[row].label
                                : vita_pages[row - SET_COUNT].label);
        if (Vita_IsKeySetting(row)) {
            DrawKey(row, y, on);
        } else if (value) {
            Print(value_x, y, on ? (idle ? 90 : 130) : idle ? 50 : 80,
                  on ? (idle ? 155 : 230) : idle ? 95 : 150, on ? (idle ? 115 : 170) : idle ? 70 : 110,
                  value);
        } else {
            MENU_Triangle(value_x, y, value_x, y + 6, value_x + 4, y + 3, ink, ink, ink);
        }
    }
    RowHelp(rows[at], text, sizeof(text));
    Print(SET_LABEL_X, SET_HELP_Y, 150, 150, 150, text);
    Print(SET_LABEL_X, HINT_Y, 110, 110, 110,
          asking >= 0                       ? "REAR PAD: TWO TAPS  D-PAD CANCEL"
          : KeysPage()                      ? "L R NEXT PAGE  SELECT RESET  * BACK"
          : vita_pages[set_page].parent < 0 ? "* BACK"
                                            : "L R NEXT PAGE  * BACK");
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
    vita_pause_hides_area = 0;
    if (Psyz_PadsHostPort(0) && !SecondPortOpen()) {
        /* the game no longer reads port 2 (see ROW_PORT) */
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
        asking = -1;
        armed_reset = 0;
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
        if ((pressed & KEY_BACK) && armed >= 0) {
            armed = -1; /* no second press */
            status = NULL;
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
