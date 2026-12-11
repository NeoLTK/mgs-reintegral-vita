/* The automatic save (--vita-autosave, the options menu, the pause menu's
 * save page): at each area entered, a game save in a slot of its own, Auto
 * Save (vita_card.c Vita_CardAutoSave), replaced each time. The manual saves
 * are left alone, and the game does not count it as a save. How it went
 * shows at the top of the screen as a double tap's view name does
 * (game/camera.c Vita_ShowLabel).
 *
 * An area entered is a stage loaded with its entry snapshot (game/gamed.c,
 * the load command's GCL_SaveVar), into another area than the last one: a
 * save loaded, Continue and a game over's continue restore a snapshot
 * instead, and the first area of a new game or of a loaded save (until the
 * player is in control) does not count. The save waits for the player to
 * be in control (Vita_GameSaveReady), at the start of the area.
 *
 * The automatic save can hold progress no other save has: no other save of
 * its difficulty has played as long (Vita_CardAutoSaveAhead). Then what
 * would replace it with less asks first, at the moment it is chosen, with
 * three answers (go on, the next automatic save replacing it; go on with the
 * feature off; cancel): with the feature on, the title screen's NEW GAME
 * once the difficulty is chosen (onoda/open/open.c), loading another save
 * from the title's list (menu/datasave.c) or the pause menu (vita_pause.c);
 * and turning the feature on, in game unless the game in progress is as far
 * along (vita_pause.c), or in the options menu (vita_menu.c). None of this
 * erases the automatic save: only the next automatic save that works
 * replaces it, and only the player erases it. */

#include <stdio.h>
#include <string.h>
#include "vita_port.h"

int Vita_GameSaveReady(void); /* game/gamed.c */
void Vita_ShowLabel(const char* text, int frames); /* game/camera.c */
char* GM_GetArea(int flag);                         /* game/area.c */
int Vita_SaveLiveSettings(void);                    /* vita_menu.c */

#define LABEL_FRAMES 90  /* game frames (30 a second): 3 s */
#define RETRY_FRAMES 150 /* how long a save waits for the area's snapshot */

static char last_area[32]; /* the area entered last */
static char due_area[32];  /* an area entered, its save not made yet */
static int due_frames;
static int session_start; /* a game started or loaded, the player not in control yet */

void Vita_AutosaveSession(void) {
    session_start = 1;
    due_area[0] = 0;
    printf("[autosave] a game started or loaded\n");
}

/* game/gamed.c: the area's entry snapshot taken */
void Vita_AreaEntered(const char* area) {
    int changed = area && strcmp(area, last_area) != 0;
    printf("[autosave] area %s entered%s\n", area ? area : "?",
           session_start ? " (the game's first)" : changed ? "" : " again");
    if (!area) {
        return;
    }
    snprintf(last_area, sizeof(last_area), "%s", area);
    if (!session_start && changed) {
        snprintf(due_area, sizeof(due_area), "%s", area);
        due_frames = RETRY_FRAMES;
    }
}

void Vita_AutosaveFrame(void) {
    const char* area;
    int result;
    if (!Vita_GameSaveReady()) {
        return;
    }
    area = GM_GetArea(0);
    if (session_start) {
        /* in control in the game's first area: the next one counts */
        session_start = 0;
        snprintf(last_area, sizeof(last_area), "%s", area ? area : "");
        due_area[0] = 0;
    }
    if (!due_area[0]) {
        return;
    }
    if (!vita_autosave || !area || strcmp(area, due_area) != 0) {
        due_area[0] = 0; /* off, or that area left already */
        return;
    }
    result = Vita_CardAutoSave();
    if (result == VITA_CARD_NOT_HERE && --due_frames > 0) {
        return; /* the area's snapshot not taken yet */
    }
    due_area[0] = 0;
    if (result == VITA_CARD_DONE) {
        Vita_ShowLabel("AUTOSAVE COMPLETE", LABEL_FRAMES);
    } else if (result == VITA_CARD_FULL) {
        Vita_ShowLabel("AUTOSAVE FAILED - MEMORY FULL", LABEL_FRAMES);
    } else if (result == VITA_CARD_ERROR) {
        Vita_ShowLabel("AUTOSAVE FAILED", LABEL_FRAMES);
    } else {
        printf("[autosave] no save in %s: its snapshot never came\n", area);
    }
}

void Vita_AutosaveTurnOff(void) {
    vita_autosave = 0;
    printf("[autosave] turned off\n");
    if (!Vita_SaveLiveSettings()) {
        printf("[autosave] could not write the setting to args.txt\n");
    }
}

int Vita_AutosaveAskNewGame(int level) {
    static const char* const codes[] = {"VE", "EZ", "NM", "HD", "EX"};
    VitaCardSave autosave, game;
    if (!vita_autosave || !Vita_CardAutoSaveAhead(NULL, &autosave)) {
        return 0;
    }
    memset(&game, 0, sizeof(game));
    game.game_level = level;
    snprintf(game.level, sizeof(game.level), "%s", level >= -1 && level <= 3 ? codes[level + 1] : "");
    printf("[autosave] a new game would replace the automatic save (%s %s): asking\n",
           autosave.place, autosave.time);
    Vita_AskOpen(VITA_ASK_NEW_GAME, &autosave, &game, 0);
    return 1;
}

int Vita_AutosaveAskLoad(int port, const char* name, int in_pause) {
    VitaCardSave autosave, save;
    if (!vita_autosave || !name || Vita_CardIsAutoSave(port, name) ||
        !Vita_CardAutoSaveAhead(NULL, &autosave)) {
        return 0; /* the automatic save itself, or nothing to lose */
    }
    Vita_CardDescribe(port, name, &save);
    printf("[autosave] loading bu%02x:%s (%s) would replace the automatic save (%s): asking\n",
           (port & 1) * 16, name, save.time, autosave.time);
    Vita_AskOpen(VITA_ASK_LOAD, &autosave, &save, in_pause);
    return 1;
}

int Vita_AutosaveAskTurnOn(void) {
    VitaCardSave autosave, game;
    Vita_CardDescribeGame(&game); /* as far along: its next automatic save loses nothing */
    if (!Vita_CardAutoSaveAhead(&game, &autosave)) {
        return 0;
    }
    printf("[autosave] the game in progress (%s) is behind the automatic save (%s): asking\n",
           game.time, autosave.time);
    Vita_AskOpen(VITA_ASK_TURN_ON, &autosave, &game, 1);
    return 1;
}

int Vita_AutosaveAheadText(char* text, unsigned int size) {
    VitaCardSave autosave;
    if (!Vita_CardAutoSaveAhead(NULL, &autosave)) {
        return 0;
    }
    Vita_CardSaveText(&autosave, text, size);
    return 1;
}

/* debug command "autosave" (ux0:data/mgs/cmd.txt, game thread): an automatic
 * save as when the area in play was just entered, for tests */
void Vita_AutosaveDebug(void) {
    const char* area = GM_GetArea(0);
    snprintf(due_area, sizeof(due_area), "%s", area ? area : "");
    due_frames = RETRY_FRAMES;
    printf("[autosave] debug: a save as entering %s\n", due_area);
}
