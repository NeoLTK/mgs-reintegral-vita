/* Entry points the Vita port layer shares between its files. */
#ifndef VITA_PORT_H
#define VITA_PORT_H

/* Where everything the port reads and writes lives on the memory card. */
#define VITA_DATA_DIR "ux0:data/mgs"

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
 * load, and of the options menu's Continue */
enum {
    VITA_CARD_DONE = 1,        /* saved, or loading */
    VITA_CARD_NOT_HERE = 0,    /* no save now: a stage change, a demo, a game over */
    VITA_CARD_FULL = -1,       /* no free block and no current save to replace */
    VITA_CARD_ERROR = -2,      /* the card failed */
    VITA_CARD_NONE = -3,       /* no current save to load */
    VITA_CARD_OTHER_GAME = -4, /* a save of another difficulty or costume */
};
void Vita_CardSetRoot(const char* root); /* --vita-card-root=DIR, for tests */
int Vita_CardQuickSave(void);
int Vita_CardQuickLoad(void);
int Vita_CardContinueInfo(char* text, unsigned int size);
int Vita_CardPrepareContinue(const char* path);
void Vita_CardCancelContinue(void);
int Vita_CardHasContinue(void);
int Vita_CardTestRoot(void);

/* vita_livearea.c: the LiveArea's Continue item shown only with a save to
 * continue (the game rewrites that frame of its LiveArea) */
void Vita_LiveAreaSyncContinue(void);

#endif
