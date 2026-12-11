/* The LiveArea's Continue item (frame2 of the template) shows only when there
 * is a save to continue: the game rewrites that frame itself through the
 * system's LiveArea service (sceLiveAreaUpdateFrameSync), with the frame of
 * its own installed template to show it, empty to hide it. The frame's
 * userdata keeps the state it was given ("continue:1" or "continue:0"), so it
 * is rewritten only when the state changes; the template's own frame, which
 * has none, counts as shown. This runs at start and after each save: saves
 * erased outside the game keep Continue shown until the game's next start
 * (Continue then starts the game as usual).
 *
 * Tests on a card of their own (--vita-card-root) leave the LiveArea alone,
 * unless --vita-test-livearea. */

#include <psp2/livearea.h>
#include <psp2/sysmodule.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "vita_port.h"

#define TEMPLATE_PATH "app0:sce_sys/livearea/contents/template.xml"
#define CONTENTS_PATH "app0:sce_sys/livearea/contents"
#define FRAME_ID "frame2"

int vita_test_livearea; /* --vita-test-livearea (vita_main.c) */

/* the template's frame2 element, its opening tag given a revision and the
 * userdata; 0 without one */
static int TemplateFrame(char* out, size_t size, const char* userdata) {
    static char text[8192];
    const char *start, *tag_end, *end;
    FILE* file = fopen(TEMPLATE_PATH, "rb");
    size_t bytes;
    int written;
    if (!file) {
        return 0;
    }
    bytes = fread(text, 1, sizeof(text) - 1, file);
    fclose(file);
    text[bytes] = 0;
    start = strstr(text, "<frame id=\"" FRAME_ID "\"");
    tag_end = start ? strchr(start, '>') : NULL;
    end = start ? strstr(start, "</frame>") : NULL;
    if (!start || !tag_end || !end || tag_end > end) {
        return 0;
    }
    end += strlen("</frame>");
    written = snprintf(out, size, "%.*s rev=\"%lld\" userdata=\"%s\"%.*s", (int)(tag_end - start),
                       start, (long long)time(NULL), userdata, (int)(end - tag_end), tag_end);
    return written > 0 && (size_t)written < size;
}

void Vita_LiveAreaSyncContinue(void) {
    static int loaded = -1;
    char userdata[64] = "", frame[4096];
    int want, shown, result;
    if (Vita_CardTestRoot() && !vita_test_livearea) {
        return;
    }
    if (loaded < 0) {
        loaded = sceSysmoduleLoadModule(SCE_SYSMODULE_LIVEAREA) >= 0;
        if (!loaded) {
            printf("[livearea] the LiveArea module is not available\n");
        }
    }
    if (!loaded) {
        return;
    }
    want = Vita_CardHasContinue();
    if (sceLiveAreaGetFrameUserData(FRAME_ID, userdata, sizeof(userdata)) < 0) {
        userdata[0] = 0;
    }
    shown = strcmp(userdata, "continue:0") != 0;
    if (shown == want) {
        return;
    }
    if (want) {
        if (!TemplateFrame(frame, sizeof(frame), "continue:1")) {
            printf("[livearea] no " FRAME_ID " in " TEMPLATE_PATH "\n");
            return;
        }
    } else {
        snprintf(frame, sizeof(frame),
                 "<frame id=\"" FRAME_ID "\" rev=\"%lld\" userdata=\"continue:0\"></frame>",
                 (long long)time(NULL));
    }
    result = sceLiveAreaUpdateFrameSync("01.00", frame, -1, CONTENTS_PATH,
                                        SCE_LIVEAREA_TARGET_TYPE_NORMAL);
    printf("[livearea] Continue %s: 0x%08X\n", want ? "shown" : "hidden", (unsigned)result);
}
