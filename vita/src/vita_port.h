/* Entry points the Vita port layer shares between its files. */
#ifndef VITA_PORT_H
#define VITA_PORT_H

/* Where everything the port reads and writes lives on the memory card. */
#ifndef VITA_DATA_DIR
#define VITA_DATA_DIR "ux0:data/mgs"
#endif

/* Runs host() as fiber 0 on the calling thread and returns its result once
 * it returns; every PSX thread the game opens is a sibling fiber. */
int Vita_ThreadsRunHost(int (*host)(void));
void Vita_ThreadsReport(void);

/* --vita-selftest: the port layer without the game (vita_selftest.c) */
int Vita_SelfTest(void);

/* vita_log.c: stdout/stderr (already reopened on `path`) written to the
 * memory card by a background thread; Vita_LogFlush writes what is pending */
void Vita_LogStartAsync(const char* path);
void Vita_LogFlush(void);

/* vita_menu.c: the LiveArea item that started the application, and the
 * options menu its Options item opens (psla:-options; Continue is
 * psla:-continue). Vita_OptionsMenu writes args.txt and returns 1 to start
 * the game, 2 to continue the last save used, 0 to go back to the
 * LiveArea. */
enum { VITA_LIVEAREA_NONE, VITA_LIVEAREA_OPTIONS, VITA_LIVEAREA_CONTINUE };
int Vita_LiveAreaRequest(void);
int Vita_OptionsMenu(void);

/* vita_card.c: the memory card side of the pause menu's quick save and quick
 * load, of its save and load pages, and of the options menu's Continue */
enum {
    VITA_CARD_DONE = 1,        /* saved, loading or erased */
    VITA_CARD_NOT_HERE = 0,    /* no save now: a stage change, a demo, a game over */
    VITA_CARD_FULL = -1,       /* no free block and no current save to replace */
    VITA_CARD_ERROR = -2,      /* the card failed */
    VITA_CARD_NONE = -3,       /* no current save to load, or that save is gone */
    VITA_CARD_OTHER_GAME = -4, /* a save of another difficulty or costume */
};
void Vita_CardSetRoot(const char* root); /* --vita-card-root=DIR, for tests */
int Vita_CardQuickSave(void);
int Vita_CardQuickLoad(void);
/* the pages: the game saves on a card (port 0 or 1), the automatic save
 * first, the others by file name */
#define VITA_CARD_SAVES 15
typedef struct {
    char name[21];  /* the file */
    char place[24]; /* "Heliport" */
    char time[6];   /* "00:18": the play time */
    char level[3];  /* "NM": the difficulty */
    int disc;       /* 1 or 2, 0 unreadable */
    int current;    /* the save in use */
    int autosave;   /* the automatic save */
    int game_level; /* GM_GameLevel: -1 very easy to 3 extreme */
    int seconds;    /* the play time, in seconds */
} VitaCardSave;
int Vita_CardSaves(int port, VitaCardSave* saves, int* free_blocks); /* count or an error */
int Vita_CardSaveTo(int port, const char* name); /* replaces that save; NULL: a new one */
int Vita_CardLoadFrom(int port, const char* name);
int Vita_CardEraseSave(int port, const char* name);
int Vita_CardCurrentPort(void);        /* the card of the save in use, -1 without one */
const char* Vita_CardCurrentName(void); /* its file, NULL without one */
int Vita_CardDescribe(int port, const char* name, VitaCardSave* save); /* 1: a valid save */
void Vita_CardDescribeGame(VitaCardSave* save); /* the game in progress, as a save */
/* the automatic save's slot (vita_autosave.c) */
int Vita_CardAutoSave(void);
int Vita_CardIsAutoSave(int port, const char* name);
/* 1 when the automatic save holds progress no other save has: no other game
 * save of its difficulty, on either card, nor other (NULL: none), has played
 * as long. autosave: its description. */
int Vita_CardAutoSaveAhead(const VitaCardSave* other, VitaCardSave* autosave);
void Vita_CardSaveText(const VitaCardSave* save, char* text, unsigned int size);
int Vita_CardContinueInfo(char* text, unsigned int size);
int Vita_CardPrepareContinue(const char* path);
void Vita_CardCancelContinue(void);
int Vita_CardHasContinue(void);
int Vita_CardTestRoot(void);

/* vita_livearea.c: the LiveArea's Continue item shown only with a save to
 * continue (the game rewrites that frame of its LiveArea) */
void Vita_LiveAreaSyncContinue(void);

/* vita_autosave.c: the automatic save at each area entered (--vita-autosave).
 * Starting a new game or loading another save, with the feature on, and
 * turning it on, ask first when the automatic save holds progress no other
 * save has (Vita_CardAutoSaveAhead): the question's answers are */
enum { VITA_AUTOSAVE_KEEP_ON, VITA_AUTOSAVE_TURN_OFF, VITA_AUTOSAVE_CANCEL };
extern int vita_autosave; /* vita_settings.c: the setting */
void Vita_AutosaveSession(void); /* a game started or loaded */
void Vita_AutosaveFrame(void);   /* every frame out of the pause screen */
void Vita_AutosaveTurnOff(void); /* off, and written to args.txt */
/* 1 with the question open (its answer: Vita_AskResult), 0 when nothing
 * needs asking: the title's NEW GAME at that difficulty, loading that save
 * (from the pause menu or the game's list), turning the feature on in game */
int Vita_AutosaveAskNewGame(int level);
int Vita_AutosaveAskLoad(int port, const char* name, int in_pause);
int Vita_AutosaveAskTurnOn(void);
/* the options menu: 1 when turning the feature on asks first, with the
 * automatic save described ("Cell · 01:19 · Normal") */
int Vita_AutosaveAheadText(char* text, unsigned int size);

/* vita_pause.c: the automatic save's question over the game's menus (the
 * pause screen, the title screen, the game's load list) and a short notice */
enum { VITA_ASK_NEW_GAME, VITA_ASK_LOAD, VITA_ASK_TURN_ON };
void Vita_AskOpen(int kind, const VitaCardSave* autosave, const VitaCardSave* other, int in_pause);
int Vita_AskResult(void); /* -1 while open, then its answer (VITA_AUTOSAVE_KEEP_ON...) */
void Vita_AskClose(void);
void Vita_Notice(const char* title, const char* text);
/* Continue's save needs Disc 2, which is not there: said on the title screen */
void Vita_NoticeDiscTwo(void);

/* vita_texture_correction.c: RE:INTEGRAL's precise geometry as set up last
 * (MgsTextureCorrectionConfigure: at start, or by the pause menu's settings) */
void Vita_GeometryGet(int* textures, int* precision);
/* faces collapsing to a line in whole pixels, with subpixel geometry: 0
 * culled as on the PS1, 1 drawn on Snake, 2 on Snake and the other
 * characters, 3 everywhere */
extern int vita_geometry_thin_faces;

/* vita_main.c: light threads may move to the system's core (core 3), which
 * the kernel grants a game only with the CapUnlocker plugin; vita_log.c */
extern int vita_core3;
int Vita_LogSetCores(int mask); /* the old mask, or a negative error */
int Vita_LogAsync(void);        /* 1: the writer thread runs */
/* vita_profile.c: ux0:data/mgs/cmd.txt read on the log writer's thread, its
 * commands run on the game thread */
void Vita_CommandsPoll(void);

#endif
