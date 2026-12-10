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

/* vita_menu.c: the options menu, opened by the LiveArea's Options item
 * (psla:-options). Vita_OptionsMenu writes args.txt and returns 1 to start
 * the game, 0 to go back to the LiveArea. */
int Vita_OptionsRequested(void);
int Vita_OptionsMenu(void);

#endif
