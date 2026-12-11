/* The memory card side of the pause menu's quick save and quick load
 * (vita_pause.c) and of the options menu's Continue (vita_menu.c).
 *
 * A quick save is a save of the game's own, built as a Codec save would be
 * (menu/datasave.c Vita_MakeGameSave): the game's load menu lists it with the
 * others. It replaces the current save, the last one loaded or written in the
 * game being played, from the game's menus or from the pause menu; a new
 * game has none, so its first quick save adds an entry. A save's file name
 * holds its play time: replacing is writing the new file and erasing the old
 * one, in that order when the card has room for both, the other way round on
 * a full card, as the game's own overwrite does. The quick load loads the
 * current save.
 *
 * The last save used, loaded or written, is also kept in lastsave.txt beside
 * the card directories (without it, the newest save on the cards): the
 * LiveArea's Continue and the options menu's boot it with RE:INTEGRAL's
 * --load-checkpoint, after which it is the current save.
 *
 * --vita-card-root=DIR puts the card directories and lastsave.txt under DIR
 * instead of ux0:data/mgs, for tests that leave the player's saves alone.
 *
 * The card's files go through PSY-Z (vita_file.c), as the game's own do: the
 * same names on disk and the same 15 blocks. The game's card task and the
 * pause menu run as fibers of one thread, so nothing here needs a lock. */

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <kernel.h> /* PSY-Z: struct DIRENTRY */
#include "vita_port.h"

/* PSY-Z (vita_file.c, psyz.c), and PSY-Q's open flags */
int psyz_open(const char* devname, int flags);
int psyz_close(int fd);
long psyz_read(long fd, void* buffer, long bytes);
int psyz_write(int fd, char* buffer, int bytes);
long my_erase(char* path);
struct DIRENTRY* my_firstfile(char* path, struct DIRENTRY* entry);
struct DIRENTRY* my_nextfile(struct DIRENTRY* entry);
void Psyz_AdjustPath(char* dst, const char* src, int maxlen);
void Psyz_AdjustPathCB(int (*callback)(char* dst, const char* src, int maxlen));
#define CARD_FREAD 0x0001
#define CARD_FWRITE 0x0002
#define CARD_FCREAT 0x0200

/* the game (main/main.c, menu/datasave.c, game/gamed.c) */
extern const char* MGS_MemoryCardName; /* "BISLPM-86247": a save's name starts with it */
int Vita_MakeGameSave(char* buffer, char* name, const char* taken, int count);
int Vita_GameSaveReady(void);
int Vita_GameLoad(char* save_file);

enum {
    BLOCK = 8192,   /* a card block; a game save takes one */
    BLOCKS = 15,    /* per card */
    NAME_MAX = 20,  /* a card file name */
    SAVE_DATA = 256, /* the SAVE_FILE in a save, after its header and icon */
    SAVE_SIZE = 0xA40,
};

static char card_root[128]; /* empty: the card directories in ux0:data/mgs */
static int current_port = -1;
static char current_name[NAME_MAX + 1];
static int continue_port = -1;
static char continue_name[NAME_MAX + 1];
static char block[BLOCK];

/* ===== the card's files ===== */

/* "buXX:name", as the game's memcard.c names them */
static void CardPath(char* out, size_t size, int port, const char* name) {
    snprintf(out, size, "bu%02x:%s", port * 16, name);
}

/* --vita-card-root: PSY-Z's card paths ("bu00/name") moved under the root */
static int RootedCardPath(char* dst, const char* src, int maxlen) {
    static int inside;
    char inner[256], directory[200];
    int n;
    if (inside || !card_root[0] || strlen(src) < 5 || src[0] != 'b' || src[1] != 'u' ||
        src[4] != ':') {
        return -1;
    }
    inside = 1;
    Psyz_AdjustPath(inner, src, sizeof(inner)); /* the name encoded as usual */
    inside = 0;
    n = inner[0] ? snprintf(dst, maxlen, "%s/%s", card_root, inner) : -1;
    if (n < 0 || n >= maxlen) {
        dst[0] = 0;
        return 0;
    }
    snprintf(directory, sizeof(directory), "%s/%.4s", card_root, inner);
    mkdir(directory, 0777);
    return n;
}

void Vita_CardSetRoot(const char* root) {
    if (!root || !root[0] || strlen(root) >= sizeof(card_root)) {
        return;
    }
    snprintf(card_root, sizeof(card_root), "%s", root);
    mkdir(card_root, 0777);
    Psyz_AdjustPathCB(RootedCardPath);
    printf("[card] memory cards under %s\n", card_root);
}

/* the names of the files on a card (in taken) and the blocks they use; -1
 * when it holds more files than a card can */
static int ListCard(int port, char taken[][NAME_MAX + 1], int* blocks) {
    struct DIRENTRY entry;
    char path[16];
    int count = 0;
    *blocks = 0;
    CardPath(path, sizeof(path), port, "*");
    if (my_firstfile(path, &entry)) {
        do {
            if (count == BLOCKS) {
                return -1;
            }
            memcpy(taken[count], entry.name, NAME_MAX);
            taken[count][NAME_MAX] = 0;
            *blocks += (entry.size + BLOCK - 1) / BLOCK;
            ++count;
        } while (my_nextfile(&entry));
    }
    return count;
}

/* a new one-block save, written whole; 0 leaves nothing behind */
static int WriteCard(int port, const char* name, char* data) {
    char path[32];
    int fd, written;
    CardPath(path, sizeof(path), port, name);
    fd = psyz_open(path, (1 << 16) | CARD_FCREAT); /* takes the block */
    if (fd < 0) {
        return 0;
    }
    psyz_close(fd);
    fd = psyz_open(path, CARD_FWRITE);
    written = fd >= 0 ? psyz_write(fd, data, BLOCK) : -1;
    if (fd >= 0) {
        psyz_close(fd);
    }
    if (written != BLOCK) {
        my_erase(path);
        return 0;
    }
    return 1;
}

/* 1 read, 0 unreadable, -1 no such file */
static int ReadCard(int port, const char* name, char* data) {
    char path[32];
    int fd;
    long bytes;
    CardPath(path, sizeof(path), port, name);
    fd = psyz_open(path, CARD_FREAD);
    if (fd < 0) {
        return -1;
    }
    bytes = psyz_read(fd, data, BLOCK);
    psyz_close(fd);
    return bytes == BLOCK;
}

static int EraseCard(int port, const char* name) {
    char path[32];
    CardPath(path, sizeof(path), port, name);
    return my_erase(path) != 0;
}

/* ===== the current save and the last one used ===== */

static void LastSavePath(char* out, size_t size) {
    snprintf(out, size, "%s/lastsave.txt", card_root[0] ? card_root : VITA_DATA_DIR);
}

/* the last save used: 1 with its port and name */
static int LastSave(int* port, char* name) {
    char path[160], line[64];
    FILE* file;
    int read;
    LastSavePath(path, sizeof(path));
    file = fopen(path, "r");
    if (!file) {
        return 0;
    }
    read = fgets(line, sizeof(line), file) != NULL;
    fclose(file);
    line[read ? strcspn(line, "\r\n") : 0] = 0;
    if (strncmp(line, "bu", 2) != 0 || (line[2] != '0' && line[2] != '1') || line[3] != '0' ||
        line[4] != ':' || !line[5] || strlen(line + 5) > NAME_MAX) {
        return 0;
    }
    *port = line[2] - '0';
    strcpy(name, line + 5);
    return 1;
}

/* without lastsave.txt (cards from before it, or its save erased): the game
 * save whose file is the newest, on either card */
static int NewestSave(int* port, char* name) {
    struct DIRENTRY entry;
    char pattern[16], device[32], path[300];
    size_t prefix = strlen(MGS_MemoryCardName);
    time_t newest = 0;
    int found = 0;
    for (int p = 0; p < 2; ++p) {
        CardPath(pattern, sizeof(pattern), p, "*");
        if (!my_firstfile(pattern, &entry)) {
            continue;
        }
        do {
            char decoded[NAME_MAX + 1];
            struct stat status;
            memcpy(decoded, entry.name, NAME_MAX);
            decoded[NAME_MAX] = 0;
            if (strncmp(decoded, MGS_MemoryCardName, prefix) != 0 || decoded[prefix] != 'G') {
                continue; /* not a game save */
            }
            CardPath(device, sizeof(device), p, decoded);
            Psyz_AdjustPath(path, device, sizeof(path));
            if (path[0] && stat(path, &status) == 0 && (!found || status.st_mtime > newest)) {
                newest = status.st_mtime;
                *port = p;
                strcpy(name, decoded);
                found = 1;
            }
        } while (my_nextfile(&entry));
    }
    return found;
}

/* the save Continue resumes */
static int ContinueSave(int* port, char* name) {
    return LastSave(port, name) || NewestSave(port, name);
}

static void SetCurrent(int port, const char* name, int last_used) {
    current_port = port;
    snprintf(current_name, sizeof(current_name), "%s", name);
    printf("[card] current save: bu%02x:%s\n", port * 16, name);
    if (last_used) {
        char path[160];
        FILE* file;
        LastSavePath(path, sizeof(path));
        file = fopen(path, "w");
        if (!file || fprintf(file, "bu%02x:%s\n", port * 16, name) < 0) {
            printf("[card] cannot write %s\n", path);
        }
        if (file) {
            fclose(file);
        }
    }
}

static void ForgetCurrent(void) {
    current_port = -1;
    current_name[0] = 0;
}

/* the game's own menus (menu/datasave.c); a first save shows the LiveArea's
 * Continue */
void Vita_CardWritten(int port, const char* name) {
    SetCurrent(port, name, 1);
    Vita_LiveAreaSyncContinue();
}

void Vita_CardLoaded(int port, const char* name) {
    SetCurrent(port, name, 1);
}

/* the game's overwrite erases the save first: if it was the current save, a
 * failed write leaves none, and no last save for Continue */
void Vita_CardErased(int port, const char* name) {
    int last_port;
    char last_name[NAME_MAX + 1];
    if (port == current_port && strcmp(name, current_name) == 0) {
        ForgetCurrent();
    }
    if (LastSave(&last_port, last_name) && last_port == port && strcmp(last_name, name) == 0) {
        char path[160];
        LastSavePath(path, sizeof(path));
        remove(path);
    }
}

/* game/script.c: the game's variables cleared, a new game */
void Vita_CardNewGame(void) {
    if (current_port >= 0) {
        printf("[card] new game: no current save\n");
    }
    ForgetCurrent();
}

/* game/script.c: the checkpoint booted, the save Continue prepared */
void Vita_CardContinued(void) {
    if (continue_port >= 0) {
        SetCurrent(continue_port, continue_name, 0);
        continue_port = -1;
    }
}

/* ===== the pause menu ===== */

int Vita_CardQuickSave(void) {
    static char taken[BLOCKS][NAME_MAX + 1];
    char name[NAME_MAX + 1], old[NAME_MAX + 1];
    int port = current_port >= 0 ? current_port : 0;
    int count, blocks, replace = 0, erased = 0;
    snprintf(old, sizeof(old), "%s", current_name);
    if (!Vita_GameSaveReady()) {
        return VITA_CARD_NOT_HERE;
    }
    count = ListCard(port, taken, &blocks);
    if (count < 0) {
        printf("[card] quick save: bu%02x holds more files than a card\n", port * 16);
        return VITA_CARD_ERROR;
    }
    for (int i = 0; i < count; ++i) {
        replace |= current_port == port && strcmp(taken[i], current_name) == 0;
    }
    if (blocks >= BLOCKS && !replace) {
        return VITA_CARD_FULL;
    }
    if (!Vita_MakeGameSave(block, name, taken[0], count)) {
        return VITA_CARD_NOT_HERE;
    }
    if (blocks >= BLOCKS) {
        if (!EraseCard(port, old)) {
            printf("[card] quick save: cannot erase bu%02x:%s\n", port * 16, old);
            return VITA_CARD_ERROR;
        }
        erased = 1;
        ForgetCurrent();
    }
    if (!WriteCard(port, name, block)) {
        printf("[card] quick save: cannot write bu%02x:%s\n", port * 16, name);
        return VITA_CARD_ERROR;
    }
    if (replace && !erased && !EraseCard(port, old)) {
        printf("[card] quick save: the replaced bu%02x:%s stays\n", port * 16, old);
    }
    printf("[card] quick save: bu%02x:%s%s%s\n", port * 16, name, replace ? " replaces " : "",
           replace ? old : " (a new entry)");
    SetCurrent(port, name, 1);
    Vita_LiveAreaSyncContinue();
    return VITA_CARD_DONE;
}

int Vita_CardQuickLoad(void) {
    int result;
    if (current_port < 0) {
        return VITA_CARD_NONE;
    }
    result = ReadCard(current_port, current_name, block);
    if (result < 0) {
        printf("[card] quick load: bu%02x:%s is gone\n", current_port * 16, current_name);
        ForgetCurrent();
        return VITA_CARD_NONE;
    }
    if (!result || block[0] != 'S' || block[1] != 'C') {
        return VITA_CARD_ERROR;
    }
    result = Vita_GameLoad(block + SAVE_DATA);
    if (result > 0) {
        printf("[card] quick load: bu%02x:%s\n", current_port * 16, current_name);
    }
    return result > 0 ? VITA_CARD_DONE : result < 0 ? VITA_CARD_OTHER_GAME : VITA_CARD_ERROR;
}

/* ===== Continue ===== */

/* the game's save checksum (libgcl/variable.c crc32) */
static uint32_t SaveChecksum(const unsigned char* data, int length) {
    uint32_t crc = 0xFFFFFFFFu;
    while (length-- > 0) {
        crc ^= *data++;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

/* the disc (1 or 2) of a valid game save read in block, 0 if invalid */
static int ValidSave(void) {
    const unsigned char* file = (const unsigned char*)block + SAVE_DATA;
    uint32_t size, checksum, version, version2;
    short disc;
    if (block[0] != 'S' || block[1] != 'C') {
        return 0;
    }
    memcpy(&size, file, 4);
    memcpy(&checksum, file + 4, 4);
    memcpy(&version, file + 8, 4);
    memcpy(&version2, file + 12, 4);
    memcpy(&disc, file + 64 + 2 * 4, 2); /* the link variables, GM_Disk */
    if (size != SAVE_SIZE || version != 0x60 || version2 != 0x800 ||
        checksum != SaveChecksum(file + 8, SAVE_SIZE - 8) || (disc != 1 && disc != 2)) {
        return 0;
    }
    return disc;
}

/* "MGS∫［ＮＭ］　００：１２　Ｈｅｌｉｐｏｒｔ": the title of a save, full-width
 * Shift-JIS, read back in ASCII as "Heliport · 00:12 · Normal" */
static void DescribeSave(char* out, size_t size) {
    static const char* const levels[][2] = {
        {"VE", "Very Easy"}, {"EZ", "Easy"}, {"NM", "Normal"}, {"HD", "Hard"}, {"EX", "Extreme"},
    };
    const unsigned char* s = (const unsigned char*)block + 4;
    char ascii[64], level[8] = "", play_time[8] = "";
    const char *place, *bracket, *level_name = "";
    size_t n = 0;
    for (int i = 0; i + 1 < 64 && s[i] && n + 1 < sizeof(ascii); i += 2) {
        unsigned lead = s[i], trail = s[i + 1];
        char c = 0;
        if (lead == 0x82 && trail >= 0x4F && trail <= 0x58) {
            c = (char)('0' + trail - 0x4F);
        } else if (lead == 0x82 && trail >= 0x60 && trail <= 0x79) {
            c = (char)('A' + trail - 0x60);
        } else if (lead == 0x82 && trail >= 0x81 && trail <= 0x9A) {
            c = (char)('a' + trail - 0x81);
        } else if (lead == 0x81) {
            c = trail == 0x40 ? ' ' : trail == 0x46 ? ':' : trail == 0x44 ? '.' : trail == 0x5E ? '/'
                : trail == 0x6D ? '[' : trail == 0x6E ? ']' : 0;
        }
        if (c) {
            ascii[n++] = c;
        }
    }
    ascii[n] = 0;
    /* "MGS[NM] 00:12 Heliport" */
    bracket = strchr(ascii, ']');
    if (bracket && bracket - ascii >= 3 && bracket[-3] == '[') {
        memcpy(level, bracket - 2, 2);
        level[2] = 0;
    }
    place = bracket ? bracket + 1 : ascii;
    while (*place == ' ') {
        ++place;
    }
    if (strlen(place) >= 5 && place[2] == ':') {
        memcpy(play_time, place, 5);
        play_time[5] = 0;
        place += 5;
    }
    while (*place == ' ') {
        ++place;
    }
    for (size_t i = 0; i < sizeof(levels) / sizeof(levels[0]); ++i) {
        if (strcmp(level, levels[i][0]) == 0) {
            level_name = levels[i][1];
        }
    }
    snprintf(out, size, "%s%s%s%s%s", *place ? place : "Unknown area",
             play_time[0] ? " · " : "", play_time, level_name[0] ? " · " : "", level_name);
}

/* 1 when Continue has a save to start (vita_livearea.c) */
int Vita_CardHasContinue(void) {
    int port;
    char name[NAME_MAX + 1];
    return ContinueSave(&port, name) && ReadCard(port, name, block) > 0 && ValidSave() != 0;
}

/* 1 when the cards are a test's own (--vita-card-root) */
int Vita_CardTestRoot(void) {
    return card_root[0] != 0;
}

/* The last save used, for the options menu: 1 with its description, 0
 * without one (none, gone or unreadable) */
int Vita_CardContinueInfo(char* text, unsigned int size) {
    int port;
    char name[NAME_MAX + 1];
    if (!ContinueSave(&port, name) || ReadCard(port, name, block) <= 0 || !ValidSave()) {
        return 0;
    }
    DescribeSave(text, size);
    return 1;
}

/* Writes the game data of the last save used to path, for RE:INTEGRAL's
 * --load-checkpoint, and keeps it as the save to make current once booted.
 * Returns its disc, 1 or 2, or 0 without a valid one. */
int Vita_CardPrepareContinue(const char* path) {
    int port, disc, written;
    char name[NAME_MAX + 1];
    FILE* file;
    if (!ContinueSave(&port, name) || ReadCard(port, name, block) <= 0 || !(disc = ValidSave())) {
        return 0;
    }
    file = fopen(path, "wb");
    if (!file) {
        return 0;
    }
    written = fwrite(block + SAVE_DATA, 1, SAVE_SIZE, file) == SAVE_SIZE;
    if (fclose(file) != 0 || !written) {
        remove(path);
        return 0;
    }
    continue_port = port;
    snprintf(continue_name, sizeof(continue_name), "%s", name);
    printf("[card] continue: bu%02x:%s\n", port * 16, name);
    return disc;
}

void Vita_CardCancelContinue(void) {
    continue_port = -1;
}
