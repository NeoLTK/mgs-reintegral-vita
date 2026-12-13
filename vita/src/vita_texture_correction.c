/* RE:INTEGRAL's projected geometry for the Vita build: replaces
 * src/mgs_texture_correction.c, with the same interface
 * (include/mgs_texture_correction.h) and the same results, organised for the
 * Vita's CPU.
 *
 * libdg records, for every vertex of a model polygon, its float screen X/Y
 * and camera depth, keyed by the address of its XY word: first in the
 * scratchpad, where the GTE results of the model being transformed are
 * (Capture), then in each packet that copies them (Copy, Midpoint), then
 * looked up when the table is submitted (Get). The original keeps one hash
 * table per frame for every key and clears it with memset at each frame. At
 * the heliport (192 models, 4751 vertices, 10716 copies and about 28000
 * lookups a frame, 2026-12-12) that cost the Vita's game thread about 7 ms a
 * frame, and its 1.5 MiB tables pushed the rest out of the L2 cache shared
 * by the CPU cores: 54 fps instead of 60. Here, by where the key is:
 *  - the scratchpad (psyz_scratchpad, 1 KiB): a direct array of 256 entries;
 *  - the packet memory (libgv's PACK_ADDR0, 2 x 188 KiB): an index per word
 *    of it, into a per-frame array of entries kept in the order they are set
 *    -- a polygon's four vertices end up side by side, found with no search;
 *  - anything else (libdg's subdivision buffers): a hash table, cleared by a
 *    generation number instead of memset;
 * and the GTE's matrix and registers are converted once per model rather
 * than once per vertex. Which vertex gets what, the checks and the
 * arithmetic are the original's (a differential test against it, on the PC,
 * gave identical lookups), but for one choice: faces that collapse to a line
 * in whole pixels stay culled as on the PS1, except on Snake and the other
 * characters unless set otherwise (see vita_geometry_thin_faces).
 *
 * libdg (vita/patches/mgs) also computes a face's area from the scratchpad
 * words its packet copies, and copies the vertices only for faces it keeps:
 * about 60% of the faces written are culled there. */

#include "mgs_texture_correction.h"
#include <psyz/gpu.h>
#include <psyz/gte.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vita_port.h"
#ifndef VITA_TEXTURE_CORRECTION_TEST
#include "mgs_native.h"
#include "libgv/libgv.h"
#include "game/game.h" /* GM_PlayerBody */
#undef fprintf /* mgs_native.h maps it to the game's own */
#define PACKET_MEMORY ((uintptr_t)PACK_ADDR0)
#define PACKET_WORDS ((uint32_t)(PACK_SIZE * 2 / 4))
#else
/* the PC test supplies a packet memory of its own */
extern uint32_t vita_test_packets[];
#define PACKET_MEMORY ((uintptr_t)vita_test_packets)
#define PACKET_WORDS 8192u
#endif

extern unsigned long psyz_scratchpad[256]; /* src/mgs_memory.c */

/* "geometry 8" (renderer debug command): per-frame counts and the time of
 * the captures, printed every 60 frames */
volatile int vita_geometry_profile;
extern uint64_t Vita_ProfileNow(void);
static struct {
    unsigned frames, captures, captured, projects, copies, midpoints, gets, areas, sets;
    /* copies whose source had no geometry: from the packets (a joint's corner
     * taken from a parent face, trans.c), from the scratchpad (a vertex behind
     * the near plane) */
    unsigned copy_misses_packets, copy_misses_spad;
    uint64_t capture_us;
    /* faces of whole-pixel area 0, by float area: <0.25, <1, <4, <16, more */
    unsigned degenerate[5], degenerate_front;
    /* such faces facing the camera on Snake's body, on the other characters,
     * whatever the setting */
    unsigned thin_player, thin_npc;
} prof;

/* an entry of the hash table (keys outside the scratchpad and the packets) */
typedef struct {
    const void* address;
    uint32_t xy;  /* the XY word when the entry was set */
    uint32_t gen; /* the table's generation it belongs to */
    PsyzProjectedVertex vertex;
} Entry;

/* an entry set for a word of the packet memory */
typedef struct {
    const void* address;
    uint32_t xy;
    PsyzProjectedVertex vertex;
} PacketEntry;

typedef struct {
    /* packet memory: index + 1 of each word's latest entry (left over from
     * earlier frames too: an index is checked against the entry it reaches) */
    uint32_t* index;
    PacketEntry* entries; /* this frame's, in the order they were set */
    uint32_t count, capacity;
    /* the rest */
    Entry* hash;
    uint32_t hash_capacity, hash_count, gen;
} Table;

static Table frames[2];
static Table* current = &frames[0];
static int correction_enabled;
static int precision_enabled;
static int textures_enabled;

/* the scratchpad's words: valid for the table and generation they were set in */
typedef struct {
    uint32_t xy;
    uint32_t gen;
    const Table* table;
    PsyzProjectedVertex vertex;
} SpadEntry;
static SpadEntry spad[256];

static void Fail(const char* what) {
    fprintf(stderr, "Cannot allocate the texture depth %s.\n", what);
    exit(EXIT_FAILURE);
}

static inline int InScratchpad(const void* address) {
    return (uintptr_t)address - (uintptr_t)psyz_scratchpad < sizeof(psyz_scratchpad);
}

static inline SpadEntry* SpadSlot(const void* address) {
    return &spad[((uintptr_t)address - (uintptr_t)psyz_scratchpad) >> 2];
}

static inline int InPackets(const void* address) {
    return (uintptr_t)address - PACKET_MEMORY < PACKET_WORDS * 4u;
}

static inline uint32_t PacketWord(const void* address) {
    return (uint32_t)(((uintptr_t)address - PACKET_MEMORY) >> 2);
}

static inline uint32_t HashSlot(const Table* t, const void* address) {
    uint32_t key = (uint32_t)((uintptr_t)address >> 2);
    return (key ^ (key >> 12)) & (t->hash_capacity - 1);
}

/* the hash entry for address in t, or the free one where it would go */
static Entry* FindSlot(Table* t, const void* address) {
    uint32_t i = HashSlot(t, address);
    for (;;) {
        Entry* e = &t->hash[i];
        if (e->gen != t->gen || e->address == address) {
            return e;
        }
        i = (i + 1) & (t->hash_capacity - 1);
    }
}

static void GrowHash(Table* t) {
    uint32_t capacity = t->hash_capacity ? t->hash_capacity * 2 : 1024;
    Entry* old = t->hash;
    uint32_t old_capacity = t->hash_capacity;
    t->hash = calloc(capacity, sizeof(Entry));
    if (!t->hash || capacity < old_capacity) {
        Fail("table");
    }
    t->hash_capacity = capacity;
    t->hash_count = 0;
    for (uint32_t i = 0; i < old_capacity; ++i) {
        if (old[i].gen == t->gen) {
            *FindSlot(t, old[i].address) = old[i];
            t->hash_count++;
        }
    }
    free(old);
}

int MgsTextureCorrectionConfigure(int textures, int precision, int depth)
{
    int enabled = textures || precision || depth;
    if (Psyz_GpuConfigureGeometry(enabled ? MgsTextureCorrectionGet : NULL,
                                  textures, precision, depth) != 0)
        return 0;
    correction_enabled = enabled;
    precision_enabled = precision;
    textures_enabled = textures;
    for (unsigned i = 0; i < 2; ++i) {
        free(frames[i].index);
        free(frames[i].entries);
        free(frames[i].hash);
        frames[i] = (Table){0};
        frames[i].gen = 1;
    }
    memset(spad, 0, sizeof(spad));
    return 1;
}

/* as set up last: the options menu's at start, the pause menu's in game */
void Vita_GeometryGet(int* textures, int* precision)
{
    *textures = textures_enabled;
    *precision = precision_enabled;
}

void MgsTextureCorrectionSelect(int frame)
{
    if (frame < 0 || frame > 1) {
        fputs("Invalid texture depth frame.\n", stderr);
        exit(EXIT_FAILURE);
    }
    current = &frames[frame];
    Psyz_GpuResetGeometryDepth();
}

void MgsTextureCorrectionBegin(int frame)
{
    if (frame < 0 || frame > 1) {
        fputs("Invalid texture depth frame.\n", stderr);
        exit(EXIT_FAILURE);
    }
    current = &frames[frame];
    /* every entry of the previous generation now reads as free */
    current->gen++;
    current->count = 0;
    current->hash_count = 0;
    if (vita_geometry_profile && ++prof.frames >= 60) {
        unsigned n = prof.frames;
        printf("[geom] per frame: %u captures (%u vertices, %.2f ms), %u projections, %u copies, "
               "%u midpoints, %u areas, %u sets, %u lookups; %u packet entries, %u hash slots\n",
               prof.captures / n, prof.captured / n, prof.capture_us / 1000.0 / n,
               prof.projects / n, prof.copies / n, prof.midpoints / n, prof.areas / n,
               prof.sets / n, prof.gets / n, current->capacity, current->hash_capacity);
        printf("[geom] copies without geometry per frame: %u from packets, %u from the "
               "scratchpad\n",
               prof.copy_misses_packets / n, prof.copy_misses_spad / n);
        printf("[geom] faces of whole-pixel area 0 per frame, by float area (PS1 px2): "
               "<0.25 %u, <1 %u, <4 %u, <16 %u, more %u; front-facing %u, on Snake %u, "
               "on other characters %u\n",
               prof.degenerate[0] / n, prof.degenerate[1] / n, prof.degenerate[2] / n,
               prof.degenerate[3] / n, prof.degenerate[4] / n, prof.degenerate_front / n,
               prof.thin_player / n, prof.thin_npc / n);
        memset(&prof, 0, sizeof(prof));
    }
}

static void SetVertex(const void *xy, PsyzProjectedVertex vertex)
{
    if (!correction_enabled || !xy)
        return;
    prof.sets++;
    if (InScratchpad(xy)) {
        SpadEntry* s = SpadSlot(xy);
        memcpy(&s->xy, xy, sizeof(s->xy));
        s->gen = current->gen;
        s->table = current;
        s->vertex = vertex;
        return;
    }
    if (InPackets(xy)) {
        Table* t = current;
        if (!t->index && !(t->index = calloc(PACKET_WORDS, sizeof(uint32_t))))
            Fail("index");
        if (t->count == t->capacity) {
            uint32_t capacity = t->capacity ? t->capacity * 2 : 8192;
            PacketEntry* grown = realloc(t->entries, capacity * sizeof(PacketEntry));
            if (!grown)
                Fail("entries");
            t->entries = grown;
            t->capacity = capacity;
        }
        PacketEntry* e = &t->entries[t->count];
        e->address = xy;
        memcpy(&e->xy, xy, sizeof(e->xy));
        e->vertex = vertex;
        t->index[PacketWord(xy)] = ++t->count;
        return;
    }
    /* at most half full: short probe runs */
    if (current->hash_count >= current->hash_capacity / 2)
        GrowHash(current);
    Entry *entry = FindSlot(current, xy);
    if (entry->gen != current->gen) {
        ++current->hash_count;
        entry->gen = current->gen;
        entry->address = xy;
    }
    memcpy(&entry->xy, xy, sizeof(entry->xy));
    entry->vertex = vertex;
}

int MgsTextureCorrectionGet(const void *xy, PsyzProjectedVertex *vertex)
{
    uint32_t packed;
    if (!correction_enabled || !xy)
        return 0;
    prof.gets++;
    memcpy(&packed, xy, sizeof(packed));
    if (InScratchpad(xy)) {
        const SpadEntry* s = SpadSlot(xy);
        if (s->table != current || s->gen != current->gen || s->xy != packed ||
            s->vertex.depth <= 0)
            return 0;
        *vertex = s->vertex;
        return 1;
    }
    if (InPackets(xy)) {
        uint32_t i = current->index ? current->index[PacketWord(xy)] : 0;
        if (!i || i > current->count)
            return 0;
        const PacketEntry* e = &current->entries[i - 1];
        if (e->address != xy || e->xy != packed || e->vertex.depth <= 0)
            return 0;
        *vertex = e->vertex;
        return 1;
    }
    if (!current->hash_capacity)
        return 0;
    const Entry *entry = FindSlot(current, xy);
    if (entry->gen != current->gen || entry->xy != packed || entry->vertex.depth <= 0)
        return 0;
    *vertex = entry->vertex;
    return 1;
}

/* Faces whose area in whole pixels is 0 (seen edge-on, thinner than a
 * pixel): the PS1 culls them, RE:INTEGRAL draws them when their float area
 * is not 0. With subpixel geometry, one culled on a body leaves a hairline
 * at a joint in some poses (the PS1 hid it by rounding its neighbours to
 * the same pixel). vita_geometry_thin_faces (--vita-geometry-thin-faces=N,
 * the options and pause menus): 0 culls them everywhere, as on the PS1;
 * 1 draws them on Snake's body only (GM_PlayerBody); 2, the default, on
 * Snake and the other characters (object sets moved by joints: guards,
 * bosses, animals; no measurable cost at the heliport, 2026-12-13);
 * 3 everywhere, as RE:INTEGRAL does: at the heliport about 260 drawn faces
 * a frame, mostly long slivers of the scenery that the GPU bins into many
 * tiles, 5 fps at 3x (54.9 against 59.6, 2026-12-12). */
int vita_geometry_thin_faces = 2;
static int thin_here, player_here, npc_here; /* for the object set being written */

/* libdg trans.c, before the models of each object set */
void MgsTextureCorrectionObjects(const void *objs)
{
    int mode = vita_geometry_thin_faces;
#ifndef VITA_TEXTURE_CORRECTION_TEST
    const DG_OBJS *set = objs;
    player_here = GM_PlayerBody && GM_PlayerBody->objs == set;
    /* joint rotations (GM_ConfigObjectJoint, GM_ConfigMotionControl): a
     * character's skeleton; the scenery and the items have none */
    npc_here = !player_here && set->rots != NULL;
#endif
    thin_here = mode == 3 || (mode >= 1 && player_here) || (mode == 2 && npc_here);
}

int MgsTextureCorrectionArea(const void *const xy[4], int original)
{
    if (!precision_enabled) return original;
    /* (the characters' are counted while profiling, culled or not) */
    if (original == 0 && !thin_here && !(vita_geometry_profile && (player_here || npc_here)))
        return 0;
    prof.areas++;
    PsyzProjectedVertex vertices[4];
    for (int i = 0; i < 4; ++i)
        if (!MgsTextureCorrectionGet(xy[i], &vertices[i])) return original;
    float area = (vertices[1].x - vertices[0].x) * (vertices[2].y - vertices[0].y) -
                 (vertices[1].y - vertices[0].y) * (vertices[2].x - vertices[0].x);
    if (vita_geometry_profile && original == 0) {
        float a = fabsf(area);
        prof.degenerate[a < 0.25f ? 0 : a < 1.0f ? 1 : a < 4.0f ? 2 : a < 16.0f ? 3 : 4]++;
        prof.degenerate_front += area > 0;
        prof.thin_player += player_here && area > 0;
        prof.thin_npc += npc_here && area > 0;
    }
    if (original == 0 && !thin_here) return 0;
    /* Preserve visible subpixel faces when the integer packet collapses to a line. */
    return area > 0 ? (int)ceilf(area) : (int)floorf(area);
}

/* the current transform as floats, read once per model: the GTE's rotation
 * already divided by 4096 (exact: a power of two, so every product and sum
 * rounds as in the original, which divides their sum), its translation, and
 * the projection registers */
typedef struct {
    float m[3][3], t[3];
    float screen, half_screen, ofx, ofy;
} Projection;

static Projection ReadProjection(void)
{
    MATRIX matrix;
    Projection p;
    ReadRotMatrix(&matrix);
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column)
            p.m[row][column] = matrix.m[row][column] / 4096.0f;
        p.t[row] = (float)matrix.t[row];
    }
    p.screen = (float)(Psyz_GteCtrlRead(26) & 0xffff);
    p.half_screen = p.screen / 2;
    p.ofx = (int32_t)Psyz_GteCtrlRead(24) / 65536.0f;
    p.ofy = (int32_t)Psyz_GteCtrlRead(25) / 65536.0f;
    return p;
}

static inline PsyzProjectedVertex Project(const Projection *p, const SVECTOR *vertex)
{
    float vx = vertex->vx, vy = vertex->vy, vz = vertex->vz;
    float camera[3];
    for (int row = 0; row < 3; ++row)
        camera[row] = p->t[row] + (p->m[row][0] * vx + p->m[row][1] * vy + p->m[row][2] * vz);
    if (camera[2] <= p->half_screen || camera[2] > 65535)
        return (PsyzProjectedVertex){0};
    float scale = p->screen / camera[2];
    float x = camera[0] * scale + p->ofx;
    float y = camera[1] * scale + p->ofy;
    if (x < -1024 || x > 1023 || y < -1024 || y > 1023)
        return (PsyzProjectedVertex){0};
    return (PsyzProjectedVertex){x, y, camera[2]};
}

void MgsTextureCorrectionCapture(const SVECTOR *vertices, int count, const DVECTOR *xy)
{
    if (!correction_enabled) return;
    uint64_t t0 = vita_geometry_profile ? Vita_ProfileNow() : 0;
    Projection p = ReadProjection();
    if (count > 0 && InScratchpad(xy) && InScratchpad(xy + count - 1)) {
        /* libdg's case: the GTE results in the scratchpad, written straight */
        SpadEntry* s = SpadSlot(xy);
        for (int i = 0; i < count; ++i, ++s) {
            memcpy(&s->xy, xy + i, sizeof(s->xy));
            s->gen = current->gen;
            s->table = current;
            s->vertex = Project(&p, vertices + i);
        }
    } else {
        for (int i = 0; i < count; ++i)
            SetVertex(xy + i, Project(&p, vertices + i));
    }
    if (vita_geometry_profile) {
        prof.captures++;
        prof.captured += (unsigned)count;
        prof.capture_us += Vita_ProfileNow() - t0;
    }
}

void MgsTextureCorrectionProject(const void *xy, const SVECTOR *vertex)
{
    if (!correction_enabled) return;
    prof.projects++;
    Projection p = ReadProjection();
    SetVertex(xy, Project(&p, vertex));
}

void MgsTextureCorrectionCopy(const void *destination, const void *source)
{
    if (!correction_enabled) return;
    prof.copies++;
    PsyzProjectedVertex vertex = {0};
    if (!MgsTextureCorrectionGet(source, &vertex)) {
        if (InScratchpad(source))
            prof.copy_misses_spad++;
        else
            prof.copy_misses_packets++;
    }
    SetVertex(destination, vertex);
}

/* The joints of a model's parts: a child model takes some corners of its
 * faces from the packet of a face of its parent model, already written
 * (libdg trans.c DG_WriteObjVerticesIndirect; loader.c LinkModelToParent
 * marks the parent). The Vita copies a face's geometry only when the face
 * is drawn (trans.c), but the face a joint takes its corner from may be a
 * culled one: the joint then had no geometry, was drawn in whole pixels
 * between parts drawn at their exact positions, and left a crack at the
 * waist, elbows and knees. A parent model's culled faces keep their geometry
 * too, as RE:INTEGRAL keeps it for every face. Off ("geometry" debug
 * command, bit 32): the earlier behaviour, for A/B tests. */
volatile int vita_geometry_keep_culled = 1;

int MgsTextureCorrectionKeepCulled(void)
{
    return correction_enabled && vita_geometry_keep_culled;
}

void MgsTextureCorrectionMidpoint(const void *destination, const void *first, const void *second)
{
    if (!correction_enabled) return;
    prof.midpoints++;
    PsyzProjectedVertex a, b, midpoint = {0};
    if (MgsTextureCorrectionGet(first, &a) && MgsTextureCorrectionGet(second, &b)) {
        double depth = (double)a.depth + b.depth;
        /* A model-space midpoint projects with depth-weighted screen coordinates. */
        midpoint.x = (float)((a.x * (double)a.depth + b.x * (double)b.depth) / depth);
        midpoint.y = (float)((a.y * (double)a.depth + b.y * (double)b.depth) / depth);
        midpoint.depth = (float)(depth * 0.5);
    }
    SetVertex(destination, midpoint);
}
