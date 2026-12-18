/* GPU thread for the Vita port.
 *
 * The game's PS1 GPU queue runs on a thread of its own, on the third core,
 * while the game thread goes on with the next frame -- as on the PS1, where
 * the GPU draws a queue while the CPU builds the next ordering table. The game
 * thread used to do it all: game logic, SPU mixing, then 3 to 7 ms per frame
 * turning primitives into GXM draws, then waiting for the GPU at the present.
 *
 * The game thread only appends records to a ring buffer:
 *  - libgpu's addque2 (PutDrawEnv, LoadImage, StoreImage, MoveImage,
 *    ClearImage): the len bytes behind the first argument are copied, as the
 *    PS1 library does (a RECT or a packet on the caller's stack); LoadImage's
 *    pixels are copied too. StoreImage is answered from the game thread's
 *    copy of the VRAM when that knows the words (see below), otherwise it
 *    waits for its record: the game reads the pixels next.
 *  - DrawOTag: the ordering table and its packets are copied when it is
 *    called, as if the GPU read them at once. MGS draws a frame while the
 *    logic of the next one runs; on the PS1 the GPU is done within a few
 *    milliseconds, this thread may start the table a frame's present later,
 *    and the logic may rewrite the packets meanwhile: answering a Codec call
 *    remakes and refills packet memory (GV_SetPacketTempMemory), a primitive
 *    zeroed under the walk gave a null link and a crash (2026-12-10).
 *    RE:INTEGRAL's projected geometry (--geometry-precision,
 *    --texture-correction) is looked up at the same time: the game's table
 *    is keyed by the address of each vertex's XY word in its packet memory,
 *    which this thread never sees, and it is rebuilt for the next frame
 *    while this thread draws. Each copied polygon packet carries the float
 *    X, Y and camera depth of its vertices when the game has them.
 *  - DrawPrim's words, GP1 commands, renderer calls (frame transform,
 *    presentation, debug commands) as closures with copied arguments.
 *  - the presentation of each VSync(0); the game may be one frame ahead.
 * DrawSync(0) returns at once (see the copy of the VRAM); DrawSync(1) returns
 * how many records are pending (MGS polls it in its VSync callback to pace
 * its frames).
 *
 * GXM is initialised on the game thread before the GPU thread starts, and
 * only the GPU thread uses it from then on. */

#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/threadmgr/lw_cond.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psyz/audio.h>
#include "vita_gpu_thread.h"
#include "vita_profile.h"

typedef unsigned long u_long;
typedef unsigned int u32;
typedef int s32;

/* hooks defined in PSY-Z's libgpu.c (Vita port patch) */
extern int (*Psyz_GpuHookAddque2)(int (*exec)(u_long, u_long), u_long p1, int len, u_long p2,
                                  int kind);
extern int (*Psyz_GpuHookCwb)(u32* data, s32 n);
extern int (*Psyz_GpuHookCtl)(unsigned int cmd);
extern int (*Psyz_GpuHookSync)(int mode, int* result);

extern bool InitPlatform(void);
extern int Draw_PushPrim(u_long* packets, int max_len);
extern void Psyz_GpuDisplayCommand(unsigned int cmd);
extern void Psyz_GpuDispatchPackets(u_long* packets, int len);
/* the GXM renderer: the geometry of the packet dispatched next (weak: the
 * software renderer has none) */
extern void Vita_RenderPacketGeometry(const void* packet, const float* vertices,
                                      unsigned count) __attribute__((weak));

enum { R_WRAP, R_ADDQUE, R_CWB, R_CTL, R_CALL, R_PRESENT, R_OT };

typedef struct {
    uint32_t size; /* the whole record, header included, a multiple of 8 */
    uint32_t type;
} Header;

typedef struct {
    Header h;
    int (*exec)(u_long, u_long);
    u_long p1, p2;
    int32_t len;    /* bytes of p1 copied after this struct (0: p1 as is) */
    int32_t pixels; /* LoadImage: bytes of pixels copied after them */
} AddqueRecord;

typedef struct {
    Header h;
    int32_t n; /* words after this struct */
    int32_t pad;
} CwbRecord;

typedef struct {
    Header h;
    uint32_t cmd;
    uint32_t pad;
} CtlRecord;

typedef struct {
    Header h;
    void (*fn)(void*);
    uint32_t size; /* argument bytes after this struct */
} CallRecord;

/* a copied ordering table: after this struct, for each packet, its length in
 * words (bits 0-23) then its words. Bits 24-26 of the length: the number of
 * projected vertices that follow the words, 3 floats each (x, y, depth), for
 * a packet that starts with a polygon the game has geometry for. */
typedef struct {
    Header h;
    uint32_t words;
    uint32_t pad;
} OtRecord;
#define OT_LEN_MASK 0x00FFFFFFu
#define OT_GEOM_SHIFT 24

/* an ordering table node as PSY-Z lays it out (P_TAG with __psyz): a full
 * pointer to the next node (OT_END at the end), the packet's length in
 * words, then the packet */
typedef struct {
    uint32_t next;
    uint32_t len;
    uint32_t code[];
} OtNode;
#define OT_END 0xFFFFFFu
#define OT_MAX_NODES (1u << 18)
#define OT_MAX_PACKET 4096u

#define RING_SIZE (8u << 20)
#define ALIGN8(n) (((uint32_t)(n) + 7u) & ~7u)

static uint8_t* ring;
static volatile uint32_t head, tail; /* bytes published and consumed */
static volatile uint32_t records_in, records_done, presents_in, presents_done;
/* drawing records only (addque2, DrawPrim, GP1): what DrawSync(1) reports, not
 * the presentation nor renderer settings */
static volatile uint32_t draws_in, draws_done;
static SceKernelLwMutexWork mutex;
static SceKernelLwCondWork cond_work, cond_done;
static SceUID thread = -1;
static volatile SceUID render_tid = -1;
static bool installed, started, failed;

/* the game thread's copy of the VRAM (see that part below), allocated with
 * the ring */
#define VRAM_W 1024
#define VRAM_H 512
static uint16_t* vram_copy;

static bool OnRenderThread(void) { return started && sceKernelGetThreadId() == render_tid; }

/* --vita-test-gpu-delay: each copied table is drawn 12 ms late, while the
 * game logic of the next frame runs */
int vita_test_gpu_delay;

/* ----- the GPU thread ----- */

static void Execute(Header* h) {
    switch (h->type) {
    case R_ADDQUE: {
        AddqueRecord* r = (AddqueRecord*)h;
        uint8_t* data = (uint8_t*)(r + 1);
        u_long p1 = r->len > 0 ? (u_long)data : r->p1;
        u_long p2 = r->pixels > 0 ? (u_long)(data + ALIGN8(r->len)) : r->p2;
        r->exec(p1, p2);
        break;
    }
    case R_OT: {
        OtRecord* r = (OtRecord*)h;
        uint32_t *w = (uint32_t*)(r + 1), *end = w + r->words;
        if (vita_test_gpu_delay) {
            sceKernelDelayThread(12000);
        }
        while (w < end) {
            uint32_t len = *w & OT_LEN_MASK, count = *w >> OT_GEOM_SHIFT;
            w++;
            if (count) {
                Vita_RenderPacketGeometry(w, (const float*)(w + len), count);
                Psyz_GpuDispatchPackets((u_long*)w, (int)len);
                Vita_RenderPacketGeometry(NULL, NULL, 0);
            } else {
                Psyz_GpuDispatchPackets((u_long*)w, (int)len);
            }
            w += len + 3 * count;
        }
        break;
    }
    case R_CWB: {
        CwbRecord* r = (CwbRecord*)h;
        Draw_PushPrim((u_long*)(r + 1), r->n);
        break;
    }
    case R_CTL:
        Psyz_GpuDisplayCommand(((CtlRecord*)h)->cmd);
        break;
    case R_CALL:
    case R_PRESENT: {
        CallRecord* r = (CallRecord*)h;
        r->fn(r + 1);
        break;
    }
    }
}

/* the thread's time, in microseconds: waiting for records, running
 * presentations, running everything else (read by the stats report, which
 * runs on this thread) */
static uint64_t time_idle, time_present, time_other;

void Vita_GpuThreadTakeTimes(uint64_t out[3]) {
    out[0] = time_idle;
    out[1] = time_present;
    out[2] = time_other;
    time_idle = time_present = time_other = 0;
}

static int GpuThreadMain(SceSize args, void* argp) {
    (void)args;
    (void)argp;
    for (;;) {
        Header* h;
        uint32_t size, type;
        uint64_t t0 = Vita_ProfileNow(), t1;
        sceKernelLockLwMutex(&mutex, 1, NULL);
        while (tail == head) {
            sceKernelWaitLwCond(&cond_work, NULL);
        }
        sceKernelUnlockLwMutex(&mutex, 1);
        __sync_synchronize(); /* the record before the index that published it */
        h = (Header*)(ring + tail % RING_SIZE);
        size = h->size;
        type = h->type;
        t1 = Vita_ProfileNow();
        time_idle += t1 - t0;
        if (type != R_WRAP) {
            Execute(h);
        }
        if (type == R_PRESENT) {
            time_present += Vita_ProfileNow() - t1;
        } else {
            time_other += Vita_ProfileNow() - t1;
        }
        sceKernelLockLwMutex(&mutex, 1, NULL);
        tail += size;
        if (type != R_WRAP) {
            records_done++;
            if (type == R_PRESENT) {
                presents_done++;
            } else if (type != R_CALL) {
                draws_done++;
            }
        }
        sceKernelSignalLwCondAll(&cond_done);
        sceKernelUnlockLwMutex(&mutex, 1);
    }
    return 0;
}

static bool Start(void) {
    int err;
    if (failed) {
        return false;
    }
    if (!InitPlatform()) {
        failed = true;
        return false;
    }
    ring = malloc(RING_SIZE);
    if (!ring) {
        printf("[gpu thread] no memory for the ring\n");
        failed = true;
        return false;
    }
    vram_copy = malloc(VRAM_W * VRAM_H * 2);
    if (!vram_copy) {
        printf("[gpu thread] no memory for the copy of the VRAM: StoreImage waits\n");
    }
    sceKernelCreateLwMutex(&mutex, "gpu_thread", 0, 0, NULL);
    sceKernelCreateLwCond(&cond_work, "gpu_work", 0, &mutex, NULL);
    sceKernelCreateLwCond(&cond_done, "gpu_done", 0, &mutex, NULL);
    thread = sceKernelCreateThread("gpu_thread", GpuThreadMain, 0x10000100, 256 * 1024, 0,
                                   SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (thread < 0) {
        printf("[gpu thread] sceKernelCreateThread 0x%08X\n", (unsigned)thread);
        failed = true;
        return false;
    }
    render_tid = thread;
    started = true;
    err = sceKernelStartThread(thread, 0, NULL);
    if (err < 0) {
        printf("[gpu thread] sceKernelStartThread 0x%08X\n", (unsigned)err);
        started = false;
        failed = true;
        return false;
    }
    printf("[gpu thread] started on the third core, %u KiB ring\n", RING_SIZE >> 10);
    return true;
}

/* ----- the game thread's side ----- */

/* the game thread forwards (and starts the thread) */
static bool Use(void) {
    if (!installed || failed) {
        return false;
    }
    if (started) {
        return sceKernelGetThreadId() != render_tid;
    }
    return Start();
}

/* room for one record (size a multiple of 8, at most half the ring) */
static uint8_t* Reserve(uint32_t size, uint32_t* advance) {
    for (;;) {
        uint32_t pos = head % RING_SIZE, to_end = RING_SIZE - pos;
        uint32_t need = size <= to_end ? size : to_end + size;
        if (RING_SIZE - (head - tail) >= need) {
            if (size <= to_end) {
                *advance = size;
                return ring + pos;
            }
            /* not enough before the end: a wrap record, then the start */
            ((Header*)(ring + pos))->size = to_end;
            ((Header*)(ring + pos))->type = R_WRAP;
            *advance = need;
            return ring;
        }
        sceKernelLockLwMutex(&mutex, 1, NULL);
        while (RING_SIZE - (head - tail) < need) {
            sceKernelWaitLwCond(&cond_done, NULL);
        }
        sceKernelUnlockLwMutex(&mutex, 1);
    }
}

/* publishes the record; returns its number (records_done reaches it once it
 * ran) */
static uint32_t Publish(uint32_t advance, int type) {
    uint32_t number;
    __sync_synchronize(); /* the record before the index that publishes it */
    sceKernelLockLwMutex(&mutex, 1, NULL);
    head += advance;
    number = ++records_in;
    if (type == R_PRESENT) {
        presents_in++;
    } else if (type != R_CALL) {
        draws_in++;
    }
    sceKernelSignalLwCond(&cond_work);
    sceKernelUnlockLwMutex(&mutex, 1);
    return number;
}

static void WaitRecords(uint32_t number) {
    sceKernelLockLwMutex(&mutex, 1, NULL);
    while ((int32_t)(records_done - number) < 0) {
        sceKernelWaitLwCond(&cond_done, NULL);
    }
    sceKernelUnlockLwMutex(&mutex, 1);
}

/* While the game thread waits here for the render thread (a slow GPU frame
 * holds it 40 ms and more), the audio queue must not run dry: the SPU is
 * serviced every few milliseconds, as RE:INTEGRAL's Godot transport does
 * while it waits for its renderer. A presentation is a safe point for it:
 * the same place in the frame as the pump of VSync(0). */
static void WaitPresents(uint32_t number) {
    static bool servicing;
    sceKernelLockLwMutex(&mutex, 1, NULL);
    while ((int32_t)(presents_done - number) < 0) {
        SceUInt timeout = 4000;
        if (sceKernelWaitLwCond(&cond_done, &timeout) < 0 && !servicing &&
            (int32_t)(presents_done - number) < 0) {
            sceKernelUnlockLwMutex(&mutex, 1);
            servicing = true;
            Psyz_AudioPumpWait();
            servicing = false;
            sceKernelLockLwMutex(&mutex, 1, NULL);
        }
    }
    sceKernelUnlockLwMutex(&mutex, 1);
}

/* ----- the game thread's copy of the VRAM -----
 *
 * StoreImage waited for its record, so for everything queued before it: the
 * frame in flight and its presentation, which waits for the display while
 * the GPU is behind. MGS's palette effects (takabe/palette.c, goggle.c,
 * goggleir.c, sepia.c) read 30 rows of colour tables that way, two at a time,
 * with a DrawSync(0) on each side: each shell that burst in the tank fight
 * (s05a) held the game 30 to 40 ms.
 *
 * The game thread keeps a copy of the words whose value it knows: what
 * LoadImage wrote and StoreImage read, until a command may change them. It
 * follows the stream as the GPU thread will run it: a primitive draws within
 * the drawing area (GP0 E3h-E4h, which the renderer clips to), a fill (GP0
 * 02h, ClearImage) or a move (GP0 80h, MoveImage) writes its rectangle, and
 * LoadImage under the mask rules (GP0 E6h) depends on the words already
 * there. A StoreImage whose words are all known is answered from the copy,
 * with nothing queued; the others wait as before, and the copy learns their
 * words. The words are known by spans of 16 on a row.
 *
 * DrawSync(0) does not wait either: the game hands over copies of all it
 * queues (packets, LoadImage's pixels), and StoreImage orders itself.
 *
 * "vramcopy N" (debug command): 0 as before (StoreImage and DrawSync(0)
 * wait), 1 the copy answers (the default), 3 and each answer is checked
 * against the renderer's words, which the game then gets. The copy must
 * follow every way the renderer writes the VRAM: 3 tells on the console
 * whether it still does (330 answers, none differing, in the tank fight on
 * 2026-12-13), 0 whether a wrong picture comes from it. */

#define CLAMP_INT(v, lo, hi) ((v) < (lo) ? (lo) : (v) > (hi) ? (hi) : (v))

volatile int vita_vram_copy = 1;
static uint64_t vram_known[VRAM_H]; /* bit s of a row: its words 16s to 16s+15 */
/* the drawing area as the stream sets it (inclusive), from the renderer's
 * initial one */
static int area_x0, area_y0, area_x1 = VRAM_W - 1, area_y1 = VRAM_H - 1;
static bool area_forgotten; /* its words are unknown already */
static bool mask_rules;     /* GP0 E6h: set or check the mask bit */
/* for the report: StoreImage answered, waited for, differing from the
 * renderer ("vramcopy 3"), DrawSync(0) not waited for */
static unsigned copy_answers, copy_waits, copy_differ, copy_syncs, copy_differ_total;
static uint64_t copy_wait_us;

/* bits first to last (none when last < first) */
static uint64_t SpanBits(int first, int last) {
    if (first > last) {
        return 0;
    }
    return (last >= 63 ? ~0ull : (2ull << last) - 1) & ~((1ull << first) - 1);
}

static void ForgetAll(void) { memset(vram_known, 0, sizeof(vram_known)); }

/* the words of a rectangle may change (inclusive bounds, clamped) */
static void Forget(int x0, int y0, int x1, int y1) {
    uint64_t keep;
    x0 = x0 < 0 ? 0 : x0;
    y0 = y0 < 0 ? 0 : y0;
    x1 = x1 > VRAM_W - 1 ? VRAM_W - 1 : x1;
    y1 = y1 > VRAM_H - 1 ? VRAM_H - 1 : y1;
    if (x0 > x1 || y0 > y1) {
        return;
    }
    keep = ~SpanBits(x0 >> 4, x1 >> 4);
    for (int y = y0; y <= y1; ++y) {
        vram_known[y] &= keep;
    }
}

/* a rectangle as a RECT and GP0 02h give it */
static void ForgetRect(int x, int y, int w, int h) { Forget(x, y, x + w - 1, y + h - 1); }

/* GP0 80h: its destination (x and y, then w and h), clamped into the VRAM by
 * the renderer */
static void ForgetMove(uint32_t dst, uint32_t size) {
    ForgetRect(CLAMP_INT((int16_t)dst, 0, VRAM_W - 1), CLAMP_INT((int16_t)(dst >> 16), 0, VRAM_H - 1),
               (int16_t)size, (int16_t)(size >> 16));
}

/* what the next primitive may draw (an inverted area: its bounding box) */
static void ForgetArea(void) {
    Forget(area_x0 < area_x1 ? area_x0 : area_x1, area_y0 < area_y1 ? area_y0 : area_y1,
           area_x0 < area_x1 ? area_x1 : area_x0, area_y0 < area_y1 ? area_y1 : area_y0);
    area_forgotten = true;
}

/* the copy holds the words of a rectangle inside the VRAM: the spans it
 * covers whole are known (the others stay as they were) */
static void Learn(int x, int y, int w, int h) {
    uint64_t bits = SpanBits((x + 15) >> 4, ((x + w) >> 4) - 1);
    if (!bits) {
        return;
    }
    for (int row = y; row < y + h; ++row) {
        vram_known[row] |= bits;
    }
    area_forgotten = false; /* the next primitive may draw over them */
}

static bool Known(int x, int y, int w, int h) {
    uint64_t bits = SpanBits(x >> 4, (x + w - 1) >> 4);
    for (int row = y; row < y + h; ++row) {
        if ((vram_known[row] & bits) != bits) {
            return false;
        }
    }
    return true;
}

/* the words a primitive takes, as vita_render_gxm.c's DrawPrimitive reads
 * them: all of them, or what is left of the packet */
static int PrimitiveWords(uint32_t code, int left) {
    int textured = (code & 0x04) != 0, gouraud = (code & 0x10) != 0, words;
    if (!(code & 0x40)) {
        int count = (code & 0x08) ? 4 : 3;
        words = 1 + count * (1 + textured) + (count - 1) * gouraud;
    } else if (!(code & 0x20)) {
        int points = (int)((code >> 2) & 3) + 1, padding = points != 1;
        if (points == 1) {
            points = 2;
        }
        words = 1 + points + (points - 1) * gouraud + padding;
    } else {
        words = 2 + textured + ((code & 0x18) == 0);
    }
    return words < left ? words : left;
}

/* what the commands of a packet do to the VRAM, read as PSY-Z's
 * DispatchPackets runs them on the GPU thread (the words each takes
 * included; RE:INTEGRAL's GP0 F3h takes one) */
static void TrackPacket(const uint32_t* w, int len) {
    for (int i = 0; i < len;) {
        uint32_t op = w[i], code = op >> 24;
        if (code >= 0x20 && code < 0x80) {
            if (!area_forgotten) {
                ForgetArea();
            }
            i += PrimitiveWords(code, len - i);
            continue;
        }
        switch (code) {
        case 0x02: /* fill: its rectangle, whatever the drawing area */
            if (len - i < 3) {
                ForgetAll(); /* the GPU thread reads the words after the packet */
                return;
            }
            ForgetRect((int16_t)w[i + 1], (int16_t)(w[i + 1] >> 16), (int16_t)w[i + 2],
                       (int16_t)(w[i + 2] >> 16));
            i += 3;
            continue;
        case 0x80: /* move */
            if (len - i < 4) {
                ForgetAll();
                return;
            }
            ForgetMove(w[i + 2], w[i + 3]);
            i += 4;
            continue;
        case 0xA0: /* a CPU-to-VRAM transfer in a packet (PSY-Z does not run it) */
            ForgetAll();
            break;
        case 0xE3:
            area_x0 = (int)(op & 0x3FF);
            area_y0 = (int)((op >> 10) & 0x3FF);
            area_forgotten = false;
            break;
        case 0xE4:
            area_x1 = (int)(op & 0x3FF);
            area_y1 = (int)((op >> 10) & 0x3FF);
            area_forgotten = false;
            break;
        case 0xE6:
            mask_rules = (op & 3) != 0;
            break;
        default:
            break;
        }
        i++;
    }
}

/* DrawPrim's words (R_CWB): the renderer draws the first primitive
 * (DrawPrimitive goes by bits 5 and 6 of the code, whatever it is) */
static void TrackDrawPrim(uint32_t first) {
    if (((first >> 24) & 0x60) && !area_forgotten) {
        ForgetArea();
    }
}

/* a GP1 command: 00h is the renderer's Draw_Reset */
static void TrackDisplayCommand(uint32_t cmd) {
    if (((cmd >> 24) & 0x3F) == 0) {
        area_x0 = area_y0 = 0;
        area_x1 = VRAM_W - 1;
        area_y1 = VRAM_H - 1;
        area_forgotten = false;
        mask_rules = false;
    }
}

/* LoadImage, as the renderer writes it (clipped to the VRAM; under the mask
 * rules the result depends on the words there) */
static void TrackLoad(u_long p1, int len, u_long p2) {
    const int16_t* rect = (const int16_t*)p1;
    const uint16_t* in = (const uint16_t*)p2;
    int x, y, w, h;
    if (len < 8) {
        ForgetAll();
        return;
    }
    x = CLAMP_INT(rect[0], 0, VRAM_W);
    y = CLAMP_INT(rect[1], 0, VRAM_H);
    w = CLAMP_INT(rect[0] + rect[2], 0, VRAM_W) - x;
    h = CLAMP_INT(rect[1] + rect[3], 0, VRAM_H) - y;
    if (w <= 0 || h <= 0) {
        return;
    }
    if (!vram_copy || !in || mask_rules) {
        Forget(x, y, x + w - 1, y + h - 1);
        return;
    }
    for (int row = 0; row < h; ++row) {
        memcpy(vram_copy + (size_t)(y + row) * VRAM_W + x,
               in + (size_t)(row + y - rect[1]) * rect[2] + (x - rect[0]), (size_t)w * 2);
    }
    Learn(x, y, w, h);
}

/* ClearImage: PSY-Z's psyz_clr queues GP0 E6h 0 (no mask rules), then a fill
 * (addque2's only other caller) */
static void TrackClear(u_long p1, int len) {
    const int16_t* rect = (const int16_t*)p1;
    if (len < 8) {
        ForgetAll();
        return;
    }
    mask_rules = false;
    ForgetRect(rect[0], rect[1], rect[2], rect[3]);
}

/* the words a StoreImage that ran read, inside the VRAM */
static void LearnStored(const int16_t* rect, const uint16_t* words) {
    int x, y, w, h;
    if (!vram_copy || rect[2] <= 0 || rect[3] <= 0) {
        return;
    }
    x = CLAMP_INT(rect[0], 0, VRAM_W);
    y = CLAMP_INT(rect[1], 0, VRAM_H);
    w = CLAMP_INT(rect[0] + rect[2], 0, VRAM_W) - x;
    h = CLAMP_INT(rect[1] + rect[3], 0, VRAM_H) - y;
    if (w <= 0 || h <= 0) {
        return;
    }
    for (int row = 0; row < h; ++row) {
        memcpy(vram_copy + (size_t)(y + row) * VRAM_W + x,
               words + (size_t)(row + y - rect[1]) * rect[2] + (x - rect[0]), (size_t)w * 2);
    }
    Learn(x, y, w, h);
}

/* StoreImage from the copy when it knows every word (false: it does not) */
static bool StoreFromCopy(u_long p1, int len, u_long p2) {
    const int16_t* rect = (const int16_t*)p1;
    uint16_t* out = (uint16_t*)p2;
    int x, y, w, h;
    if (!(vita_vram_copy & 1) || !vram_copy || len < 8 || !out) {
        return false;
    }
    x = rect[0];
    y = rect[1];
    w = rect[2];
    h = rect[3];
    if (w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > VRAM_W || y + h > VRAM_H ||
        !Known(x, y, w, h)) {
        return false;
    }
    for (int row = 0; row < h; ++row) {
        memcpy(out + (size_t)row * w, vram_copy + (size_t)(y + row) * VRAM_W + x, (size_t)w * 2);
    }
    copy_answers++;
    return true;
}

void Vita_GpuThreadCopyReport(void) {
    if (!copy_answers && !copy_waits && !copy_syncs) {
        return;
    }
    printf("[vram copy] StoreImage: %u from the copy, %u waited for (%.1f ms), %u differed; "
           "DrawSync(0): %u not waited for\n",
           copy_answers, copy_waits, copy_wait_us / 1000.0, copy_differ, copy_syncs);
    copy_answers = copy_waits = copy_differ = copy_syncs = 0;
    copy_wait_us = 0;
}

/* a node the walk may follow: user memory is above 16 MiB on the Vita */
static bool NodeValid(const OtNode* n) { return (uintptr_t)n >= 0x01000000u; }

/* RE:INTEGRAL's projected geometry: its lookup (set by the renderer while an
 * option is on), and what the size walk of a table found, for the copy walk:
 * per node with geometry, the node's address, the vertex count, then x, y
 * and depth per vertex */
static PsyzGeometryCallback geometry_callback;
static uint32_t* geom_scratch;
static uint32_t geom_capacity; /* words */
/* the size walks' time with lookups, microseconds (read by the stats report) */
static uint64_t geom_lookup_us;

void Vita_GpuThreadSetGeometry(PsyzGeometryCallback callback) { geometry_callback = callback; }

uint64_t Vita_GpuThreadTakeGeometryTime(void) {
    return __atomic_exchange_n(&geom_lookup_us, 0, __ATOMIC_RELAXED);
}

static bool GeometryRoom(uint32_t used) {
    uint32_t capacity, *grown;
    if (geom_capacity - used >= 2 + 3 * 4) {
        return true;
    }
    capacity = geom_capacity ? geom_capacity * 2 : 16384;
    grown = realloc(geom_scratch, capacity * 4u);
    if (!grown) {
        return false; /* the rest of the table keeps its original geometry */
    }
    geom_scratch = grown;
    geom_capacity = capacity;
    return true;
}

/* the projected vertices of a packet that starts with a polygon (libdg gives
 * each model face a node of its own), looked up by the address of each XY
 * word in the game's packet, as RE:INTEGRAL's renderers do when a packet is
 * submitted. 0 unless the game has every vertex: a polygon is projected
 * whole or drawn as before. */
static uint32_t PacketGeometry(const OtNode* n, float* out) {
    uint32_t code = n->code[0] >> 24, count, stride;
    if (code < 0x20 || code >= 0x40) {
        return 0;
    }
    count = (code & 0x08) ? 4 : 3;
    stride = 1 + ((code & 0x04) != 0) + ((code & 0x10) != 0);
    if (n->len < 2 + (count - 1) * stride) {
        return 0;
    }
    for (uint32_t k = 0; k < count; ++k) {
        PsyzProjectedVertex v;
        if (!geometry_callback(&n->code[1 + k * stride], &v) || !(v.depth >= 1.0f) ||
            !isfinite(v.depth) || !isfinite(v.x) || !isfinite(v.y)) {
            return 0;
        }
        out[3 * k] = v.x;
        out[3 * k + 1] = v.y;
        out[3 * k + 2] = v.depth;
    }
    return count;
}

/* DrawOTag: the table and its packets into the ring (two walks: the size,
 * then the copy). A broken link ends the frame there, as a PS1 GPU would stop
 * (and MGS then reset it) instead of reading address 0. */
static void QueueOrderingTable(const OtNode* first) {
    static unsigned reports;
    const OtNode* n = first;
    uint32_t words = 0, nodes = 0, size, advance, copied = 0, *out, geom_used = 0;
    const uint32_t *g, *g_end;
    OtRecord* r;
    bool lookups = geometry_callback != NULL;
    uint64_t t0 = lookups ? Vita_ProfileNow() : 0;
    for (;;) {
        if (!NodeValid(n) || ++nodes > OT_MAX_NODES || n->len > OT_MAX_PACKET) {
            if (reports++ < 8) {
                printf("[gpu thread] broken ordering table at node %u (%p): rest of the frame "
                       "dropped\n", (unsigned)nodes, (const void*)n);
            }
            break;
        }
        if (n->len) {
            uint32_t count = 0;
            if (lookups && GeometryRoom(geom_used)) {
                count = PacketGeometry(n, (float*)(geom_scratch + geom_used + 2));
                if (count) {
                    geom_scratch[geom_used] = (uint32_t)(uintptr_t)n;
                    geom_scratch[geom_used + 1] = count;
                    geom_used += 2 + 3 * count;
                }
            }
            words += 1 + n->len + 3 * count;
        }
        if (n->next == OT_END) {
            break;
        }
        n = (const OtNode*)n->next;
    }
    if (lookups) {
        __atomic_fetch_add(&geom_lookup_us, Vita_ProfileNow() - t0, __ATOMIC_RELAXED);
    }
    size = ALIGN8(sizeof(OtRecord) + words * 4u);
    r = (OtRecord*)Reserve(size, &advance);
    r->h.size = size;
    r->h.type = R_OT;
    r->words = words;
    out = (uint32_t*)(r + 1);
    g = geom_scratch;
    g_end = geom_scratch + geom_used;
    for (n = first; copied < words; n = (const OtNode*)n->next) {
        if (n->len) {
            uint32_t count = g < g_end && g[0] == (uint32_t)(uintptr_t)n ? g[1] : 0;
            *out++ = n->len | count << OT_GEOM_SHIFT;
            memcpy(out, n->code, n->len * 4u);
            TrackPacket(n->code, (int)n->len);
            out += n->len;
            if (count) {
                memcpy(out, g + 2, count * 12u);
                out += 3 * count;
                g += 2 + 3 * count;
            }
            copied += 1 + n->len + 3 * count;
        }
    }
    Publish(advance, R_OT);
}

/* an addque2 record (the len bytes at p1 copied, and LoadImage's pixels);
 * returns its number */
static uint32_t QueueAddque(int (*exec)(u_long, u_long), u_long p1, int len, u_long p2,
                            uint32_t pixels) {
    uint32_t size = ALIGN8(sizeof(AddqueRecord) + ALIGN8(len) + pixels), advance;
    AddqueRecord* r = (AddqueRecord*)Reserve(size, &advance);
    r->h.size = size;
    r->h.type = R_ADDQUE;
    r->exec = exec;
    r->p1 = p1;
    r->p2 = p2;
    r->len = len;
    r->pixels = (int32_t)pixels;
    if (len > 0) {
        memcpy(r + 1, (const void*)p1, (size_t)len);
    }
    if (pixels) {
        memcpy((uint8_t*)(r + 1) + ALIGN8(len), (const void*)p2, pixels);
    }
    return Publish(advance, R_ADDQUE);
}

/* StoreImage run by the GPU thread: the game reads the pixels next */
static void StoreWaited(int (*exec)(u_long, u_long), u_long p1, int len, u_long p2) {
    uint64_t t0 = Vita_ProfileNow();
    WaitRecords(QueueAddque(exec, p1, len, p2, 0));
    copy_wait_us += Vita_ProfileNow() - t0;
    copy_waits++;
    if (len >= 8 && p2) {
        LearnStored((const int16_t*)p1, (const uint16_t*)p2);
    }
}

/* "vramcopy 3": the renderer's words for a StoreImage the copy answered; the
 * game gets them, and the first differences are logged */
static void CheckStore(int (*exec)(u_long, u_long), u_long p1, int len, u_long p2) {
    const int16_t* rect = (const int16_t*)p1;
    uint16_t* out = (uint16_t*)p2;
    size_t count = (size_t)rect[2] * (size_t)rect[3], differ = 0, first = 0;
    uint16_t* words = malloc(count * 2);
    if (!words) {
        return;
    }
    WaitRecords(QueueAddque(exec, p1, len, (u_long)words, 0));
    for (size_t i = count; i-- > 0;) {
        if (words[i] != out[i]) {
            differ++;
            first = i;
        }
    }
    if (differ) {
        copy_differ++;
        if (copy_differ_total++ < 16) {
            int fx = rect[0] + (int)(first % (size_t)rect[2]), fy = rect[1] + (int)(first / (size_t)rect[2]);
            printf("[vram copy] StoreImage %d,%d %dx%d: %u words differ, first at %d,%d: copy %04X, "
                   "renderer %04X\n",
                   rect[0], rect[1], rect[2], rect[3], (unsigned)differ, fx, fy, out[first],
                   words[first]);
        }
        memcpy(out, words, count * 2);
        LearnStored(rect, words);
    }
    free(words);
}

static int HookAddque2(int (*exec)(u_long, u_long), u_long p1, int len, u_long p2, int kind) {
    uint32_t pixels = 0;
    if (!Use()) {
        return 0;
    }
    if (kind == 3) {
        QueueOrderingTable((const OtNode*)p1);
        return 1;
    }
    if (len < 0) {
        len = 0;
    }
    if (kind == 2) {
        if (StoreFromCopy(p1, len, p2)) {
            if (vita_vram_copy & 2) {
                CheckStore(exec, p1, len, p2);
            }
        } else {
            StoreWaited(exec, p1, len, p2);
        }
        return 1;
    }
    if (kind == 1 && len >= 8 && p2) {
        const short* rect = (const short*)p1; /* RECT: x, y, w, h */
        if (rect[2] > 0 && rect[3] > 0) {
            pixels = (uint32_t)rect[2] * (uint32_t)rect[3] * 2u;
        }
    }
    QueueAddque(exec, p1, len, p2, pixels);
    if (kind == 1) {
        TrackLoad(p1, len, p2);
    } else {
        TrackClear(p1, len);
    }
    return 1;
}

static int HookCwb(u32* data, s32 n) {
    uint32_t size, advance;
    CwbRecord* r;
    if (!Use()) {
        return 0;
    }
    if (n <= 0) {
        return 1;
    }
    size = ALIGN8(sizeof(CwbRecord) + (uint32_t)n * 4u);
    r = (CwbRecord*)Reserve(size, &advance);
    r->h.size = size;
    r->h.type = R_CWB;
    r->n = n;
    memcpy(r + 1, data, (size_t)n * 4u);
    Publish(advance, R_CWB);
    TrackDrawPrim(data[0]);
    return 1;
}

static int HookCtl(unsigned int cmd) {
    uint32_t advance;
    CtlRecord* r;
    if (!Use()) {
        return 0;
    }
    r = (CtlRecord*)Reserve(sizeof(CtlRecord), &advance);
    r->h.size = sizeof(CtlRecord);
    r->h.type = R_CTL;
    r->cmd = cmd;
    Publish(advance, R_CTL);
    TrackDisplayCommand(cmd);
    return 1;
}

static int HookSync(int mode, int* result) {
    if (!Use()) {
        return 0;
    }
    if (mode == 0) {
        if (vita_vram_copy & 1) {
            copy_syncs++; /* see the copy of the VRAM */
        } else {
            WaitRecords(records_in);
        }
        *result = 0;
    } else {
        *result = (int)(draws_in - draws_done); /* drawing still queued */
    }
    return 1;
}

static uint32_t QueueCall(int type, void (*fn)(void*), const void* arg, uint32_t bytes) {
    uint32_t size = ALIGN8(sizeof(CallRecord) + bytes), advance;
    CallRecord* r = (CallRecord*)Reserve(size, &advance);
    r->h.size = size;
    r->h.type = (uint32_t)type;
    r->fn = fn;
    r->size = bytes;
    if (bytes) {
        memcpy(r + 1, arg, bytes);
    }
    return Publish(advance, type);
}

/* ----- API ----- */

void Vita_GpuThreadInstall(void) {
    Psyz_GpuHookAddque2 = HookAddque2;
    Psyz_GpuHookCwb = HookCwb;
    Psyz_GpuHookCtl = HookCtl;
    Psyz_GpuHookSync = HookSync;
    installed = true;
}

bool Vita_GpuThreadForward(void) { return Use(); }

bool Vita_GpuThreadCall(void (*fn)(void* arg), const void* arg, uint32_t size, bool wait) {
    uint32_t number;
    if (!Use()) {
        return false;
    }
    number = QueueCall(R_CALL, fn, arg, size);
    if (wait) {
        WaitRecords(number);
    }
    return true;
}

bool Vita_GpuThreadPresent(void (*fn)(void* arg)) {
    if (!Use()) {
        return false;
    }
    QueueCall(R_PRESENT, fn, NULL, 0);
    /* the game builds frame N+1 while this thread draws frame N, not more */
    WaitPresents(presents_in - 1);
    return true;
}

void Vita_GpuThreadDrain(void) {
    if (Use()) {
        WaitRecords(records_in);
    }
}

bool Vita_GpuThreadOnRenderThread(void) { return OnRenderThread(); }

/* RE:INTEGRAL's ordered calls (mgs_video.c's frame state): 0 when queued */
int Psyz_GpuRunOrdered(void (*fn)(void* arg), const void* arg, unsigned size) {
    return Vita_GpuThreadCall(fn, arg, size, false) ? 0 : -1;
}
