/* PSY-Z renderer backend for the PS Vita GPU (SceGxm).
 *
 * The PS1 GPU is emulated on the SGX543 at an internal resolution S times the
 * PS1's (default 2): primitives are rasterised into "fb", a (1024*S)x(512*S)
 * RGBA8 surface that mirrors the whole PS1 VRAM, and presented from there.
 *
 * Fast path (almost every primitive): the texture unit reads the PS1 texture
 * pages straight from the VRAM copy as P4/P8 paletted textures (each CLUT
 * converted once into a GXM palette) or ABGR1555, small fragment programs do
 * the modulation, and semi-transparency and the mask test read the
 * destination pixel (programmable blending, __nativecolor). Primitives are
 * clipped to the drawing area on the CPU and batched by state.
 * Slow path (texture windows, pages wrapping around the VRAM): psx_f emulates
 * the PS1's per-pixel rules exactly; see vita_gxm_shaders.h.
 *
 * Textures are read from "vram16", a native 1024x512 copy of the VRAM in the
 * PS1's own 16-bit format. fb is the master copy: every CPU write to the VRAM
 * is mirrored into fb by a copy draw, and regions the GPU draws into are
 * copied back into vram16 ("resolved") only when something reads them as a
 * texture or from the CPU.
 *
 * The SGX is a tile-based renderer: a scene is only executed when it ends.
 * So a draw may not read pixels drawn in the same scene, and the CPU may not
 * rewrite vram16 while queued draws still read it. The CPU therefore has its
 * own copy, "vram_cpu", always current in command order (palettes, texel
 * footprints and StoreImage read it). A CPU write lands in both copies when
 * no queued GPU work reads or writes the region; otherwise it is "staged":
 * the new words wait in a per-frame staging region, fb gets them from there
 * by a copy draw in the current scene, and the GPU's transfer engine copies
 * them into vram16 when the scene ends, ordered after the draws that read
 * the old ones (the item window and the thermal goggles rewrite texels the
 * frame already drew with; waiting for the GPU there cost a frame). A draw
 * that samples staged texels ends the scene first. These cases are tracked
 * per 8x8-pixel tile and end the scene only when they really occur.
 *
 * Built like PSY-Z's SDL3 backends: sdl3_common.h still owns the window, the
 * pads and the frame pacing; this file implements the hooks it expects. */

#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/kernel/sysmem.h>
#include <psyz.h>
#include <psyz/log.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>
/* the presentation size goes through the GPU thread (see the wrapper below) */
#define Psyz_VideoSetPresentation Sdl3Common_SetPresentationNow
#include "sdl3_common.h"
#undef Psyz_VideoSetPresentation
#include "vita_gpu_thread.h"
#include "vita_gxm_shaders.h"
#include "vita_profile.h"
#include "vita_shader.h"

#define SCREEN_W 960
#define SCREEN_H 544
#define DISPLAY_BUFFERS 3
#define DISPLAY_MAX_PENDING 2
#define VERTEX_REGION_BYTES (4u * 1024u * 1024u)
#define PALETTE_REGION_BYTES (512u * 1024u)
#define PALETTE_CACHE 1024u /* direct-mapped, power of two */
#define MAX_BATCH 65535u /* sequential u16 indices */
#define FB_SCENES_PER_FRAME 8 /* the most GXM accepts (16: 0x805B0003) */

/* texture views: of vram16, of fb itself (15-bit pages the GPU drew), and of
 * a staged rectangle (DrawState.palette points to its SceGxmTexture) */
enum { VIEW_NONE, VIEW_1555, VIEW_P4, VIEW_P8, VIEW_FB, VIEW_STAGE };

/* fragment programs; PROG_SLOW is linked with psx_v, the others with fast_v */
enum {
    PROG_SLOW,
    PROG_TEX,
    PROG_TEX_NATIVE,
    PROG_FLAT,
    PROG_FLAT_NATIVE,
    PROG_COPY,
    PROG_TEX_OPAQUE,
    PROG_TEX_BLEND0, /* + the PS1 mode (0-3): fixed-function blending */
    PROG_TEX_BLEND1,
    PROG_TEX_BLEND2,
    PROG_TEX_BLEND3,
    PROG_TEX_QBLEND1, /* + the mode - 1 (1-3): the same with the PS1's 5-bit sums */
    PROG_TEX_QBLEND2,
    PROG_TEX_QBLEND3,
    PROG_TEX_PBLEND0, /* + the mode (0-3): either of those for a flat primitive, */
    PROG_TEX_PBLEND1, /* computed in its palette (GetBlendPalette); the program */
    PROG_TEX_PBLEND2, /* only samples */
    PROG_TEX_PBLEND3,
    PROG_TEX_FBSELF, /* texels = the pixels covered, from the tile (see fb_self) */
    PROG_COUNT
};
#define IS_TEX_BLEND(prog) ((prog) >= PROG_TEX_BLEND0 && (prog) <= PROG_TEX_QBLEND3)
/* the PS1 mode of a PROG_TEX_BLEND* or PROG_TEX_QBLEND* program */
#define BLEND_MODE_OF(prog) \
    ((prog) >= PROG_TEX_QBLEND1 ? (prog) - PROG_TEX_QBLEND1 + 1 : (prog) - PROG_TEX_BLEND0)

#define BLEND_NONE 4 /* semi-transparency modes 0-3, or none */

/* texel coordinates sit a little inside the texel the PS1 samples, so the
 * texture unit's rounding never picks its neighbour */
#define TEXEL_BIAS (1.0f / 128.0f)

/* per-vertex flags, see psx_f_cg */
#define F_SEMI 0x0400
#define F_RAW 0x0800
#define F_DITHER 0x1000
#define F_UNTEXTURED 0x2000
#define F_COPY 0x4000
#define F_FILL 0x8000

bool InitPlatform(void);

/* 1: VRAM copies write the raw texture fields (diagnostics) */
int vita_gxm_debug_mode;
/* --vita-gpu-timing: waits for the GPU after each scene to time it */
int vita_gxm_gpu_timing;
/* the PS1 VRAM copy and the GXM palettes in CDRAM, which the GPU reads
 * faster than main memory: 2.4 ms of GPU less per frame at 3x (2026-12-11,
 * demo, 15.6 against 13.2 ms); --vita-vram-lpddr puts them back */
int vita_gxm_vram_cdram = 1;
/* "opaquepal 0|1": opaque textured program for CLUTs without 0x0000;
 * "nodiscard 0|1": the opaque program everywhere (measurement only, wrong
 * picture); "presentclear 0|1": the display scene clears before drawing */
static int opaque_palettes = 1, debug_nodiscard, present_clear = 1;
static bool last_palette_opaque;
/* the transparent (0x0000) entries of the last palette: 4-bit CLUTs as a mask
 * of the 16 indices, 8-bit ones as a 64-bit bloom (bit = index & 63) */
static uint16_t last_palette_transp4;
static uint64_t last_palette_transp8;
/* "footprint 0|1": the opaque program for textured primitives whose texels
 * include no transparent one (see FootprintOpaque) */
/* on: in play the GPU is the limit at 3x. On the dock seen from the water
 * (650 primitives, 2026-12-11) the discards cost 7.8 of the scene's 16 ms;
 * the footprints save 3.1 ms of them for 0.4 ms more on the render thread,
 * which waits for the GPU anyway: 52 -> 56 fps. In the demo of 2026-12-10,
 * limited by its screen effects, they changed nothing. */
static int footprint_opaque = 1;
/* "fixedblend 0|1": semi-transparent textured primitives whose palette makes
 * every texel blend (last_palette_all_stp) drawn with fixed-function
 * blending (PROG_TEX_BLEND*) instead of programmable blending; "abtest 12":
 * every other frame */
static int fixed_blend = 1;
static bool last_palette_all_stp;
/* "ps1add 0|1": B+F, B-F and B+F/4 of those with the PS1's 5-bit sums
 * (PROG_TEX_QBLEND*, see tex_qblend_f_cg); "abtest 15": every other frame */
static int ps1_add = 1;
/* "pblend 0|1": a flat primitive's fixed-function blend computed in a palette
 * of its own (PROG_TEX_PBLEND*, GetBlendPalette): the program only samples.
 * The 5-bit sums cost about half as much again as the 8-bit blend per pixel
 * when computed by the program (2026-12-13, s05a); "abtest 16": every other
 * frame */
static int pblend = 1;
static unsigned stats_pblend, stats_blend_palettes;
/* the semi-transparent primitives of the frames reported, by the way they
 * blend, with their area in PS1 pixels (an internal pixel is 1/scale^2):
 * fixed-function, programmable for a palette with opaque texels, a 15-bit
 * page, fb itself, a mask test, untextured, the slow path */
enum { SEMI_FIXED, SEMI_MIXED, SEMI_DIRECT, SEMI_FB, SEMI_MASK, SEMI_FLAT, SEMI_SLOW, SEMI_KINDS };
static unsigned semi_count[SEMI_KINDS];
static double semi_area[SEMI_KINDS];
static bool fp_pending; /* the last textured primitive's texel rectangle: */
static uint16_t fp_tpage;
static int fp_umin, fp_umax, fp_vmin, fp_vmax;
/* fb rows at their own width (3072 at 3x): a power-of-two pitch (4096) cost
 * about 2 fps at 3x (2026-12-11 A/B on the demo: 52.9 against 50.9) */
int vita_gxm_fb_tight = 1;
int vita_gxm_scale_override; /* --vita-scale2|3: internal scale (0: from the output size) */
static uint64_t gpu_fb_us, gpu_display_us;
/* where the present's time goes on the thread that renders (microseconds,
 * per stats window): the fb scenes' end, the display scene's begin and end,
 * the display queue and the next frame's start (its notification wait) */
static uint64_t present_end_us, present_begin_us, present_display_us, present_queue_us,
    present_next_us;
/* gputiming 2: GPU time of each fb scene by its rank in the frame */
static uint64_t gpu_scene_us[2][3];
static unsigned gpu_scene_n[2][3];

typedef struct {
    float x, y, u, v;   /* aPosUV: VRAM pixel coordinates, texel coordinates */
    uint8_t r, g, b, a; /* aColor */
    uint16_t clut;      /* aExtra.x */
    uint16_t flags;     /* aExtra.y */
    uint8_t tw[4];      /* aTwin: and_x, and_y, or_x, or_y */
    float w;            /* aW: 1, or a model polygon's relative depth (texture correction) */
} GxmVertex;
_Static_assert(sizeof(GxmVertex) == 32, "vertex layout");

typedef struct {
    float x, y, u, v;
} QuadVertex;

typedef struct {
    int x, y;
} Posi;

typedef struct {
    float x, y;
    int raw_x, raw_y;
    int u, v;
    uint8_t r, g, b;
    float w; /* see GxmVertex */
} PrimVertex;

typedef struct {
    SceUID uid;
    void* base;
} GpuBlock;

/* fast-path vertex before clipping: native VRAM coordinates, page-relative
 * texel coordinates, colour 0-255, w (see GxmVertex) */
typedef struct {
    float x, y, u, v, r, g, b, w;
} ClipVertex;

/* where a fast-path primitive's texels are: texel (u,v) of the page is
 * ((u + base_u) * scale_u, (v + base_v) * scale_v) in the view, scale_v
 * being 1/512 (the VRAM's height) when left 0 */
typedef struct {
    bool textured;
    float base_u, base_v, scale_u, scale_v;
} TexMap;

/* everything a batch of vertices is drawn with; persp: vertices with w other
 * than 1 (corrected textures), drawn by the w programs */
typedef struct {
    uint8_t prog, view, blend, set_mask, check_mask;
    const void* palette;
    uint8_t persp;
} DrawState;

typedef struct {
    const char* name;
    const char* source;
    bool slow;
    int blend; /* PROG_TEX_BLEND*: 1 + the PS1 mode of its fixed-function
                * blending (0: none, the program blends itself or not at all) */
    bool optional; /* when it does not compile, the renderer goes on without it */
    const SceGxmProgram* gxp;
    SceGxmShaderPatcherId id;
    SceGxmFragmentProgram* fp;
    const SceGxmProgramParameter *u_mode, *u_blend, *u_params, *u_clip;
    int tex_unit;
} FragProgram;

typedef struct {
    uint32_t key;   /* clut | depth << 16, 0 when empty */
    uint32_t gen;   /* row_gen of the CLUT row when converted */
    uint32_t epoch; /* palette_epoch when converted */
    const uint32_t* data;
    bool opaque; /* no 0x0000 word: no texel can be transparent */
    bool all_stp; /* every word 0x0000 or with the STP bit: every texel blends */
    uint16_t transp4; /* 0x0000 entries, see last_palette_transp4 */
    uint64_t transp8;
} PaletteEntry;

/* ===== GPU objects ===== */
static SceGxmContext* context;
static SceGxmShaderPatcher* patcher;
static GpuBlock vdm_ring, vertex_ring, fragment_ring, fragment_usse_ring;
static GpuBlock patcher_buffer, patcher_vertex_usse, patcher_fragment_usse;
static void* context_host_mem;

static unsigned scale = 2, requested_scale = 2;
static unsigned fb_w, fb_h, fb_stride; /* fb_stride: row pitch in pixels */
static GpuBlock fb_block;
static void* fb_data;
static SceGxmRenderTarget* fb_target;
static SceGxmColorSurface fb_surface;
static SceGxmTexture fb_texture;

static GpuBlock vram_block;
static uint16_t* vram16;
static SceGxmTexture vram_texture;        /* ABGR1555, 1024x512 */
static SceGxmTexture vram_p4, vram_p8;    /* paletted, 4096x512 and 2048x512 */
/* the CPU's copy of the VRAM, in cached memory (see the comment at the top) */
static uint16_t* vram_cpu;

/* staged writes (see the comment at the top): their words, per frame (the
 * GPU reads them later), the texture each copy draw samples, and the
 * transfers into vram16 waiting for the current scene to end */
#define STAGE_REGION_BYTES (512u * 1024u)
#define STAGE_TEXTURES 256u
#define MAX_UPLOADS 64
static GpuBlock stage_block[2];
static uint8_t *stage_cursor, *stage_end;
static SceGxmTexture stage_textures[2][STAGE_TEXTURES];
static unsigned stage_texture_count;
typedef struct {
    int x, y, w, h;
    void* data;
    unsigned stride; /* bytes */
} Upload;
static Upload uploads[MAX_UPLOADS];
static int upload_count;

/* GXM palettes converted from CLUTs, per frame (the GPU reads them later) */
static GpuBlock palette_block[2];
static unsigned fb_scenes_this_frame;
/* "syncprobe 1" (see SyncProbe) */
static int debug_syncprobe;
#define PROBE_MAX 8
static int probe_count[PROBE_MAX];
static char probe_map[PROBE_MAX][256];
static int probe_n;
static unsigned probe_frames, probe_leaks;
static bool probe_band;
static uint8_t *palette_cursor, *palette_end;
static PaletteEntry palette_cache[PALETTE_CACHE];
static uint32_t palette_epoch = 1;
static uint32_t row_gen[VRAM_H]; /* bumped whenever a vram16 row changes */
/* the same per band of 8 rows (texel footprints, FootprintOpaque) */
static uint32_t band_gen[VRAM_H / 8];

static SceGxmRenderTarget* display_target;
static GpuBlock display_block[DISPLAY_BUFFERS];
static SceGxmColorSurface display_surface[DISPLAY_BUFFERS];
static SceGxmSyncObject* display_sync[DISPLAY_BUFFERS];
static unsigned front_buffer, back_buffer = 1;
static volatile int vsync_wait = 1;

static GpuBlock index_block;
static uint16_t* indices;
static GpuBlock vertex_block[2];
static unsigned frame_parity;
static uint8_t* vertex_cursor; /* next free byte of the current region */
static uint8_t* vertex_end;
static GxmVertex* batch_start;
static unsigned batch_count;
static volatile unsigned int* notify_region;
static SceGxmNotification frame_notify[2];
static unsigned frame_counter;
static bool frame_used[2];

static SceGxmShaderPatcherId psx_v_id, fast_v_id, present_v_id, present_f_id,
    clear_f_id;
static const SceGxmProgram *psx_v_gxp, *fast_v_gxp, *present_v_gxp,
    *present_f_gxp, *clear_f_gxp;
static SceGxmVertexProgram *psx_vp, *fast_vp, *present_vp;
static SceGxmFragmentProgram *present_fp, *clear_fp;
static const SceGxmProgramParameter* u_clear_color;
static unsigned present_unit;

static FragProgram programs[PROG_COUNT] = {
    [PROG_SLOW] = {"psx_f", psx_f_cg, true},
    [PROG_TEX] = {"tex_f", tex_f_cg, false},
    [PROG_TEX_NATIVE] = {"tex_native_f", tex_native_f_cg, false},
    [PROG_FLAT] = {"flat_f", flat_f_cg, false},
    [PROG_FLAT_NATIVE] = {"flat_native_f", flat_native_f_cg, false},
    [PROG_COPY] = {"copy_f", copy_f_cg, false},
    [PROG_TEX_OPAQUE] = {"tex_opaque_f", tex_opaque_f_cg, false},
    [PROG_TEX_BLEND0] = {"tex_blend_f", tex_blend_f_cg, false, 1},
    [PROG_TEX_BLEND1] = {"tex_blend_f", tex_blend_f_cg, false, 2},
    [PROG_TEX_BLEND2] = {"tex_blend_f", tex_blend_f_cg, false, 3},
    [PROG_TEX_BLEND3] = {"tex_blend_f", tex_blend_f_cg, false, 4},
    [PROG_TEX_QBLEND1] = {"tex_qblend_f", tex_qblend_f_cg, false, 2},
    [PROG_TEX_QBLEND2] = {"tex_qblend_f", tex_qblend_f_cg, false, 3},
    [PROG_TEX_QBLEND3] = {"tex_qblend_f", tex_qblend_f_cg, false, 4},
    [PROG_TEX_PBLEND0] = {"copy_f", copy_f_cg, false, 1},
    [PROG_TEX_PBLEND1] = {"copy_f", copy_f_cg, false, 2},
    [PROG_TEX_PBLEND2] = {"copy_f", copy_f_cg, false, 3},
    [PROG_TEX_PBLEND3] = {"copy_f", copy_f_cg, false, 4},
    [PROG_TEX_FBSELF] = {"tex_fbself_f", tex_fbself_f_cg, false, 0, true},
};

/* the same with w, for the batches of polygons whose textures are corrected
 * (see psx_v_w_cg); a NULL source reuses the program of programs[], linked
 * to fast_v_w */
static SceGxmShaderPatcherId psx_v_w_id, fast_v_w_id;
static const SceGxmProgram *psx_v_w_gxp, *fast_v_w_gxp;
static SceGxmVertexProgram *psx_vp_w, *fast_vp_w;
static FragProgram programs_w[PROG_COUNT] = {
    [PROG_SLOW] = {"psx_f_w", psx_f_w_cg, true},
    [PROG_TEX] = {"tex_f_w", tex_f_w_cg, false},
    [PROG_TEX_NATIVE] = {"tex_native_f_w", tex_native_f_w_cg, false},
    [PROG_FLAT] = {"flat_f", NULL, false},
    [PROG_FLAT_NATIVE] = {"flat_native_f", NULL, false},
    [PROG_COPY] = {"copy_f", NULL, false},
    [PROG_TEX_OPAQUE] = {"tex_opaque_f_w", tex_opaque_f_w_cg, false},
    [PROG_TEX_BLEND0] = {"tex_blend_f_w", tex_blend_f_w_cg, false, 1},
    [PROG_TEX_BLEND1] = {"tex_blend_f_w", tex_blend_f_w_cg, false, 2},
    [PROG_TEX_BLEND2] = {"tex_blend_f_w", tex_blend_f_w_cg, false, 3},
    [PROG_TEX_BLEND3] = {"tex_blend_f_w", tex_blend_f_w_cg, false, 4},
    [PROG_TEX_QBLEND1] = {"tex_qblend_f_w", tex_qblend_f_w_cg, false, 2},
    [PROG_TEX_QBLEND2] = {"tex_qblend_f_w", tex_qblend_f_w_cg, false, 3},
    [PROG_TEX_QBLEND3] = {"tex_qblend_f_w", tex_qblend_f_w_cg, false, 4},
    [PROG_TEX_PBLEND0] = {"copy_f", NULL, false, 1},
    [PROG_TEX_PBLEND1] = {"copy_f", NULL, false, 2},
    [PROG_TEX_PBLEND2] = {"copy_f", NULL, false, 3},
    [PROG_TEX_PBLEND3] = {"copy_f", NULL, false, 4},
    [PROG_TEX_FBSELF] = {"tex_fbself_f", NULL, false, 0, true},
};
static bool programs_w_ready;

static DrawState batch_state;
static int bound_prog = -1; /* programs set in the current scene (+PROG_COUNT: the w set) */

/* ===== RE:INTEGRAL's projected geometry =====
 * --geometry-precision and --texture-correction (src/mgs_texture_correction.c,
 * renderers/modern): libdg records, for each vertex of a model polygon, its
 * X and Y on screen as floats and its camera-space depth. A polygon all of
 * whose vertices have them is drawn at the float positions (no snapping of
 * the vertices to whole PS1 pixels: no shaking) and/or with its texture
 * coordinates interpolated in perspective (no warping). Everything else is
 * drawn as before. With the GPU thread, the vertices are looked up when
 * DrawOTag copies the table (vita_gpu_thread.c) and come with each packet
 * (Vita_RenderPacketGeometry); without it, the game's lookup is called here. */
static PsyzGeometryCallback geom_callback;
static bool geom_precision, geom_textures; /* what the game enabled */
/* "geometry N" (A/B tests): bit 0 precision, bit 1 textures, of those
 * enabled; 4 no lookups at DrawOTag, 8 the game side's counts and timings,
 * thin faces (vita_texture_correction.c, --vita-geometry-thin-faces=N) 16
 * drawn everywhere, 128 on the characters, 64 on Snake only, none of them
 * culled everywhere; 32 the culled faces of parent models without geometry
 * (the earlier behaviour: cracks at the joints of characters) */
static int geom_debug = 3;
/* RE:INTEGRAL's channel state (mgs_video.c): the projected geometry serves
 * the world channel only, not screen-aligned 2D nor framebuffer effects */
static bool geom_screen_aligned, geom_fb_sampling;
/* the packet being dispatched and its vertices (x, y, depth each) */
static const void* packet_geom_at;
static const float* packet_geom;
static unsigned packet_geom_count;

static bool in_scene;
/* the last scene (fb or display) set a dependency the next one has not
 * waited for yet: every scene waits for the one before it (waiting with none
 * pending would stall the GPU until some later scene sets one) */
static bool dependency_pending;
/* "deps 0|1": scenes chained by FRAGMENT_SET_DEPENDENCY and VERTEX_WAIT_FOR_DEPENDENCY */
static int debug_deps = 0;
/* "breakevery N": ends the fb scene every N primitive batches, to test the
 * tile reload of the scenes that follow (0: off) */
static int debug_break_every, debug_break_count;
/* "fbwindow 0|1": each fb scene renders through a window of fb -- the colour
 * surface moved to the window's corner, a valid region of the window's size
 * -- instead of the whole 3x VRAM. GXM loads and stores every tile of a
 * scene's valid region, drawn into or not: 4608 tiles (38 MB of CDRAM
 * traffic) for the whole fb, 630 for MGS's 320x224 buffer. A draw outside
 * the current window ends the scene and the next one is opened around it. */
static int fb_windows = 0;
/* the widest colour surface whose tiles GXM reloads right (see InitGxm) */
#define FB_SURFACE_MAX_W 2048
static bool fb_split;           /* fb wider: scenes through two fixed windows */
static unsigned fb_surface_w;   /* surface and render target width */
static unsigned fb_right_x0;    /* fb x of the right window (0: none) */
static unsigned stats_split_clipped; /* drawing areas wider than a window */
static int win_fx0, win_fy0, win_fx1 = 1, win_fy1 = 1; /* fb pixels, x1 y1 excluded */
static SceGxmColorSurface fb_window_surface;
/* "abtest N" (measurement only, with "gputiming 2"): a GPU feature switched
 * on every other game frame, so that both halves draw almost the same
 * scenes; the per-scene GPU time is reported for each half (B = on).
 *   1 fb windows   2 textured programs without discard   3 flat colour
 *   instead of textures   4 primitives sampling fb (VIEW_FB) not drawn
 *   5 semi-transparent ones not drawn   6 nothing drawn (the tiles alone)
 *   10 texel footprints (opaque program for textures without transparency)
 *   11 corrected textures (with --texture-correction)
 *   12 fixed-function blending (PROG_TEX_BLEND*, see fixed_blend)
 *   14 trimming the fixed-function blends (see trim_fixed)
 *   15 their B+F, B-F and B+F/4 with the PS1's 5-bit sums (ps1_add)
 *   16 their computation in palettes for flat primitives (pblend)
 *   17 polygons sampling their own pixels read from the tile (fb_self) */
static int ab_test, ab_phase;
#define AB_ON(n) (ab_test == (n) && ab_phase)

/* textures are corrected (the w programs draw the batches that need them);
 * "abtest 11": every other frame */
static bool UseWPrograms(void) {
    return programs_w_ready && geom_textures && (geom_debug & 2) && (ab_test != 11 || ab_phase);
}

/* tight windows around each scene (measurement mode, off by default) */
static bool TightWindows(void) { return ab_test == 1 ? ab_phase != 0 : fb_windows != 0; }
/* scenes draw through windows: tight ones, or the two fixed halves of an
 * fb wider than GXM reloads right (see fb_split) */
static bool WindowsOn(void) { return TightWindows() || fb_split; }

/* the PS1 rectangle the next vertices draw into (x1 y1 excluded) */
static float need_x0, need_y0, need_x1 = VRAM_W, need_y1 = VRAM_H;
/* the drawn extent of the fb scenes, for the stats report */
static unsigned extent_scenes, extent_inside;
static int extent_xmax = -1, extent_ymax = -1;
/* a transfer (VRAM move done by the GPU) was queued since the last scene
 * began: the next scene's fragment processing must wait for it */
static bool transfer_pending;

/* ===== PS1 GPU state ===== */
static Posi draw_offset;
static Posi area_start, area_end = {VRAM_W - 1, VRAM_H - 1};
static uint16_t cur_tpage;
static bool dither_enabled;
static uint8_t twin[4] = {0xFF, 0xFF, 0, 0};
static bool set_mask, check_mask;
static unsigned grid_source = 1, grid_target = 1;
static float frame_scale_x = 1.0f;
static int frame_centre_x;
static bool frame_transform_clip, frame_transform_bypass;
static float clip_uniform[4];
static bool clip_dirty = true;

static Posi display_area = {0, 0};
static Posi display_size = {256, 240};

/* ===== tile tracking: 8x8 native pixels, 128 columns x 64 rows =====
 * (32x32 tiles made a CLUT row just below a 224- or 240-line frame buffer
 * share a tile with the picture, so every draw "dirtied" it again) */
#define TILE_SHIFT 3
#define TILE_SIZE (1 << TILE_SHIFT)
#define TILES_X (VRAM_W >> TILE_SHIFT)
#define TILES_Y (VRAM_H >> TILE_SHIFT)
#define TILE_WORDS (TILES_X / 32)
typedef uint32_t TileSet[TILES_Y][TILE_WORDS];
static TileSet gpu_dirty;  /* fb newer than vram16 */
static TileSet reads_now;  /* vram16 read by work of this frame */
static TileSet reads_prev; /* ... and by the previous frame */
/* vram16 that queued GPU transfers (moves, staged writes) will write, per
 * frame parity: cleared once that frame is known done (BeginNextFrame) */
static TileSet vram_pending[2];
static TileSet vram_staged; /* vram_cpu newer than vram16: uploads not issued yet */
/* GPU moves not issued yet (see GpuMove), and the tiles they read and write */
#define MAX_PENDING_MOVES 32
typedef struct {
    int sx, sy, dx, dy, w, h;
} PendingMove;
static PendingMove pending_moves[MAX_PENDING_MOVES];
static int pending_move_count;
static TileSet move_src, move_dst;
static int defer_moves = 1; /* "defermove 0|1" */
static void IssueUploads(void);
static void FlushUploads(void);
static void SyncWrite(int x, int y, int w, int h, bool mirror);
static void FlushMoves(void);
static bool MovesTouch(int x0, int y0, int x1, int y1);
static bool MovesWrite(int x0, int y0, int x1, int y1);

/* what the current fb scene writes, per VRAM row (x extent, inclusive): the
 * texture unit only sees it once the scene has ended */
static int16_t scene_x0[VRAM_H], scene_x1[VRAM_H];
static int scene_y0 = 0, scene_y1 = VRAM_H - 1;
/* the part of it drawn by other primitives than polygons sampling fb. A
 * polygon sampling fb ends the scene only for these: the stealth camouflage
 * (equip/kogaku2.c) textures each polygon of Snake with the picture behind
 * it, and ending the scene for each one made 37 scenes a frame (25 fps). The
 * polygons of such a batch may then see each other or not, as the tiles
 * come; sprites (the water ripple) keep ending it for any overlap.
 * "fbpoly 0" ends it for any overlap as before. */
static int16_t solid_x0[VRAM_H], solid_x1[VRAM_H];
static int solid_y0 = 0, solid_y1 = VRAM_H - 1;
static bool marking_fb_polygon; /* the primitive being marked is such a polygon */
static int fb_polygon_feedback = 1;
/* what the current fb scene's primitives sampled straight from fb (VIEW_FB),
 * per VRAM row (x extent, inclusive). GXM renders a scene tile by tile, in no
 * set order and on four cores: the tile of a later primitive of the same
 * scene that draws over those texels can be stored to memory before an
 * earlier primitive samples them (write after read). The memory card menus
 * compose each row of their list in a strip at (0,200) of the frame buffer,
 * copy it to the row's place with a polygon sampling it, clear the strip and
 * compose the next row (menu/datasave.c): within one scene, a row showed
 * parts of the next one, or of the "PRESS ..." line drawn over the strip
 * last. Such a draw now ends the scene first. "warbreak 0|1|2": off; on for
 * every draw except those sampling fb themselves (the water ripple's sprites,
 * the stealth camouflage's polygons, which sample just around what they draw:
 * they keep their earlier behaviour); on for every draw. */
static int16_t fbread_x0[VRAM_H], fbread_x1[VRAM_H];
static int fbread_y0 = 0, fbread_y1 = VRAM_H - 1;
static int war_mode = 1;
/* "warnear 0|1" (on): the reads of a polygon that samples fb only within its
 * own footprint (4 texels of margin) are not recorded. Its fragments read the
 * texels of their own tile, which the GPU stores only once the tile's draws
 * are done in order; a later draw can reach them only across a tile's edge,
 * within those 4 texels. The stealth camouflage (equip/kogaku2.c: the texel
 * 3/4 of the way from the screen's centre, on the same row) samples, in
 * 16:9, within a pixel of where it draws, the frame being narrowed to 0.756.
 * With guards close to Snake every guard polygon drawn after it ended the
 * scene: 24 to 26 scenes a frame and about 35 fps, against 13 and 50 to 56
 * fps without (2026-12-13). In 4:3 it samples up to 40 texels towards the
 * centre and is recorded as before, like the memory card menus' rows (copied
 * from a strip elsewhere) and the sprites of the intro's underwater ripple. */
static int war_near = 1;
/* "fbself 0|1" (on): a polygon of a 15-bit page that samples, at each vertex,
 * within 2.5 texels of where the PS1 draws the vertex (see OwnPixelsAt)
 * takes the pixels it covers as its texels, read from the tile being drawn
 * (PROG_TEX_FBSELF, see EmitOwnPixels), instead of sampling fb in memory. In
 * 16:9 that is the stealth camouflage. Sampling fb made the scene end before it whenever the
 * scene had drawn what it reads (a guard behind Snake), and its fragments
 * near a tile's edge read the next tile, which the GPU may already have
 * stored with the camouflage drawn: lines along the tiles' edges. The tile
 * holds every earlier draw of the scene; the program tints each pixel once
 * (see tex_fbself_f_cg), as when every polygon sampled the frame drawn
 * before the camouflage. "abtest 17": every other frame. */
static int fb_self = 1;
/* "outside 0|1" (on): polygons wholly outside the drawing area are dropped
 * before their texels are prepared (see EmitTriangles) */
static int skip_outside = 1;
/* the fb rectangle sampled by the primitive being drawn: recorded by
 * MarkDrawn, once the primitive's scene has begun */
static bool fbread_pending;
static int fbread_px0, fbread_py0, fbread_px1, fbread_py1;

static SceGxmTexture fb_point_texture; /* fb sampled texel for texel */

static struct {
    unsigned prims, textured, feedback, slow, clipped, palettes, scenes, fb_reads, breaks;
    unsigned gpu_moves;
    unsigned load, load_px, store, store_px, move, move_px, clear, clear_px;
    unsigned finishes, resolves, resolved_tiles, draws, window_breaks, footprint_opaque,
        fixed_blend;
    unsigned war_breaks; /* scenes ended by a draw over texels sampled from fb */
    unsigned fb_reads_near; /* fb reads of polygons within their footprint, not recorded */
    unsigned fb_self; /* polygons drawn with their own pixels as texels (fb_self) */
    unsigned fb_self_missed; /* other polygons of a 15-bit page sampling the drawing area */
    unsigned outside; /* polygons wholly outside the drawing area (skip_outside) */
    /* CPU writes staged (and their pixels), transfers into vram16 issued for
     * them, scenes ended for a draw sampling staged words */
    unsigned staged, staged_px, uploads, upload_breaks;
    unsigned polygons;  /* polygon primitives */
    unsigned projected; /* those drawn with the game's projected geometry */
    /* their vertices moved to the float positions, and how far they moved
     * from the packet's whole pixels in total (|dx| + |dy|, PS1 pixels) */
    unsigned precise_vertices;
    float precise_shift;
} stats;

/* "trace N" debug command: logs the GPU commands of the next N frames */
static int trace_frames;
/* "tracefb N": the same for the frames after the first one with more than N
 * fb reads (screen effects) */
static int tracefb_threshold;
static unsigned frame_fb_reads;
/* A texel with the STP bit sets the pixel's mask bit (the fb alpha) even when
 * it adds nothing to the colour, which only a mask test or a read of what
 * the GPU drew can tell: the fixed-function blends are not trimmed (see
 * TrimFixedBlend) in a frame after one that had either (mask tests and
 * texels resolved from fb: frame_mask_uses; fb sampled: frame_fb_reads). */
static unsigned frame_mask_uses;
static bool trim_mask_safe = true;
/* "autotrace 1": the trace of the last three presented intervals is kept in
 * memory and written to ux0:data/mgs/autotrace.txt the first time the
 * displayed buffer shows the left-edge band (debugging the 3x widescreen) */
static int autotrace;
#define TRACE_RING 3
#define TRACE_BUF (192u * 1024u)
static char trace_buf[TRACE_RING][TRACE_BUF];
static size_t trace_len[TRACE_RING];
static int trace_cur;

static bool Tracing(void) { return trace_frames > 0 || (autotrace && autotrace != 4); }

static void TraceLine(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (autotrace) {
        size_t room = TRACE_BUF - trace_len[trace_cur];
        if (room > 1) {
            int n = vsnprintf(trace_buf[trace_cur] + trace_len[trace_cur], room, fmt, ap);
            if (n > 0) {
                trace_len[trace_cur] += (size_t)n < room ? (size_t)n : room - 1;
            }
        }
    } else {
        vprintf(fmt, ap);
    }
    va_end(ap);
}
/* debug switches ("gpumove 0", "fbread 0"): the GPU paths can be turned off */
static int gpu_moves_on = 1, fb_reads_on = 1;
/* "native N": fast-path primitives use the __nativecolor programs (shaded in
 * submission order) even when opaque -- bit 0 untextured, bit 1 textured,
 * bit 2 full-width bands */
static int debug_native;
/* "autotrace 4": frames checked, and those whose bottom or top letterbox band
 * shows picture */
static unsigned leak_frames, leak_bottom, leak_top, leak_banded;
/* full-width bands drawn since the last present over the bottom or top
 * letterbox rows */
static bool band_bottom_drawn, band_top_drawn;
/* "xfersync 1": a scene that follows GPU transfers first waits on the CPU for
 * everything queued (sceGxmFinish and sceGxmTransferFinish) */
static int debug_xfersync;
/* Geometry is kept a quarter internal pixel inside its clip rectangle (or
 * its transfer rectangle). Pixel centres sit half a pixel inside, so no
 * pixel is lost; but a bounding box that ends exactly on a 32-pixel tile
 * boundary makes the SGX process the neighbouring tile too, and that tile
 * then came back with another tile's contents: at 3x the first tile column
 * of the other PS1 buffer (x 320 = 960 internal pixels) showed 32-pixel
 * bands of foreign picture in 40 percent of the frames, never with the
 * margin (0 in 48 probes against 19 in 48). */
#define TILE_MARGIN (0.25f / (float)scale)

static int Sign11(int value) {
    value &= 0x7ff;
    return (value ^ 0x400) - 0x400;
}

static float GridScale(void) {
    return (float)grid_target / (float)grid_source;
}

/* ===== memory ===== */

static void* GpuAlloc(GpuBlock* block, SceKernelMemBlockType type, unsigned size,
                      SceGxmMemoryAttribFlags attribs) {
    unsigned align = type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW ? 256 * 1024 : 4096;
    size = (size + align - 1) & ~(align - 1);
    block->uid = sceKernelAllocMemBlock("mgs_gpu", type, size, NULL);
    if (block->uid < 0) {
        ERRORF("sceKernelAllocMemBlock(%u) 0x%08X", size, (unsigned)block->uid);
        return NULL;
    }
    sceKernelGetMemBlockBase(block->uid, &block->base);
    if (sceGxmMapMemory(block->base, size, attribs) < 0) {
        ERRORF("sceGxmMapMemory failed");
        return NULL;
    }
    return block->base;
}

static void* UsseAlloc(GpuBlock* block, unsigned size, unsigned* offset,
                       bool fragment) {
    size = (size + 4095) & ~4095u;
    block->uid = sceKernelAllocMemBlock("mgs_usse", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                                        size, NULL);
    if (block->uid < 0) {
        return NULL;
    }
    sceKernelGetMemBlockBase(block->uid, &block->base);
    if (fragment) {
        sceGxmMapFragmentUsseMemory(block->base, size, offset);
    } else {
        sceGxmMapVertexUsseMemory(block->base, size, offset);
    }
    return block->base;
}

static void* PatcherHostAlloc(void* user, unsigned int size) {
    (void)user;
    return malloc(size);
}

static void PatcherHostFree(void* user, void* mem) {
    (void)user;
    free(mem);
}

/* ===== display ===== */

typedef struct {
    void* address;
} DisplayData;

static void DisplayCallback(const void* callback_data) {
    const DisplayData* data = callback_data;
    SceDisplayFrameBuf frame;
    memset(&frame, 0, sizeof(frame));
    frame.size = sizeof(frame);
    frame.base = data->address;
    frame.pitch = SCREEN_W;
    frame.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    frame.width = SCREEN_W;
    frame.height = SCREEN_H;
    sceDisplaySetFrameBuf(&frame, SCE_DISPLAY_SETBUF_NEXTFRAME);
    if (vsync_wait) {
        sceDisplayWaitVblankStart();
    }
}

/* ===== programs ===== */

/* a vertex program reading the attributes of GxmVertex in `mask` (bit i:
 * names[i]) */
#define ATTRIBUTES_PSX 0x0Fu
#define ATTRIBUTES_FAST 0x03u
#define ATTRIBUTE_W 0x10u
static bool CreatePsxVertexProgram(const SceGxmProgram* gxp, SceGxmShaderPatcherId id,
                                   unsigned mask, SceGxmVertexProgram** out) {
    static const char* const names[5] = {"aPosUV", "aColor", "aExtra", "aTwin", "aW"};
    static const SceGxmAttributeFormat formats[5] = {
        SCE_GXM_ATTRIBUTE_FORMAT_F32, SCE_GXM_ATTRIBUTE_FORMAT_U8N,
        SCE_GXM_ATTRIBUTE_FORMAT_U16, SCE_GXM_ATTRIBUTE_FORMAT_U8, SCE_GXM_ATTRIBUTE_FORMAT_F32};
    static const unsigned short offsets[5] = {0, 16, 20, 24, 28};
    static const unsigned char counts[5] = {4, 4, 2, 4, 1};
    SceGxmVertexAttribute attributes[5];
    SceGxmVertexStream stream = {sizeof(GxmVertex), SCE_GXM_INDEX_SOURCE_INDEX_16BIT};
    int err, count = 0;
    for (int i = 0; i < 5; ++i) {
        const SceGxmProgramParameter* p;
        if (!(mask & (1u << i))) {
            continue;
        }
        p = sceGxmProgramFindParameterByName(gxp, names[i]);
        if (!p) {
            ERRORF("vertex program has no attribute %s", names[i]);
            return false;
        }
        attributes[count].streamIndex = 0;
        attributes[count].offset = offsets[i];
        attributes[count].format = formats[i];
        attributes[count].componentCount = counts[i];
        attributes[count].regIndex = sceGxmProgramParameterGetResourceIndex(p);
        count++;
    }
    err = sceGxmShaderPatcherCreateVertexProgram(patcher, id, attributes, count, &stream, 1,
                                                 out);
    if (err < 0) {
        ERRORF("sceGxmShaderPatcherCreateVertexProgram 0x%08X", (unsigned)err);
        return false;
    }
    return true;
}

/* the fixed-function blending of PROG_TEX_BLEND* for a PS1 mode (see
 * tex_blend_f_cg: the source comes premultiplied by the mode's factor):
 * B/2+F/2 adds the destination times 1 - alpha (128/255), B+F and B+F/4
 * add, B-F subtracts the source from the destination. The alpha written,
 * the mask bit, adds up: 1 (or 128/255) where a texel is drawn, the
 * destination's where it is transparent. */
static SceGxmBlendInfo BlendInfoOf(int mode) {
    SceGxmBlendInfo b;
    memset(&b, 0, sizeof(b));
    b.colorMask = SCE_GXM_COLOR_MASK_ALL;
    b.colorFunc = mode == 2 ? SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT : SCE_GXM_BLEND_FUNC_ADD;
    b.colorSrc = SCE_GXM_BLEND_FACTOR_ONE;
    b.colorDst = mode == 0 ? SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : SCE_GXM_BLEND_FACTOR_ONE;
    b.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
    b.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
    b.alphaDst = SCE_GXM_BLEND_FACTOR_ONE;
    return b;
}

/* a registered fragment program, linked to the vertex program it runs with */
static bool CreateFragProgram(FragProgram* p, const SceGxmProgram* slow_v,
                              const SceGxmProgram* fast_v) {
    const SceGxmProgramParameter* tex;
    SceGxmBlendInfo blend = BlendInfoOf(p->blend > 0 ? p->blend - 1 : 0);
    int err = sceGxmShaderPatcherCreateFragmentProgram(
        patcher, p->id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4, SCE_GXM_MULTISAMPLE_NONE,
        p->blend > 0 ? &blend : NULL, p->slow ? slow_v : fast_v, &p->fp);
    if (err < 0) {
        ERRORF("fragment program %s: 0x%08X", p->name, (unsigned)err);
        return false;
    }
    p->u_mode = sceGxmProgramFindParameterByName(p->gxp, "uMode");
    p->u_blend = sceGxmProgramFindParameterByName(p->gxp, "uBlend");
    p->u_params = sceGxmProgramFindParameterByName(p->gxp, "uParams");
    p->u_clip = sceGxmProgramFindParameterByName(p->gxp, "uClip");
    tex = sceGxmProgramFindParameterByName(p->gxp, p->slow ? "vram" : "tex");
    p->tex_unit = tex ? (int)sceGxmProgramParameterGetResourceIndex(tex) : -1;
    return true;
}

static bool ProgramsComplete(const FragProgram* set) {
    if (!set[PROG_SLOW].u_params || !set[PROG_SLOW].u_clip || set[PROG_SLOW].tex_unit < 0 ||
        set[PROG_TEX].tex_unit < 0 || set[PROG_TEX_NATIVE].tex_unit < 0 ||
        set[PROG_COPY].tex_unit < 0) {
        ERRORF("shader parameters missing");
        return false;
    }
    return true;
}

/* the w programs (see psx_v_w_cg), loaded once when textures are to be
 * corrected: without the option the renderer compiles and runs exactly what
 * it did before. Needs the patcher; runs where GXM is used. */
static bool LoadWPrograms(void) {
    static bool tried;
    bool ok;
    if (programs_w_ready || tried) {
        return programs_w_ready;
    }
    tried = true;
    psx_v_w_gxp = Vita_ShaderGet("psx_v_w", psx_v_w_cg, VITA_SHADER_VERTEX);
    fast_v_w_gxp = Vita_ShaderGet("fast_v_w", fast_v_w_cg, VITA_SHADER_VERTEX);
    ok = psx_v_w_gxp && fast_v_w_gxp;
    for (int i = 0; i < PROG_COUNT; ++i) {
        FragProgram* p = &programs_w[i];
        p->gxp = p->source ? Vita_ShaderGet(p->name, p->source, VITA_SHADER_FRAGMENT)
                           : programs[i].gxp;
        ok &= p->gxp != NULL || p->optional;
    }
    Vita_ShaderReleaseCompiler();
    if (!ok) {
        ERRORF("perspective programs did not compile");
        return false;
    }
    sceGxmShaderPatcherRegisterProgram(patcher, psx_v_w_gxp, &psx_v_w_id);
    sceGxmShaderPatcherRegisterProgram(patcher, fast_v_w_gxp, &fast_v_w_id);
    if (!CreatePsxVertexProgram(psx_v_w_gxp, psx_v_w_id, ATTRIBUTES_PSX | ATTRIBUTE_W, &psx_vp_w) ||
        !CreatePsxVertexProgram(fast_v_w_gxp, fast_v_w_id, ATTRIBUTES_FAST | ATTRIBUTE_W,
                                &fast_vp_w)) {
        return false;
    }
    for (int i = 0; i < PROG_COUNT; ++i) {
        FragProgram* p = &programs_w[i];
        if (!p->gxp || (!p->source && !programs[i].fp)) {
            continue; /* optional, left out */
        }
        if (p->source) {
            sceGxmShaderPatcherRegisterProgram(patcher, p->gxp, &p->id);
        } else {
            p->id = programs[i].id;
        }
        if (!CreateFragProgram(p, psx_v_w_gxp, fast_v_w_gxp)) {
            if (p->optional) {
                p->fp = NULL;
                continue;
            }
            return false;
        }
    }
    if (!ProgramsComplete(programs_w)) {
        return false;
    }
    programs_w_ready = true;
    printf("[gpu] perspective-correct texture programs loaded\n");
    return true;
}

static bool LoadPrograms(void) {
    bool ok = true;
    psx_v_gxp = Vita_ShaderGet("psx_v", psx_v_cg, VITA_SHADER_VERTEX);
    fast_v_gxp = Vita_ShaderGet("fast_v", fast_v_cg, VITA_SHADER_VERTEX);
    present_v_gxp = Vita_ShaderGet("present_v", present_v_cg, VITA_SHADER_VERTEX);
    present_f_gxp = Vita_ShaderGet("present_f", present_f_cg, VITA_SHADER_FRAGMENT);
    clear_f_gxp = Vita_ShaderGet("clear_f", clear_f_cg, VITA_SHADER_FRAGMENT);
    for (int i = 0; i < PROG_COUNT; ++i) {
        programs[i].gxp =
            Vita_ShaderGet(programs[i].name, programs[i].source, VITA_SHADER_FRAGMENT);
        if (!programs[i].gxp && programs[i].optional) {
            ERRORF("fragment program %s did not compile: left out", programs[i].name);
            continue;
        }
        ok &= programs[i].gxp != NULL;
    }
    Vita_ShaderReleaseCompiler();
    if (!ok || !psx_v_gxp || !fast_v_gxp || !present_v_gxp || !present_f_gxp ||
        !clear_f_gxp) {
        return false;
    }
    sceGxmShaderPatcherRegisterProgram(patcher, psx_v_gxp, &psx_v_id);
    sceGxmShaderPatcherRegisterProgram(patcher, fast_v_gxp, &fast_v_id);
    sceGxmShaderPatcherRegisterProgram(patcher, present_v_gxp, &present_v_id);
    sceGxmShaderPatcherRegisterProgram(patcher, present_f_gxp, &present_f_id);
    sceGxmShaderPatcherRegisterProgram(patcher, clear_f_gxp, &clear_f_id);

    if (!CreatePsxVertexProgram(psx_v_gxp, psx_v_id, ATTRIBUTES_PSX, &psx_vp) ||
        !CreatePsxVertexProgram(fast_v_gxp, fast_v_id, ATTRIBUTES_FAST, &fast_vp)) {
        return false;
    }
    for (int i = 0; i < PROG_COUNT; ++i) {
        if (!programs[i].gxp) {
            continue; /* optional, left out */
        }
        sceGxmShaderPatcherRegisterProgram(patcher, programs[i].gxp, &programs[i].id);
        if (!CreateFragProgram(&programs[i], psx_v_gxp, fast_v_gxp)) {
            if (programs[i].optional) {
                programs[i].fp = NULL;
                continue;
            }
            return false;
        }
    }
    if (!ProgramsComplete(programs)) {
        return false;
    }
    {
        const SceGxmProgramParameter* p =
            sceGxmProgramFindParameterByName(present_v_gxp, "aPosUV");
        SceGxmVertexAttribute attribute = {0, 0, SCE_GXM_ATTRIBUTE_FORMAT_F32, 4,
                                           sceGxmProgramParameterGetResourceIndex(p)};
        SceGxmVertexStream stream = {sizeof(QuadVertex), SCE_GXM_INDEX_SOURCE_INDEX_16BIT};
        if (sceGxmShaderPatcherCreateVertexProgram(patcher, present_v_id, &attribute, 1,
                                                   &stream, 1, &present_vp) < 0) {
            ERRORF("present vertex program");
            return false;
        }
    }
    if (sceGxmShaderPatcherCreateFragmentProgram(
            patcher, present_f_id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
            SCE_GXM_MULTISAMPLE_NONE, NULL, present_v_gxp, &present_fp) < 0 ||
        sceGxmShaderPatcherCreateFragmentProgram(
            patcher, clear_f_id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
            SCE_GXM_MULTISAMPLE_NONE, NULL, present_v_gxp, &clear_fp) < 0) {
        ERRORF("presentation fragment programs");
        return false;
    }
    u_clear_color = sceGxmProgramFindParameterByName(clear_f_gxp, "uColor");
    {
        const SceGxmProgramParameter* p = sceGxmProgramFindParameterByName(present_f_gxp, "tex");
        if (!u_clear_color || !p) {
            ERRORF("presentation shader parameters missing");
            return false;
        }
        present_unit = sceGxmProgramParameterGetResourceIndex(p);
    }
    /* texture correction asked for before GXM started (without the GPU
     * thread): its programs now, or the option is dropped */
    if (geom_textures && !LoadWPrograms()) {
        geom_textures = false;
        printf("[gpu] --texture-correction unavailable: drawn without it\n");
    }
    return true;
}

/* ===== initialisation ===== */

static bool CreateRenderTarget(unsigned w, unsigned h, unsigned scenes,
                               SceGxmRenderTarget** target) {
    SceGxmRenderTargetParams params;
    int err;
    memset(&params, 0, sizeof(params));
    params.flags = 0;
    params.width = (uint16_t)w;
    params.height = (uint16_t)h;
    params.scenesPerFrame = (uint16_t)scenes;
    params.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
    params.multisampleLocations = 0;
    params.driverMemBlock = -1;
    err = sceGxmCreateRenderTarget(&params, target);
    if (err < 0) {
        ERRORF("sceGxmCreateRenderTarget(%ux%u) 0x%08X", w, h, (unsigned)err);
        return false;
    }
    return true;
}

static bool InitGxm(void) {
    SceGxmInitializeParams init;
    SceGxmContextParams ctx;
    SceGxmShaderPatcherParams pp;
    unsigned usse_offset, patcher_vertex_offset, patcher_fragment_offset;
    int err;

    memset(&init, 0, sizeof(init));
    init.flags = 0;
    init.displayQueueMaxPendingCount = DISPLAY_MAX_PENDING;
    init.displayQueueCallback = DisplayCallback;
    init.displayQueueCallbackDataSize = sizeof(DisplayData);
    init.parameterBufferSize = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;
    err = sceGxmInitialize(&init);
    if (err < 0) {
        ERRORF("sceGxmInitialize 0x%08X", (unsigned)err);
        return false;
    }

    if (!GpuAlloc(&vdm_ring, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                  SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE, SCE_GXM_MEMORY_ATTRIB_READ) ||
        !GpuAlloc(&vertex_ring, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                  SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE, SCE_GXM_MEMORY_ATTRIB_READ) ||
        !GpuAlloc(&fragment_ring, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                  SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE, SCE_GXM_MEMORY_ATTRIB_READ) ||
        !UsseAlloc(&fragment_usse_ring, SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE,
                   &usse_offset, true)) {
        return false;
    }
    context_host_mem = malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE);
    memset(&ctx, 0, sizeof(ctx));
    ctx.hostMem = context_host_mem;
    ctx.hostMemSize = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
    ctx.vdmRingBufferMem = vdm_ring.base;
    ctx.vdmRingBufferMemSize = SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE;
    ctx.vertexRingBufferMem = vertex_ring.base;
    ctx.vertexRingBufferMemSize = SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE;
    ctx.fragmentRingBufferMem = fragment_ring.base;
    ctx.fragmentRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE;
    ctx.fragmentUsseRingBufferMem = fragment_usse_ring.base;
    ctx.fragmentUsseRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE;
    ctx.fragmentUsseRingBufferOffset = usse_offset;
    err = sceGxmCreateContext(&ctx, &context);
    if (err < 0) {
        ERRORF("sceGxmCreateContext 0x%08X", (unsigned)err);
        return false;
    }

    if (!GpuAlloc(&patcher_buffer, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 64 * 1024,
                  SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE) ||
        !UsseAlloc(&patcher_vertex_usse, 64 * 1024, &patcher_vertex_offset, false) ||
        !UsseAlloc(&patcher_fragment_usse, 64 * 1024, &patcher_fragment_offset, true)) {
        return false;
    }
    memset(&pp, 0, sizeof(pp));
    pp.userData = NULL;
    pp.hostAllocCallback = PatcherHostAlloc;
    pp.hostFreeCallback = PatcherHostFree;
    pp.bufferMem = patcher_buffer.base;
    pp.bufferMemSize = 64 * 1024;
    pp.vertexUsseMem = patcher_vertex_usse.base;
    pp.vertexUsseMemSize = 64 * 1024;
    pp.vertexUsseOffset = patcher_vertex_offset;
    pp.fragmentUsseMem = patcher_fragment_usse.base;
    pp.fragmentUsseMemSize = 64 * 1024;
    pp.fragmentUsseOffset = patcher_fragment_offset;
    err = sceGxmShaderPatcherCreate(&pp, &patcher);
    if (err < 0) {
        ERRORF("sceGxmShaderPatcherCreate 0x%08X", (unsigned)err);
        return false;
    }

    /* the emulated VRAM, at S times the PS1's; rows padded to a power of two
     * (4096 pixels at 3x instead of 3072) */
    scale = requested_scale;
    fb_w = VRAM_W * scale;
    fb_h = VRAM_H * scale;
    fb_stride = 1;
    while (fb_stride < fb_w) {
        fb_stride <<= 1;
    }
    if (vita_gxm_fb_tight) {
        fb_stride = (fb_w + 31u) & ~31u;
    }
    fb_data = GpuAlloc(&fb_block, SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, fb_stride * fb_h * 4,
                       SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE);
    /* GXM reloads a colour surface's tiles at each scene start by sampling
     * its backgroundTex, built by sceGxmColorSurfaceInit. Measured on the
     * console (loadtest, 2026-12-10): with a surface wider than 2048 pixels
     * the reload brings back zeros -- 3072 wide at 3x: every scene after the
     * first one of a frame lost what was drawn in the tiles it touched
     * (black bands across the Codec, its panel lost under the glow composite,
     * stale tiles under the subtitles, streaks in the demo). 2048 wide
     * reloads right whatever the pitch, height or memory block size. So
     * beyond 2048 the surface and render target are 2048 wide, over the same
     * memory, and each scene draws through one of two windows (ChooseWindow) */
    fb_split = fb_w > FB_SURFACE_MAX_W;
    fb_surface_w = fb_split ? FB_SURFACE_MAX_W : fb_w;
    fb_right_x0 = 0;
    if (fb_split) {
        /* the right window starts on the 32-pixel PS1 grid (whole tiles at
         * any scale, the slow shader's dither phase unchanged) */
        unsigned grid = 32u * scale;
        fb_right_x0 = (fb_w - FB_SURFACE_MAX_W + grid - 1) / grid * grid;
    }
    if (!fb_data ||
        !CreateRenderTarget(fb_surface_w, fb_h, FB_SCENES_PER_FRAME, &fb_target)) {
        return false;
    }
    memset(fb_data, 0, fb_stride * fb_h * 4);
    err = sceGxmColorSurfaceInit(&fb_surface, SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR,
                                 SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                                 SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, fb_surface_w, fb_h,
                                 fb_stride, fb_data);
    if (err < 0) {
        ERRORF("fb surface: sceGxmColorSurfaceInit 0x%08X", (unsigned)err);
        return false;
    }
    if (fb_split) {
        printf("[gpu] fb %ux%u drawn through windows of %u pixels at x 0 and %u\n", fb_w, fb_h,
               fb_surface_w, fb_right_x0);
    }
    /* a strided texture keeps its pitch where the min filter and mipmap
     * fields would be: only the mag filter may be set (it filters both ways) */
    err = sceGxmTextureInitLinearStrided(&fb_texture, fb_data,
                                         SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, fb_w, fb_h,
                                         fb_stride * 4);
    if (err < 0) {
        ERRORF("fb texture: sceGxmTextureInitLinearStrided 0x%08X", (unsigned)err);
        return false;
    }
    sceGxmTextureSetUAddrMode(&fb_texture, SCE_GXM_TEXTURE_ADDR_CLAMP);
    sceGxmTextureSetVAddrMode(&fb_texture, SCE_GXM_TEXTURE_ADDR_CLAMP);
    fb_point_texture = fb_texture;
    sceGxmTextureSetMagFilter(&fb_texture, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetMagFilter(&fb_point_texture, SCE_GXM_TEXTURE_FILTER_POINT);

    vram16 = GpuAlloc(&vram_block,
                      vita_gxm_vram_cdram ? SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW
                                          : SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                      VRAM_W * VRAM_H * 2,
                      SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE);
    if (!vram16) {
        return false;
    }
    memset(vram16, 0, VRAM_W * VRAM_H * 2);
    vram_cpu = calloc(VRAM_W * VRAM_H, 2);
    if (!vram_cpu) {
        ERRORF("vram_cpu: out of memory");
        return false;
    }
    for (int i = 0; i < 2; ++i) {
        if (!GpuAlloc(&stage_block[i],
                      vita_gxm_vram_cdram ? SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW
                                          : SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                      STAGE_REGION_BYTES, SCE_GXM_MEMORY_ATTRIB_READ)) {
            return false;
        }
    }
    stage_cursor = stage_block[0].base;
    stage_end = stage_cursor + STAGE_REGION_BYTES;
    /* three views of the same memory: ABGR1555 (15-bit pages, copies, and
     * the slow path's raw words: see VramWord in vita_gxm_shaders.h), and
     * the 4- and 8-bit pages as paletted textures, one VRAM row (2048 bytes)
     * being 4096 P4 or 2048 P8 texels */
    {
        struct {
            SceGxmTexture* texture;
            SceGxmTextureFormat format;
            unsigned width;
        } views[3] = {
            {&vram_texture, SCE_GXM_TEXTURE_FORMAT_U1U5U5U5_ABGR, VRAM_W},
            {&vram_p4, SCE_GXM_TEXTURE_FORMAT_P4_ABGR, VRAM_W * 4},
            {&vram_p8, SCE_GXM_TEXTURE_FORMAT_P8_ABGR, VRAM_W * 2},
        };
        for (int i = 0; i < 3; ++i) {
            err = sceGxmTextureInitLinear(views[i].texture, vram16, views[i].format,
                                          views[i].width, VRAM_H, 0);
            if (err < 0) {
                ERRORF("VRAM view %d: sceGxmTextureInitLinear 0x%08X", i, (unsigned)err);
                return false;
            }
            sceGxmTextureSetMinFilter(views[i].texture, SCE_GXM_TEXTURE_FILTER_POINT);
            sceGxmTextureSetMagFilter(views[i].texture, SCE_GXM_TEXTURE_FILTER_POINT);
            sceGxmTextureSetUAddrMode(views[i].texture, SCE_GXM_TEXTURE_ADDR_CLAMP);
            sceGxmTextureSetVAddrMode(views[i].texture, SCE_GXM_TEXTURE_ADDR_CLAMP);
        }
    }
    for (int i = 0; i < 2; ++i) {
        if (!GpuAlloc(&palette_block[i],
                      vita_gxm_vram_cdram ? SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW
                                          : SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                      PALETTE_REGION_BYTES, SCE_GXM_MEMORY_ATTRIB_READ)) {
            return false;
        }
    }
    palette_cursor = palette_block[0].base;
    palette_end = palette_cursor + PALETTE_REGION_BYTES;

    /* display */
    if (!CreateRenderTarget(SCREEN_W, SCREEN_H, 1, &display_target)) {
        return false;
    }
    for (int i = 0; i < DISPLAY_BUFFERS; ++i) {
        void* data = GpuAlloc(&display_block[i], SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                              SCREEN_W * SCREEN_H * 4,
                              SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE);
        if (!data) {
            return false;
        }
        memset(data, 0, SCREEN_W * SCREEN_H * 4);
        sceGxmColorSurfaceInit(&display_surface[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8,
                               SCE_GXM_COLOR_SURFACE_LINEAR,
                               SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                               SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, SCREEN_W, SCREEN_H,
                               SCREEN_W, data);
        sceGxmSyncObjectCreate(&display_sync[i]);
    }

    /* geometry memory */
    indices = GpuAlloc(&index_block, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                       (MAX_BATCH + 1) * 2, SCE_GXM_MEMORY_ATTRIB_READ);
    if (!indices) {
        return false;
    }
    for (unsigned i = 0; i <= MAX_BATCH; ++i) {
        indices[i] = (uint16_t)i;
    }
    for (int i = 0; i < 2; ++i) {
        if (!GpuAlloc(&vertex_block[i], SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
                      VERTEX_REGION_BYTES, SCE_GXM_MEMORY_ATTRIB_READ)) {
            return false;
        }
    }
    notify_region = sceGxmGetNotificationRegion();
    for (int i = 0; i < 2; ++i) {
        frame_notify[i].address = notify_region + i;
        frame_notify[i].value = 0;
        notify_region[i] = 0;
    }
    frame_parity = 0;
    vertex_cursor = vertex_block[0].base;
    vertex_end = vertex_cursor + VERTEX_REGION_BYTES;
    batch_start = (GxmVertex*)vertex_cursor;
    batch_count = 0;

    if (!LoadPrograms()) {
        return false;
    }
    INFOF("GXM renderer: internal resolution %ux (%ux%u, pitch %u)", scale, fb_w, fb_h, fb_stride);
    return true;
}

/* ===== tiles ===== */

static void TileRange(int x0, int y0, int x1, int y1, int* tx0, int* ty0, int* tx1,
                      int* ty1) {
    *tx0 = CLAMP(x0, 0, VRAM_W - 1) >> TILE_SHIFT;
    *ty0 = CLAMP(y0, 0, VRAM_H - 1) >> TILE_SHIFT;
    *tx1 = CLAMP(x1, 0, VRAM_W - 1) >> TILE_SHIFT;
    *ty1 = CLAMP(y1, 0, VRAM_H - 1) >> TILE_SHIFT;
}

/* the bits of tile columns tx0..tx1 that fall in word `word` of a row */
static uint32_t WordMask(int word, int tx0, int tx1) {
    int lo = tx0 - word * 32, hi = tx1 - word * 32;
    uint32_t mask;
    lo = lo < 0 ? 0 : lo;
    hi = hi > 31 ? 31 : hi;
    if (hi < lo) {
        return 0;
    }
    mask = hi == 31 ? 0xFFFFFFFFu : ((1u << (hi + 1)) - 1);
    return mask & ~((1u << lo) - 1);
}

/* inclusive native rectangle against a tile set */
static bool TilesHit(TileSet set, int x0, int y0, int x1, int y1) {
    int tx0, ty0, tx1, ty1;
    if (x1 < x0 || y1 < y0) {
        return false;
    }
    TileRange(x0, y0, x1, y1, &tx0, &ty0, &tx1, &ty1);
    for (int word = tx0 >> 5; word <= tx1 >> 5; ++word) {
        uint32_t mask = WordMask(word, tx0, tx1);
        for (int ty = ty0; ty <= ty1; ++ty) {
            if (set[ty][word] & mask) {
                return true;
            }
        }
    }
    return false;
}

static void TilesMark(TileSet set, int x0, int y0, int x1, int y1) {
    int tx0, ty0, tx1, ty1;
    if (x1 < x0 || y1 < y0) {
        return;
    }
    TileRange(x0, y0, x1, y1, &tx0, &ty0, &tx1, &ty1);
    for (int word = tx0 >> 5; word <= tx1 >> 5; ++word) {
        uint32_t mask = WordMask(word, tx0, tx1);
        for (int ty = ty0; ty <= ty1; ++ty) {
            set[ty][word] |= mask;
        }
    }
}

/* clears the tiles a rectangle covers entirely */
static void TilesClearCovered(TileSet set, int x, int y, int w, int h) {
    int tx0 = (x + TILE_SIZE - 1) >> TILE_SHIFT, ty0 = (y + TILE_SIZE - 1) >> TILE_SHIFT;
    int tx1 = ((x + w) >> TILE_SHIFT) - 1, ty1 = ((y + h) >> TILE_SHIFT) - 1;
    if (tx1 < tx0 || ty1 < ty0) {
        return;
    }
    tx0 = CLAMP(tx0, 0, TILES_X - 1);
    tx1 = CLAMP(tx1, 0, TILES_X - 1);
    ty0 = CLAMP(ty0, 0, TILES_Y - 1);
    ty1 = CLAMP(ty1, 0, TILES_Y - 1);
    for (int word = tx0 >> 5; word <= tx1 >> 5; ++word) {
        uint32_t mask = WordMask(word, tx0, tx1);
        for (int ty = ty0; ty <= ty1; ++ty) {
            set[ty][word] &= ~mask;
        }
    }
}

/* queued GPU transfers into vram16, whichever frame queued them */
static bool PendingHit(int x0, int y0, int x1, int y1) {
    return TilesHit(vram_pending[0], x0, y0, x1, y1) || TilesHit(vram_pending[1], x0, y0, x1, y1);
}

/* ----- what the current scene writes ----- */

static void SceneReset(void) {
    for (int y = scene_y0; y <= scene_y1; ++y) {
        scene_x0[y] = INT16_MAX;
        scene_x1[y] = -1;
    }
    scene_y0 = VRAM_H;
    scene_y1 = -1;
    for (int y = solid_y0; y <= solid_y1; ++y) {
        solid_x0[y] = INT16_MAX;
        solid_x1[y] = -1;
    }
    solid_y0 = VRAM_H;
    solid_y1 = -1;
    for (int y = fbread_y0; y <= fbread_y1; ++y) {
        fbread_x0[y] = INT16_MAX;
        fbread_x1[y] = -1;
    }
    fbread_y0 = VRAM_H;
    fbread_y1 = -1;
}

static void SceneMark(int x0, int y0, int x1, int y1) {
    x0 = CLAMP(x0, 0, VRAM_W - 1);
    x1 = CLAMP(x1, 0, VRAM_W - 1);
    y0 = CLAMP(y0, 0, VRAM_H - 1);
    y1 = CLAMP(y1, 0, VRAM_H - 1);
    if (x1 < x0 || y1 < y0) {
        return;
    }
    for (int y = y0; y <= y1; ++y) {
        if (x0 < scene_x0[y]) {
            scene_x0[y] = (int16_t)x0;
        }
        if (x1 > scene_x1[y]) {
            scene_x1[y] = (int16_t)x1;
        }
    }
    scene_y0 = SDL_min(scene_y0, y0);
    scene_y1 = SDL_max(scene_y1, y1);
    if (marking_fb_polygon) {
        return;
    }
    for (int y = y0; y <= y1; ++y) {
        if (x0 < solid_x0[y]) {
            solid_x0[y] = (int16_t)x0;
        }
        if (x1 > solid_x1[y]) {
            solid_x1[y] = (int16_t)x1;
        }
    }
    solid_y0 = SDL_min(solid_y0, y0);
    solid_y1 = SDL_max(solid_y1, y1);
}

static bool SceneHit(int x0, int y0, int x1, int y1) {
    y0 = SDL_max(y0, scene_y0);
    y1 = SDL_min(y1, scene_y1);
    for (int y = y0; y <= y1; ++y) {
        if (scene_x1[y] >= x0 && scene_x0[y] <= x1) {
            return true;
        }
    }
    return false;
}

/* the same for what a polygon sampling fb needs to see (see solid_x0) */
static bool SceneHitSolid(int x0, int y0, int x1, int y1) {
    y0 = SDL_max(y0, solid_y0);
    y1 = SDL_min(y1, solid_y1);
    for (int y = y0; y <= y1; ++y) {
        if (solid_x1[y] >= x0 && solid_x0[y] <= x1) {
            return true;
        }
    }
    return false;
}

/* texels the current scene sampled from fb (see fbread_x0) */
static void FbReadMark(int x0, int y0, int x1, int y1) {
    x0 = CLAMP(x0, 0, VRAM_W - 1);
    x1 = CLAMP(x1, 0, VRAM_W - 1);
    y0 = CLAMP(y0, 0, VRAM_H - 1);
    y1 = CLAMP(y1, 0, VRAM_H - 1);
    if (x1 < x0 || y1 < y0) {
        return;
    }
    for (int y = y0; y <= y1; ++y) {
        if (x0 < fbread_x0[y]) {
            fbread_x0[y] = (int16_t)x0;
        }
        if (x1 > fbread_x1[y]) {
            fbread_x1[y] = (int16_t)x1;
        }
    }
    fbread_y0 = SDL_min(fbread_y0, y0);
    fbread_y1 = SDL_max(fbread_y1, y1);
}

static bool FbReadHit(int x0, int y0, int x1, int y1) {
    y0 = SDL_max(y0, fbread_y0);
    y1 = SDL_min(y1, fbread_y1);
    for (int y = y0; y <= y1; ++y) {
        if (fbread_x1[y] >= x0 && fbread_x0[y] <= x1) {
            return true;
        }
    }
    return false;
}

/* ===== scenes ===== */

/* the drawing area in native coordinates, x1 and y1 exclusive */
static void ClipBounds(float* x0, float* y0, float* x1, float* y1) {
    float ax0 = (float)area_start.x, ax1 = (float)(area_end.x + 1);
    if (frame_transform_clip && !frame_transform_bypass) {
        ax0 = floorf(frame_centre_x + (ax0 - frame_centre_x) * frame_scale_x + 0.5f);
        ax1 = floorf(frame_centre_x + (ax1 - frame_centre_x) * frame_scale_x + 0.5f);
    }
    *x0 = SDL_max(ax0, 0.0f);
    *y0 = (float)SDL_max(area_start.y, 0);
    *x1 = SDL_min(ax1, (float)VRAM_W);
    *y1 = (float)SDL_min(area_end.y + 1, VRAM_H);
    /* kept a quarter fb pixel inside: see TILE_MARGIN */
    *x0 += TILE_MARGIN;
    *y0 += TILE_MARGIN;
    *x1 -= TILE_MARGIN;
    *y1 -= TILE_MARGIN;
}

static void UpdateClipUniform(void) {
    float x0, y0, x1, y1;
    ClipBounds(&x0, &y0, &x1, &y1);
    clip_uniform[0] = x0 * scale - (float)win_fx0;
    clip_uniform[1] = y0 * scale - (float)win_fy0;
    clip_uniform[2] = x1 * scale - (float)win_fx0;
    clip_uniform[3] = y1 * scale - (float)win_fy0;
    clip_dirty = false;
}

static void FlushBatch(void) {
    const DrawState* s = &batch_state;
    /* 0 the ordinary programs, 1 the w ones, only for the batches whose
     * vertices have w (corrected textures): everything else is drawn by the
     * same programs as without the option */
    int set = s->persp && UseWPrograms() ? 1 : 0;
    const FragProgram* p = set ? &programs_w[s->prog] : &programs[s->prog];
    int prog = s->prog + set * PROG_COUNT;
    if (!batch_count) {
        return;
    }
    if (ab_phase && (ab_test == 6 || (ab_test == 4 && s->view == VIEW_FB) ||
                     (ab_test == 5 && s->blend != BLEND_NONE))) {
        batch_start += batch_count;
        vertex_cursor = (uint8_t*)batch_start;
        batch_count = 0;
        return;
    }
    if (bound_prog != prog) {
        static SceGxmVertexProgram** const vertex[2][2] = {{&fast_vp, &psx_vp},
                                                            {&fast_vp_w, &psx_vp_w}};
        sceGxmSetVertexProgram(context, *vertex[set][p->slow]);
        sceGxmSetFragmentProgram(context, p->fp);
        bound_prog = prog;
    }
    if (p->tex_unit >= 0) {
        if (s->view == VIEW_P4 || s->view == VIEW_P8) {
            SceGxmTexture texture = s->view == VIEW_P4 ? vram_p4 : vram_p8;
            sceGxmTextureSetPalette(&texture, s->palette);
            sceGxmSetFragmentTexture(context, (unsigned)p->tex_unit, &texture);
        } else if (s->view == VIEW_FB) {
            sceGxmSetFragmentTexture(context, (unsigned)p->tex_unit, &fb_point_texture);
        } else if (s->view == VIEW_STAGE) {
            sceGxmSetFragmentTexture(context, (unsigned)p->tex_unit,
                                     (const SceGxmTexture*)s->palette);
        } else {
            sceGxmSetFragmentTexture(context, (unsigned)p->tex_unit, &vram_texture);
        }
    }
    if (p->slow) {
        void* uniforms;
        float params[4];
        if (clip_dirty) {
            UpdateClipUniform();
        }
        params[0] = s->set_mask ? 1.0f : 0.0f;
        params[1] = s->check_mask ? 1.0f : 0.0f;
        params[2] = (float)scale;
        params[3] = (float)vita_gxm_debug_mode;
        sceGxmReserveFragmentDefaultUniformBuffer(context, &uniforms);
        sceGxmSetUniformDataF(uniforms, p->u_params, 0, 4, params);
        sceGxmSetUniformDataF(uniforms, p->u_clip, 0, 4, clip_uniform);
    } else if (p->u_mode || p->u_blend) {
        /* destination and source factors of the four PS1 modes, then none */
        static const float blends[5][4] = {
            {0.5f, 0.5f, 0, 0}, {1, 1, 0, 0}, {1, -1, 0, 0}, {1, 0.25f, 0, 0}, {0, 1, 0, 0}};
        /* PROG_TEX_BLEND*: the source factor, premultiplied (the subtraction
         * is the blend function's), and the alpha written (see BlendInfoOf) */
        static const float fixed_blends[4][4] = {
            {0, 0.5f, 128.0f / 255.0f, 0}, {0, 1, 1, 0}, {0, 1, 1, 0}, {0, 0.25f, 1, 0}};
        float mode[4] = {255.0f / 128.0f, s->set_mask ? 1.0f : 0.0f,
                         s->check_mask ? 0.5f : 2.0f, 0.0f};
        void* uniforms;
        sceGxmReserveFragmentDefaultUniformBuffer(context, &uniforms);
        if (p->u_mode) {
            sceGxmSetUniformDataF(uniforms, p->u_mode, 0, 4, mode);
        }
        if (p->u_blend) {
            sceGxmSetUniformDataF(uniforms, p->u_blend, 0, 4,
                                  IS_TEX_BLEND(s->prog) ? fixed_blends[BLEND_MODE_OF(s->prog)]
                                                        : blends[s->blend]);
        }
    }
    sceGxmSetVertexStream(context, 0, batch_start);
    sceGxmDraw(context, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, indices,
               batch_count);
    stats.draws++;
    batch_start += batch_count;
    vertex_cursor = (uint8_t*)batch_start;
    batch_count = 0;
}

static bool SameState(const DrawState* a, const DrawState* b) {
    return a->prog == b->prog && a->view == b->view && a->blend == b->blend &&
           a->set_mask == b->set_mask && a->check_mask == b->check_mask &&
           a->palette == b->palette && a->persp == b->persp;
}

/* the vertices reserved next are drawn with this state */
static void UseState(const DrawState* s) {
    if (batch_count && !SameState(s, &batch_state)) {
        FlushBatch();
    }
    batch_state = *s;
}

/* no depth surface: every fragment must pass, front- or back-facing */
static void SetFixedState(void) {
    sceGxmSetCullMode(context, SCE_GXM_CULL_NONE);
    sceGxmSetFrontDepthFunc(context, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetBackDepthFunc(context, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(context, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetBackDepthWriteEnable(context, SCE_GXM_DEPTH_WRITE_DISABLED);
}

/* coloured samples in the bottom letterbox rows (186..222) of the PS1 buffer
 * at native x bx, read from memory (the GPU must be idle); map = row 190 */
static int ProbeBand(int bx, char* map) {
    const uint32_t* fb = fb_data;
    int colored = 0, n = 0;
    for (int row = 186; row <= 222; row += 4) {
        const uint32_t* line = fb + (size_t)row * scale * fb_stride + (size_t)bx * scale;
        for (int i = 0; i < 320 * (int)scale; i += 4) {
            uint32_t c = line[i];
            int r = (int)(c & 255), g = (int)((c >> 8) & 255), b = (int)((c >> 16) & 255);
            int mx = SDL_max(r, SDL_max(g, b)), mn = SDL_min(r, SDL_min(g, b));
            bool col = mx > 24 && mx - mn > 24;
            colored += col;
            if (row == 190 && map && n < 250) {
                map[n++] = mx <= 24 ? '.' : col ? 'C' : 'w';
            }
        }
    }
    if (map) {
        map[n] = 0;
    }
    return colored;
}

static int DrawBufferX(void) { return area_start.x >= 320 ? 320 : 0; }

static void SyncProbe(void) {
    sceGxmFinish(context);
    sceGxmTransferFinish();
    if (probe_n < PROBE_MAX) {
        probe_count[probe_n] = ProbeBand(DrawBufferX(), probe_map[probe_n]);
        probe_n++;
    }
}

static void NeedRect(float x0, float y0, float x1, float y1) {
    need_x0 = x0;
    need_y0 = y0;
    need_x1 = x1;
    need_y1 = y1;
}

/* fb_split: the fixed window (its fb x) the needed rectangle draws through:
 * the left one (x 0, the PS1 frame buffers) unless the rectangle reaches past
 * it and fits the right one; one wider than both (a drawing area of more
 * than 341 PS1 columns across x 682) is clipped to the left window */
static int SplitWindowX0(void) {
    if (need_x1 * scale <= (float)fb_surface_w) {
        return 0;
    }
    if (need_x0 * scale >= (float)fb_right_x0) {
        return (int)fb_right_x0;
    }
    return 0;
}

static bool NeedInWindow(void) {
    if (fb_split && !TightWindows()) {
        return SplitWindowX0() == win_fx0;
    }
    return need_x0 * scale >= win_fx0 && need_y0 * scale >= win_fy0 &&
           need_x1 * scale <= win_fx1 && need_y1 * scale <= win_fy1;
}

/* the window around the needed rectangle: its corner on a 32-pixel PS1 grid
 * (whole tiles at any scale, and the slow shader's dither phase, which comes
 * from the window-relative __pixel_x, unchanged), its size in whole tiles */
static void ChooseWindow(void) {
    int x0, y0;
    if (fb_split && !TightWindows()) {
        win_fx0 = SplitWindowX0();
        win_fx1 = win_fx0 ? (int)fb_w : (int)fb_surface_w;
        win_fy0 = 0;
        win_fy1 = (int)fb_h;
        if (need_x1 * scale > (float)win_fx1 + 0.5f) {
            if (!stats_split_clipped) {
                printf("[gpu] drawing area %.0f-%.0f wider than a fb window: clipped\n", need_x0,
                       need_x1);
            }
            stats_split_clipped++;
        }
        return;
    }
    if (!WindowsOn()) {
        win_fx0 = win_fy0 = 0;
        win_fx1 = (int)fb_w;
        win_fy1 = (int)fb_h;
        return;
    }
    x0 = CLAMP((int)floorf(need_x0), 0, VRAM_W - 1) & ~31;
    y0 = CLAMP((int)floorf(need_y0), 0, VRAM_H - 1) & ~31;
    win_fx0 = x0 * (int)scale;
    win_fy0 = y0 * (int)scale;
    win_fx1 = SDL_min((((int)ceilf(need_x1 * scale)) + 31) & ~31, (int)fb_w);
    win_fy1 = SDL_min((((int)ceilf(need_y1 * scale)) + 31) & ~31, (int)fb_h);
    win_fx1 = SDL_min(win_fx1, win_fx0 + (int)fb_surface_w); /* the surface's width */
    if (win_fx1 <= win_fx0) {
        win_fx1 = SDL_min(win_fx0 + 32, (int)fb_w);
    }
    if (win_fy1 <= win_fy0) {
        win_fy1 = SDL_min(win_fy0 + 32, (int)fb_h);
    }
}

static void BeginFbScene(void) {
    if (in_scene) {
        return;
    }
    if (debug_syncprobe && fb_scenes_this_frame > 0) {
        SyncProbe();
    }
    fb_scenes_this_frame++;
    {
        /* Consecutive scenes on fb must not overlap: on the four cores, the
         * next scene could load a tile (the surface's previous contents)
         * before the previous scene stored it, then store the stale tile
         * back -- 32-pixel bands of old picture at the buffer edges. Each
         * scene therefore waits for the one before it. */
        if (transfer_pending && debug_xfersync) {
            sceGxmFinish(context);
            sceGxmTransferFinish();
        }
        unsigned flags = (debug_deps ? SCE_GXM_SCENE_FRAGMENT_SET_DEPENDENCY |
                                           (dependency_pending ? SCE_GXM_SCENE_VERTEX_WAIT_FOR_DEPENDENCY : 0)
                                     : 0) |
                         (transfer_pending ? SCE_GXM_SCENE_FRAGMENT_TRANSFER_SYNC : 0);
        SceGxmValidRegion region;
        const SceGxmValidRegion* valid = NULL;
        const SceGxmColorSurface* surface = &fb_surface;
        int err;
        ChooseWindow();
        if (WindowsOn()) {
            region.xMax = (uint32_t)(win_fx1 - win_fx0 - 1);
            region.yMax = (uint32_t)(win_fy1 - win_fy0 - 1);
            fb_window_surface = fb_surface;
            sceGxmColorSurfaceSetData(&fb_window_surface,
                                      (uint32_t*)fb_data + (size_t)win_fy0 * fb_stride + win_fx0);
            surface = &fb_window_surface;
            valid = &region;
        }
        err = sceGxmBeginScene(context, flags, fb_target, valid, NULL, NULL, surface, NULL);
        static bool reported;
        if (err < 0 && !reported) {
            ERRORF("sceGxmBeginScene(fb) 0x%08X", (unsigned)err);
            reported = true;
        }
        if (Tracing()) {
            TraceLine("[trace] scene begin%s%s window %d,%d-%d,%d\n", dependency_pending ? " wait" : "",
                      transfer_pending ? " xfer" : "", win_fx0, win_fy0, win_fx1, win_fy1);
        }
        transfer_pending = false; /* later scenes run after this one */
    }
    in_scene = true;
    dependency_pending = true;
    SceneReset();
    stats.scenes++;
    /* positions are fb pixels: the window's corner becomes the origin */
    sceGxmSetViewport(context, fb_w * 0.5f - (float)win_fx0, fb_w * 0.5f,
                      fb_h * 0.5f - (float)win_fy0, fb_h * 0.5f, 0.5f, 0.5f);
    SetFixedState();
    bound_prog = -1;
    clip_dirty = true; /* the slow path's clip is window-relative */
}

static void EndScene(void) {
    if (!in_scene) {
        return;
    }
    FlushBatch();
    sceGxmEndScene(context, NULL, NULL);
    in_scene = false;
    if (scene_y1 >= scene_y0) {
        /* how far from the origin the scene drew (a valid region starts there) */
        int xmax = -1;
        for (int y = scene_y0; y <= scene_y1; ++y) {
            xmax = SDL_max(xmax, scene_x1[y]);
        }
        extent_scenes++;
        extent_inside += xmax < 640 && scene_y1 < 256;
        extent_xmax = SDL_max(extent_xmax, xmax);
        extent_ymax = SDL_max(extent_ymax, scene_y1);
    }
    if (vita_gxm_gpu_timing == 2) {
        uint64_t t = Vita_ProfileNow();
        unsigned rank = fb_scenes_this_frame ? fb_scenes_this_frame - 1 : 0;
        sceGxmFinish(context);
        rank = rank > 2 ? 2 : rank;
        gpu_scene_us[ab_test ? ab_phase : 0][rank] += Vita_ProfileNow() - t;
        gpu_scene_n[ab_test ? ab_phase : 0][rank]++;
    }
    if (Tracing()) {
        TraceLine("[trace] scene end\n");
    }
    if (upload_count) {
        IssueUploads(); /* after the draws that read the words they replace */
    }
}

/* full GPU waits by cause, for the stats report: who, count, microseconds */
static struct {
    const char* who;
    unsigned n;
    uint64_t us;
} finish_causes[12];

static void CountFinish(const char* who, uint64_t us) {
    for (unsigned i = 0; i < sizeof(finish_causes) / sizeof(finish_causes[0]); ++i) {
        if (!finish_causes[i].who || strcmp(finish_causes[i].who, who) == 0) {
            finish_causes[i].who = who;
            finish_causes[i].n++;
            finish_causes[i].us += us;
            return;
        }
    }
}

/* everything queued has run (staged writes included): vram16 may be
 * rewritten anywhere */
static void FinishGpuAt(const char* who) {
    uint64_t t0;
    FlushMoves();
    if (Tracing()) {
        TraceLine("[trace] finish (%s)\n", who);
    }
    t0 = Vita_ProfileNow();
    EndScene();
    if (upload_count) {
        IssueUploads(); /* none should be left without a scene: safety */
    }
    sceGxmFinish(context);
    sceGxmTransferFinish();
    Vita_ProfileAdd(VPROF_GPUWAIT, Vita_ProfileNow() - t0);
    CountFinish(who, Vita_ProfileNow() - t0);
    memset(reads_now, 0, sizeof(reads_now));
    memset(reads_prev, 0, sizeof(reads_prev));
    memset(vram_pending, 0, sizeof(vram_pending)); /* both frames' */
    memset(vram_staged, 0, sizeof(vram_staged));   /* issued by EndScene */
    transfer_pending = false;
    /* nothing reads the staged words any more */
    stage_cursor = stage_block[frame_parity].base;
    stage_end = stage_cursor + STAGE_REGION_BYTES;
    stage_texture_count = 0;
    stats.finishes++;
}
#define FinishGpu() FinishGpuAt(__func__)

static GxmVertex* Reserve(unsigned count) {
    if (batch_count + count > MAX_BATCH) {
        FlushBatch();
    }
    if ((uint8_t*)(batch_start + batch_count + count) > vertex_end) {
        /* this frame's vertex region is full: drain the GPU and reuse it */
        FinishGpu();
        vertex_cursor = vertex_block[frame_parity].base;
        batch_start = (GxmVertex*)vertex_cursor;
        batch_count = 0;
    }
    if (in_scene && WindowsOn() && !NeedInWindow()) {
        EndScene(); /* draws the batch so far in the old window */
        stats.window_breaks++;
    }
    if (debug_break_every && in_scene && ++debug_break_count >= debug_break_every) {
        debug_break_count = 0;
        EndScene();
        stats.breaks++;
    }
    BeginFbScene();
    GxmVertex* out = batch_start + batch_count;
    batch_count += count;
    return out;
}

/* ===== resolving fb into vram16 ===== */

static void ResolveTile(int tx, int ty) {
    const uint32_t* fb = fb_data;
    for (int y = ty * TILE_SIZE; y < (ty + 1) * TILE_SIZE; ++y) {
        const uint32_t* row = fb + (size_t)y * scale * fb_stride;
        uint16_t* out = vram16 + (size_t)y * VRAM_W;
        uint16_t* cpu = vram_cpu + (size_t)y * VRAM_W;
        for (int x = tx * TILE_SIZE; x < (tx + 1) * TILE_SIZE; ++x) {
            uint32_t c = row[(size_t)x * scale]; /* ABGR: R in the low byte */
            out[x] = cpu[x] = (uint16_t)(((c >> 3) & 31) | (((c >> 11) & 31) << 5) |
                                         (((c >> 19) & 31) << 10) | ((c >> 31) << 15));
        }
        row_gen[y]++;
        band_gen[y >> 3]++;
    }
}

static void RowsChanged(int y, int h) {
    for (int row = y; row < y + h && row < VRAM_H; ++row) {
        row_gen[row]++;
        band_gen[row >> 3]++;
    }
}

/* brings vram16 up to date with what the GPU drew in a native rectangle */
static void Resolve(int x0, int y0, int x1, int y1) {
    int tx0, ty0, tx1, ty1;
    if (!TilesHit(gpu_dirty, x0, y0, x1, y1)) {
        return;
    }
    FinishGpu();
    stats.resolves++;
    TileRange(x0, y0, x1, y1, &tx0, &ty0, &tx1, &ty1);
    for (int ty = ty0; ty <= ty1; ++ty) {
        for (int tx = tx0; tx <= tx1; ++tx) {
            uint32_t bit = 1u << (tx & 31);
            if (gpu_dirty[ty][tx >> 5] & bit) {
                ResolveTile(tx, ty);
                gpu_dirty[ty][tx >> 5] &= ~bit;
                stats.resolved_tiles++;
            }
        }
    }
}

/* before the CPU writes the VRAM (vram_cpu, then vram16 through SyncWrite):
 * the queued moves into or out of the region go first */
static void PrepareCpuWrite(int x0, int y0, int x1, int y1) {
    if (MovesTouch(x0, y0, x1, y1)) {
        FlushMoves();
    }
}

/* whether a CPU write to the region must be staged: queued work still reads
 * its vram16 words, a queued transfer still writes them, or a staged write
 * still waits for them. Writing over them made the item window and the
 * thermal goggles wait for the GPU five or six times each, a frame of about
 * 30 ms (2026-12-11). */
static bool CpuWriteStaged(int x0, int y0, int x1, int y1) {
    return TilesHit(reads_now, x0, y0, x1, y1) || TilesHit(reads_prev, x0, y0, x1, y1) ||
           PendingHit(x0, y0, x1, y1) || TilesHit(vram_staged, x0, y0, x1, y1);
}

/* before the CPU reads vram_cpu: the queued moves into the region go first
 * (it has every other write already) */
static void PrepareCpuRead(int x0, int y0, int x1, int y1) {
    if (MovesWrite(x0, y0, x1, y1)) {
        FlushMoves();
    }
}

/* ===== palettes ===== */

static void ResetPalettes(void) {
    palette_cursor = palette_block[frame_parity].base;
    palette_end = palette_cursor + PALETTE_REGION_BYTES;
    palette_epoch++;
}

/* the GXM palette of a CLUT (depth 0: 16 entries, 1: 256), converted once
 * per frame and CLUT content: ABGR8888, alpha = STP bit, 0x0000 -> all 0.
 * The CLUT itself must be up to date in vram16 (resolved). */
static const void* GetPalette(uint16_t clut, int depth) {
    int cx = (clut & 63) * 16, cy = (clut >> 6) & 511;
    unsigned entries = depth ? 256 : 16;
    uint32_t key = (uint32_t)clut | ((uint32_t)(depth + 1) << 16);
    PaletteEntry* e = &palette_cache[(clut ^ (clut >> 9) ^ ((unsigned)depth << 9)) &
                                     (PALETTE_CACHE - 1)];
    uint32_t* out;
    PrepareCpuRead(cx, cy, SDL_min(cx + (int)entries - 1, VRAM_W - 1), cy);
    if (e->key == key && e->epoch == palette_epoch && e->gen == row_gen[cy]) {
        last_palette_opaque = e->opaque;
        last_palette_all_stp = e->all_stp;
        last_palette_transp4 = e->transp4;
        last_palette_transp8 = e->transp8;
        return e->data;
    }
    if (palette_cursor + entries * 4 > palette_end) {
        /* this frame's palette region is full: drain the GPU and reuse it */
        FinishGpu();
        ResetPalettes();
    }
    out = (uint32_t*)palette_cursor;
    palette_cursor += entries * 4 < 64 ? 64 : entries * 4; /* 64-byte aligned */
    {
        const uint16_t* row = vram_cpu + (size_t)cy * VRAM_W;
        for (unsigned i = 0; i < entries; ++i) {
            uint16_t w = row[(cx + i) & (VRAM_W - 1)];
            uint32_t r = w & 31, g = (w >> 5) & 31, b = (w >> 10) & 31;
            r = (r << 3) | (r >> 2);
            g = (g << 3) | (g >> 2);
            b = (b << 3) | (b >> 2);
            out[i] = r | (g << 8) | (b << 16) | (w & 0x8000 ? 0xFF000000u : 0);
        }
    }
    e->key = key;
    e->epoch = palette_epoch;
    e->gen = row_gen[cy];
    e->data = out;
    {
        const uint16_t* row = vram_cpu + (size_t)cy * VRAM_W;
        bool opaque = true, all_stp = true;
        for (unsigned i = 0; i < entries; ++i) {
            uint16_t w = row[(cx + i) & (VRAM_W - 1)];
            opaque &= w != 0;
            all_stp &= w == 0 || (w & 0x8000) != 0;
        }
        e->opaque = opaque;
        e->all_stp = all_stp;
        last_palette_opaque = opaque;
        last_palette_all_stp = all_stp;
        e->transp4 = 0;
        e->transp8 = 0;
        for (unsigned i = 0; i < entries; ++i) {
            if (row[(cx + i) & (VRAM_W - 1)] == 0) {
                if (depth == 0) {
                    e->transp4 |= (uint16_t)(1u << i);
                } else {
                    e->transp8 |= 1ull << (i & 63);
                }
            }
        }
        last_palette_transp4 = e->transp4;
        last_palette_transp8 = e->transp8;
    }
    stats.palettes++;
    return out;
}

/* the GXM palette of a fixed-function blend (PROG_TEX_PBLEND*) of a 4-bit
 * CLUT for a flat primitive of colour r, g, b: what tex_blend_f_cg, or with
 * sums tex_qblend_f_cg, outputs for each texel, rounded to 8 bits as the GPU
 * writes it (the source premultiplied, the alpha to write). Kept for the
 * frame, like GetPalette's. */
#define BLEND_PALETTE_CACHE 512u
typedef struct {
    uint32_t key;   /* clut | mode << 16 | sums << 18 | 1 << 19, 0 when empty */
    uint32_t color; /* r | g << 8 | b << 16 */
    uint32_t gen, epoch;
    const uint32_t* data;
} BlendPaletteEntry;
static BlendPaletteEntry blend_palettes[BLEND_PALETTE_CACHE];

static const void* GetBlendPalette(uint16_t clut, unsigned r, unsigned g, unsigned b, int mode,
                                   bool sums) {
    static const float factors[4] = {0.5f, 1.0f, 1.0f, 0.25f};
    int cx = (clut & 63) * 16, cy = (clut >> 6) & 511;
    uint32_t key = (uint32_t)clut | (uint32_t)mode << 16 | (uint32_t)sums << 18 | 1u << 19;
    uint32_t color = r | g << 8 | b << 16;
    BlendPaletteEntry* e =
        &blend_palettes[((key * 2654435761u) ^ (color * 40503u)) >> 20 & (BLEND_PALETTE_CACHE - 1)];
    const uint16_t* row = vram_cpu + (size_t)cy * VRAM_W;
    uint32_t* out;
    PrepareCpuRead(cx, cy, SDL_min(cx + 15, VRAM_W - 1), cy);
    if (e->key == key && e->color == color && e->epoch == palette_epoch && e->gen == row_gen[cy]) {
        return e->data;
    }
    if (palette_cursor + 64 > palette_end) {
        FinishGpu(); /* this frame's palette region is full: drain the GPU and reuse it */
        ResetPalettes();
    }
    out = (uint32_t*)palette_cursor;
    palette_cursor += 64;
    for (unsigned i = 0; i < 16; ++i) {
        unsigned w = row[(cx + i) & (VRAM_W - 1)], c[3] = {r, g, b}, o[3];
        if (!(w & 0x8000)) {
            out[i] = 0; /* 0x0000: transparent (the path is for STP-only palettes) */
            continue;
        }
        for (int ch = 0; ch < 3; ++ch) {
            unsigned t5 = (w >> (5 * ch)) & 31;
            if (sums) {
                unsigned k = SDL_min((t5 * c[ch]) >> 7, 31u) >> (mode == 3 ? 2 : 0);
                o[ch] = (unsigned)((float)k * (255.0f / 31.0f) + 0.5f);
            } else {
                float t = (float)((t5 << 3) | (t5 >> 2)) / 255.0f;
                float f = SDL_min(t * (float)c[ch] / 128.0f, 1.0f) * factors[mode];
                o[ch] = (unsigned)(f * 255.0f + 0.5f);
            }
        }
        out[i] = o[0] | o[1] << 8 | o[2] << 16 | (mode == 0 ? 128u : 255u) << 24;
    }
    e->key = key;
    e->color = color;
    e->gen = row_gen[cy];
    e->epoch = palette_epoch;
    e->data = out;
    stats_blend_palettes++;
    return out;
}

/* ===== texel footprints =====
 * A textured primitive whose texels include no transparent one (the PS1's
 * 0x0000, through the CLUT for 4- and 8-bit textures) can use the opaque
 * program: no discard, so no punch-through object, which the SGX handles in
 * extra passes (every textured primitive opaque took 25 % off the fb scenes'
 * GPU time in the demo, picture aside). vram16 is summarised per block of
 * FP_BW words x FP_BH rows: the 4-bit indices present (16 bits), a 64-bit
 * bloom of the 8-bit ones (index & 63) and whether a 0x0000 word is there
 * (15-bit texels); a block is recomputed when one of its rows changed. The
 * test is conservative: whole blocks around the texel rectangle. */
#define FP_BW 4
#define FP_BH 8
typedef struct {
    uint32_t gen; /* 1 + band_gen of its rows when computed */
    uint16_t idx4;
    uint8_t zero;
    uint64_t idx8;
} FootBlock;
static FootBlock foot_blocks[VRAM_H / FP_BH][VRAM_W / FP_BW];

static void FootCompute(FootBlock* b, int bx, int by, uint32_t gen) {
    uint16_t m4 = 0;
    uint64_t m8 = 0;
    uint8_t zero = 0;
    for (int r = 0; r < FP_BH; ++r) {
        const uint16_t* row = vram_cpu + (size_t)(by * FP_BH + r) * VRAM_W + bx * FP_BW;
        for (int i = 0; i < FP_BW; ++i) {
            unsigned w = row[i];
            m4 |= (uint16_t)((1u << (w & 15)) | (1u << ((w >> 4) & 15)) |
                             (1u << ((w >> 8) & 15)) | (1u << (w >> 12)));
            m8 |= (1ull << (w & 63)) | (1ull << ((w >> 8) & 63));
            zero |= w == 0;
        }
    }
    b->idx4 = m4;
    b->idx8 = m8;
    b->zero = zero;
    b->gen = gen;
}

/* true if no texel of the rectangle can be transparent (vram16 current
 * there: PrepareTextureRead ran) */
static bool FootprintOpaque(uint16_t tpage, int umin, int umax, int vmin, int vmax) {
    int depth = (tpage >> 7) & 3;
    int pagex = (tpage & 15) * 64, pagey = ((tpage >> 4) & 1) * 256;
    int x0, x1, y0 = pagey + vmin, y1 = pagey + vmax;
    int bx0, bx1, by0, by1;
    if (depth == 0) {
        if (!last_palette_transp4) {
            return true;
        }
        x0 = pagex + umin / 4;
        x1 = pagex + umax / 4;
    } else if (depth == 1) {
        if (!last_palette_transp8) {
            return true;
        }
        x0 = pagex + umin / 2;
        x1 = pagex + umax / 2;
    } else {
        x0 = pagex + umin;
        x1 = pagex + umax;
    }
    if (umin < 0 || vmin < 0 || x1 >= VRAM_W || y1 >= VRAM_H || x1 < x0 || y1 < y0) {
        return false;
    }
    if (MovesWrite(x0, y0, x1, y1)) {
        return false; /* a queued move, not in vram_cpu yet, writes there */
    }
    bx0 = x0 / FP_BW;
    bx1 = x1 / FP_BW;
    by0 = y0 / FP_BH;
    by1 = y1 / FP_BH;
    for (int by = by0; by <= by1; ++by) {
        uint32_t gen = band_gen[by] + 1; /* FP_BH rows = one band */
        for (int bx = bx0; bx <= bx1; ++bx) {
            FootBlock* b = &foot_blocks[by][bx];
            if (b->gen != gen) {
                FootCompute(b, bx, by, gen);
            }
            if (depth == 0 ? (b->idx4 & last_palette_transp4) != 0
                : depth == 1 ? (b->idx8 & last_palette_transp8) != 0
                             : b->zero != 0) {
                return false;
            }
        }
    }
    return true;
}

/* ===== primitive emission ===== */

/* a packet's x in the frame: the drawing offset, then the frame transform */
static float FrameX(int raw_x) {
    float x = raw_x * GridScale() + draw_offset.x;
    if (!frame_transform_bypass && frame_scale_x != 1.0f) {
        x = frame_centre_x + (x - frame_centre_x) * frame_scale_x;
    }
    return x;
}

static PrimVertex MakeVertex(uint32_t xy, uint32_t color) {
    PrimVertex p;
    p.raw_x = Sign11((int)(xy & 0xFFFF));
    p.raw_y = Sign11((int)(xy >> 16));
    p.x = FrameX(p.raw_x);
    p.y = (float)(p.raw_y + draw_offset.y);
    p.u = p.v = 0;
    p.r = color & 0xFF;
    p.g = (color >> 8) & 0xFF;
    p.b = (color >> 16) & 0xFF;
    p.w = 1.0f;
    return p;
}

static bool DitherAllowed(void) {
    return dither_enabled && Psyz_VideoGetDitheringMode() != PSYZ_DITHER_OFF;
}

/* texture reads of a textured primitive: texel bounds -> VRAM rectangles.
 * Texels the GPU drew and vram16 does not have yet are resolved first, and
 * the reads are recorded so the CPU does not rewrite them under the GPU. The
 * fast path reads the CLUT on the CPU (into a palette), the slow path on the
 * GPU. */
static void PrepareTextureRead(uint16_t tpage, uint16_t clut, int umin, int umax,
                               int vmin, int vmax, bool gpu_reads_clut) {
    int pagex = (tpage & 15) * 64, pagey = ((tpage >> 4) & 1) * 256;
    int depth = (tpage >> 7) & 3;
    bool windowed = twin[0] != 0xFF || twin[1] != 0xFF;
    int x0, x1, cw;
    if (windowed || umin < 0 || umax > 255 || umax < umin) {
        umin = 0;
        umax = 255;
    }
    if (windowed || vmin < 0 || vmax > 255 || vmax < vmin) {
        vmin = 0;
        vmax = 255;
    }
    if (depth == 0) {
        x0 = pagex + umin / 4;
        x1 = pagex + umax / 4;
        cw = 16;
    } else if (depth == 1) {
        x0 = pagex + umin / 2;
        x1 = pagex + umax / 2;
        cw = 256;
    } else {
        x0 = pagex + umin;
        x1 = pagex + umax;
        cw = 0;
    }
    if (pending_move_count) {
        int qx = (clut & 63) * 16, qy = (clut >> 6) & 511;
        if (MovesWrite(x0, pagey + vmin, SDL_min(x1, VRAM_W - 1), pagey + vmax) ||
            (cw && MovesWrite(qx, qy, SDL_min(qx + cw - 1, VRAM_W - 1), qy))) {
            FlushMoves();
        }
    }
    int cx = (clut & 63) * 16, cy = (clut >> 6) & 511;
    if (TilesHit(vram_staged, x0, pagey + vmin, SDL_min(x1, VRAM_W - 1), pagey + vmax) ||
        (cw && gpu_reads_clut &&
         TilesHit(vram_staged, cx, cy, SDL_min(cx + cw - 1, VRAM_W - 1), cy))) {
        FlushUploads(); /* the GPU samples staged words: vram16 must have them first */
    }
    bool feedback = TilesHit(gpu_dirty, x0, pagey + vmin, SDL_min(x1, VRAM_W - 1),
                             pagey + vmax);
    if (cw) {
        feedback |= TilesHit(gpu_dirty, cx, cy, SDL_min(cx + cw - 1, VRAM_W - 1), cy);
    }
    if (feedback) {
        stats.feedback++;
        frame_mask_uses++;
        Resolve(x0, pagey + vmin, SDL_min(x1, VRAM_W - 1), pagey + vmax);
        if (cw) {
            Resolve(cx, cy, SDL_min(cx + cw - 1, VRAM_W - 1), cy);
        }
    }
    TilesMark(reads_now, x0, pagey + vmin, SDL_min(x1, VRAM_W - 1), pagey + vmax);
    if (cw && gpu_reads_clut) {
        TilesMark(reads_now, cx, cy, SDL_min(cx + cw - 1, VRAM_W - 1), cy);
    }
}

/* the native rectangle (inclusive) a primitive with these bounds draws into */
static void DrawnRect(float fx0, float fy0, float fx1, float fy1, int* x0, int* y0, int* x1,
                      int* y1) {
    *x0 = SDL_max((int)floorf(fx0), area_start.x);
    *y0 = SDL_max((int)floorf(fy0), area_start.y);
    *x1 = SDL_min((int)ceilf(fx1), area_end.x);
    *y1 = SDL_min((int)ceilf(fy1), area_end.y);
    if (frame_transform_clip && !frame_transform_bypass) {
        *x0 = SDL_max((int)floorf(fx0), 0);
        *x1 = SDL_min((int)ceilf(fx1), VRAM_W - 1);
    }
}

/* before a draw into the native rectangle x0..x1, y0..y1 (inclusive) of fb:
 * the scene ends if one of its primitives sampled those texels from fb (see
 * fbread_x0). samples_fb: the draw samples fb itself. Call before UseState,
 * like PrepareFastTexture. */
static void BeforeFbWrite(int x0, int y0, int x1, int y1, bool samples_fb) {
    if (!in_scene || !war_mode || (samples_fb && war_mode == 1) || x1 < x0 || y1 < y0) {
        return;
    }
    if (FbReadHit(x0, y0, x1, y1)) {
        if (Tracing()) {
            TraceLine("[trace] draw over texels sampled from fb: %d,%d-%d,%d\n", x0, y0, x1, y1);
        }
        EndScene();
        stats.war_breaks++;
    }
}

/* ===== the presentation of the picture shown =====
 * The game asks for the original 4:3 (a movie, the Codec, a menu stage) or
 * for 16:9 in the frame where it changes, before it draws anything for it:
 * the Codec opens with the world's last picture still shown, two or three
 * frames without drawing (DG_UnDrawFrameCount), and that picture, drawn for
 * 16:9, was shown squeezed into 4:3 (the Codec's last one stretched as it
 * closes). Each change of presentation starts a generation; VRAM writes stamp
 * the 32x32 cells they touch with it, and a present shows the displayed area
 * with the presentation of the generation that last wrote most of its cells
 * (see PresentationShow). */
#define PRES_CELL_SHIFT 5
#define PRES_HISTORY 8
typedef struct {
    unsigned w, h, rows;
} Presentation;
static uint8_t pres_cells[VRAM_H >> PRES_CELL_SHIFT][VRAM_W >> PRES_CELL_SHIFT];
static unsigned pres_gen; /* generation of the latest request */
static Presentation pres_history[PRES_HISTORY]; /* by generation % PRES_HISTORY */
static Presentation pres_shown;                 /* the one applied to the presents */
static int pres_log_presents; /* presents still to log after a change */

static void PresentationMark(int x0, int y0, int x1, int y1) {
    uint8_t g = (uint8_t)pres_gen;
    x0 = SDL_max(x0, 0) >> PRES_CELL_SHIFT;
    y0 = SDL_max(y0, 0) >> PRES_CELL_SHIFT;
    x1 = SDL_min(x1, VRAM_W - 1) >> PRES_CELL_SHIFT;
    y1 = SDL_min(y1, VRAM_H - 1) >> PRES_CELL_SHIFT;
    for (int cy = y0; cy <= y1; ++cy) {
        for (int cx = x0; cx <= x1; ++cx) {
            pres_cells[cy][cx] = g;
        }
    }
}

/* a request, in the order of the drawing (on the GPU thread when there is
 * one): a new generation if it changes the presentation */
static void PresentationRequest(unsigned w, unsigned h, unsigned rows) {
    const Presentation* last = &pres_history[pres_gen % PRES_HISTORY];
    if (last->w == w && last->h == h && last->rows == rows) {
        return;
    }
    pres_gen++;
    pres_history[pres_gen % PRES_HISTORY] = (Presentation){w, h, rows};
    printf("[gpu] presentation %u:%u (rows %u) requested, generation %u\n", w, h, rows, pres_gen);
    pres_log_presents = 8;
}

/* before a present of the w x h area at x, y: the presentation of the
 * generation that last wrote most of its cells (a cell older than the
 * history counts as the latest) */
static void PresentationShow(int x, int y, int w, int h) {
    unsigned count[PRES_HISTORY] = {0};
    unsigned best = 0;
    int cx0 = SDL_max(x, 0) >> PRES_CELL_SHIFT, cy0 = SDL_max(y, 0) >> PRES_CELL_SHIFT;
    int cx1 = SDL_min(x + w - 1, VRAM_W - 1) >> PRES_CELL_SHIFT;
    int cy1 = SDL_min(y + h - 1, VRAM_H - 1) >> PRES_CELL_SHIFT;
    unsigned gen;
    const Presentation* p;
    for (int cy = cy0; cy <= cy1; ++cy) {
        for (int cx = cx0; cx <= cx1; ++cx) {
            unsigned age = (uint8_t)((uint8_t)pres_gen - pres_cells[cy][cx]);
            count[age < PRES_HISTORY && age <= pres_gen ? age : 0]++;
        }
    }
    for (unsigned age = 1; age < PRES_HISTORY; ++age) {
        if (count[age] > count[best]) {
            best = age;
        }
    }
    gen = pres_gen - best;
    p = &pres_history[gen % PRES_HISTORY];
    if (pres_log_presents > 0) {
        pres_log_presents--;
        printf("[gpu] present: display %d,%d drawn under generation %u (%u of %u cells), shown in "
               "%u:%u\n",
               x, y, gen, count[best], (unsigned)((cx1 - cx0 + 1) * (cy1 - cy0 + 1)), p->w, p->h);
    }
    if (p->w != pres_shown.w || p->h != pres_shown.h || p->rows != pres_shown.rows) {
        Sdl3Common_SetPresentationNow(p->w, p->h, p->rows);
        pres_shown = *p;
    }
}

static void BeforeDraw(float fx0, float fy0, float fx1, float fy1, bool samples_fb) {
    int x0, y0, x1, y1;
    DrawnRect(fx0, fy0, fx1, fy1, &x0, &y0, &x1, &y1);
    BeforeFbWrite(x0, y0, x1, y1, samples_fb);
}

static void MarkDrawn(float fx0, float fy0, float fx1, float fy1) {
    int x0, y0, x1, y1;
    DrawnRect(fx0, fy0, fx1, fy1, &x0, &y0, &x1, &y1);
    TilesMark(gpu_dirty, x0, y0, x1, y1);
    SceneMark(x0, y0, x1, y1);
    PresentationMark(x0, y0, x1, y1);
    if (fbread_pending) {
        if (marking_fb_polygon && war_near && fbread_py0 >= y0 - 4 && fbread_py1 <= y1 + 4 &&
            fbread_px0 >= x0 - 4 && fbread_px1 <= x1 + 4) {
            stats.fb_reads_near++; /* within its footprint: see war_near */
        } else {
            FbReadMark(fbread_px0, fbread_py0, fbread_px1, fbread_py1);
        }
        fbread_pending = false;
    }
}

/* ----- fast path ----- */

/* can the texture unit read this primitive's texels straight from a view? */
static bool FastTexture(uint16_t tpage, int umin, int umax, int vmin, int vmax) {
    int pagex = (tpage & 15) * 64, depth = (tpage >> 7) & 3;
    int last;
    if (twin[0] != 0xFF || twin[1] != 0xFF) {
        return false; /* texture window */
    }
    if (umin < 0 || vmin < 0 || umax > 255 || vmax > 255) {
        return false; /* wraps around the page */
    }
    last = depth == 0 ? pagex + umax / 4 : depth == 1 ? pagex + umax / 2 : pagex + umax;
    return last < VRAM_W; /* would wrap around the VRAM */
}

static TexMap MakeTexMap(bool textured, uint16_t tpage) {
    TexMap m = {textured, 0.0f, 0.0f, 0.0f};
    if (textured) {
        int pagex = (tpage & 15) * 64, depth = (tpage >> 7) & 3;
        m.base_v = (float)(((tpage >> 4) & 1) * 256);
        if (depth == 0) {
            m.base_u = pagex * 4.0f;
            m.scale_u = 1.0f / (VRAM_W * 4);
        } else if (depth == 1) {
            m.base_u = pagex * 2.0f;
            m.scale_u = 1.0f / (VRAM_W * 2);
        } else {
            m.base_u = (float)pagex;
            m.scale_u = 1.0f / VRAM_W;
        }
    }
    return m;
}

/* the state of a fast-path primitive under the current mask settings */
static DrawState FastState(bool textured, bool semi, uint16_t tpage, uint8_t view,
                           const void* palette) {
    DrawState s;
    bool native;
    if (AB_ON(3)) {
        textured = false; /* flat colour */
    }
    native = semi || check_mask || (debug_native & (textured ? 2 : 1)) ||
                  ((debug_native & 4) && frame_transform_bypass);
    s.prog = textured ? (native ? PROG_TEX_NATIVE : PROG_TEX)
                      : (native ? PROG_FLAT_NATIVE : PROG_FLAT);
    if (s.prog == PROG_TEX &&
        (debug_nodiscard || AB_ON(2) ||
         (opaque_palettes && (view == VIEW_P4 || view == VIEW_P8) && palette && last_palette_opaque))) {
        s.prog = PROG_TEX_OPAQUE;
    } else if (s.prog == PROG_TEX && view != VIEW_FB && fp_pending &&
               (ab_test == 10 ? ab_phase != 0 : footprint_opaque != 0) &&
               FootprintOpaque(fp_tpage, fp_umin, fp_umax, fp_vmin, fp_vmax)) {
        s.prog = PROG_TEX_OPAQUE;
        stats.footprint_opaque++;
    } else if (s.prog == PROG_TEX_NATIVE && semi && !check_mask && !(debug_native & 2) &&
               (view == VIEW_P4 || view == VIEW_P8) && palette && last_palette_all_stp &&
               (ab_test == 12 ? ab_phase != 0 : fixed_blend != 0)) {
        /* every texel blends: the GPU's own blending (see tex_blend_f_cg) */
        int mode = (tpage >> 5) & 3;
        s.prog = mode && (ab_test == 15 ? ab_phase != 0 : ps1_add != 0)
                     ? PROG_TEX_QBLEND1 + mode - 1
                     : PROG_TEX_BLEND0 + mode;
        stats.fixed_blend++;
    }
    fp_pending = false;
    s.view = textured ? view : VIEW_NONE;
    s.blend = semi ? (uint8_t)((tpage >> 5) & 3) : BLEND_NONE;
    s.set_mask = set_mask;
    s.check_mask = check_mask;
    s.palette = palette;
    s.persp = 0;
    return s;
}

/* a textured fast-path primitive: makes what it reads current and returns
 * the view to sample (*palette for P4/P8). 15-bit pages the GPU drew are
 * sampled from fb itself, at the internal resolution, instead of being read
 * back by the CPU (screen effects that copy the picture onto itself); the
 * scene ends first if it wrote them, since the texture unit only sees memory
 * (for a polygon: unless only other polygons sampling fb wrote them, see
 * solid_x0). Call before UseState: both may end the scene or drain the GPU. */
static uint8_t PrepareFastTexture(uint16_t tpage, uint16_t clut, int umin, int umax, int vmin,
                                  int vmax, const void** palette, bool polygon) {
    int depth = (tpage >> 7) & 3;
    *palette = NULL;
    if (depth >= 2) {
        int pagex = (tpage & 15) * 64, pagey = ((tpage >> 4) & 1) * 256;
        int x0 = pagex + umin, x1 = SDL_min(pagex + umax, VRAM_W - 1);
        int y0 = pagey + vmin, y1 = pagey + vmax;
        if (MovesWrite(x0, y0, x1, y1)) {
            FlushMoves();
        }
        if (fb_reads_on && TilesHit(gpu_dirty, x0, y0, x1, y1)) {
            bool hit = polygon && fb_polygon_feedback ? SceneHitSolid(x0, y0, x1, y1)
                                                      : SceneHit(x0, y0, x1, y1);
            if (in_scene && hit) {
                EndScene();
                stats.breaks++;
            }
            stats.fb_reads++;
            frame_fb_reads++;
            fp_pending = false;
            fbread_pending = true;
            fbread_px0 = x0;
            fbread_py0 = y0;
            fbread_px1 = x1;
            fbread_py1 = y1;
            return VIEW_FB;
        }
    }
    PrepareTextureRead(tpage, clut, umin, umax, vmin, vmax, false);
    if (depth < 2) {
        *palette = GetPalette(clut, depth);
    }
    /* tested by FastState only if the opaque program could serve: the test
     * costs CPU time on the render thread, which delays the GPU's start */
    fp_pending = true;
    fp_tpage = tpage;
    fp_umin = umin;
    fp_umax = umax;
    fp_vmin = vmin;
    fp_vmax = vmax;
    if (depth < 2) {
        return depth == 0 ? VIEW_P4 : VIEW_P8;
    }
    return VIEW_1555;
}

static uint8_t ToByte(float v) {
    return (uint8_t)(v <= 0.0f ? 0 : v >= 255.0f ? 255 : (int)(v + 0.5f));
}

static void PutFastVertex(GxmVertex* out, const ClipVertex* p, const TexMap* m) {
    out->x = p->x;
    out->y = p->y;
    if (m->textured) {
        out->u = (p->u + m->base_u + TEXEL_BIAS) * m->scale_u;
        out->v = (p->v + m->base_v + TEXEL_BIAS) * (m->scale_v ? m->scale_v : 1.0f / VRAM_H);
    } else {
        out->u = 0.0f;
        out->v = 0.0f;
    }
    out->r = ToByte(p->r);
    out->g = ToByte(p->g);
    out->b = ToByte(p->b);
    out->a = 255;
    out->clut = 0;
    out->flags = 0;
    memset(out->tw, 0, sizeof(out->tw));
    out->w = p->w;
}

/* the point at t along the screen edge a-b. Position and colour are affine
 * on screen; texture coordinates too, unless w differs (corrected textures):
 * then u/w, v/w and 1/w are the affine ones, as the GPU interpolates them */
static ClipVertex LerpVertex(const ClipVertex* a, const ClipVertex* b, float t) {
    ClipVertex o;
    o.x = a->x + (b->x - a->x) * t;
    o.y = a->y + (b->y - a->y) * t;
    o.r = a->r + (b->r - a->r) * t;
    o.g = a->g + (b->g - a->g) * t;
    o.b = a->b + (b->b - a->b) * t;
    if (a->w == b->w) {
        o.u = a->u + (b->u - a->u) * t;
        o.v = a->v + (b->v - a->v) * t;
        o.w = a->w;
    } else {
        float qa = 1.0f / a->w, qb = 1.0f / b->w;
        float q = qa + (qb - qa) * t;
        o.u = (a->u * qa + (b->u * qb - a->u * qa) * t) / q;
        o.v = (a->v * qa + (b->v * qb - a->v * qa) * t) / q;
        o.w = 1.0f / q;
    }
    return o;
}

/* Sutherland-Hodgman, one edge: keeps sign * (coordinate - bound) >= 0 */
static int ClipEdge(const ClipVertex* in, int n, ClipVertex* out, bool vertical,
                    float bound, float sign) {
    int m = 0;
    for (int i = 0; i < n; ++i) {
        const ClipVertex* a = &in[i];
        const ClipVertex* b = &in[i + 1 < n ? i + 1 : 0];
        float da = sign * ((vertical ? a->y : a->x) - bound);
        float db = sign * ((vertical ? b->y : b->x) - bound);
        if (da >= 0.0f) {
            out[m++] = *a;
        }
        if ((da >= 0.0f) != (db >= 0.0f)) {
            out[m++] = LerpVertex(a, b, da / (da - db));
        }
    }
    return m;
}

/* the same in texel space: keeps sign * (u or v - bound) >= 0 */
static int ClipEdgeUV(const ClipVertex* in, int n, ClipVertex* out, bool use_v, float bound,
                      float sign) {
    int m = 0;
    for (int i = 0; i < n; ++i) {
        const ClipVertex* a = &in[i];
        const ClipVertex* b = &in[i + 1 < n ? i + 1 : 0];
        float da = sign * ((use_v ? a->v : a->u) - bound);
        float db = sign * ((use_v ? b->v : b->u) - bound);
        if (da >= 0.0f) {
            out[m++] = *a;
        }
        if ((da >= 0.0f) != (db >= 0.0f)) {
            out[m++] = LerpVertex(a, b, da / (da - db));
        }
    }
    return m;
}

/* one triangle, clipped to the drawing area. PS1 attributes are affine in
 * screen space, so cutting the triangle there keeps them exact. */
static void EmitFastTriangle(const ClipVertex* a, const ClipVertex* b, const ClipVertex* c,
                             const TexMap* m) {
    float cx0, cy0, cx1, cy1;
    float minx = SDL_min(a->x, SDL_min(b->x, c->x)), maxx = SDL_max(a->x, SDL_max(b->x, c->x));
    float miny = SDL_min(a->y, SDL_min(b->y, c->y)), maxy = SDL_max(a->y, SDL_max(b->y, c->y));
    ClipBounds(&cx0, &cy0, &cx1, &cy1);
    if (maxx <= cx0 || minx >= cx1 || maxy <= cy0 || miny >= cy1) {
        return;
    }
    if (minx >= cx0 && maxx <= cx1 && miny >= cy0 && maxy <= cy1) {
        GxmVertex* out = Reserve(3);
        PutFastVertex(&out[0], a, m);
        PutFastVertex(&out[1], b, m);
        PutFastVertex(&out[2], c, m);
        return;
    }
    {
        ClipVertex p[8], q[8];
        int n;
        GxmVertex* out;
        p[0] = *a;
        p[1] = *b;
        p[2] = *c;
        n = ClipEdge(p, 3, q, false, cx0, 1.0f);
        n = n >= 3 ? ClipEdge(q, n, p, false, cx1, -1.0f) : 0;
        n = n >= 3 ? ClipEdge(p, n, q, true, cy0, 1.0f) : 0;
        n = n >= 3 ? ClipEdge(q, n, p, true, cy1, -1.0f) : 0;
        if (n < 3) {
            return;
        }
        stats.clipped++;
        out = Reserve((unsigned)(3 * (n - 2)));
        for (int i = 1; i + 1 < n; ++i) {
            PutFastVertex(out++, &p[0], m);
            PutFastVertex(out++, &p[i], m);
            PutFastVertex(out++, &p[i + 1], m);
        }
    }
}

/* an axis-aligned rectangle, x1 and y1 exclusive, texels u0..u1 across it;
 * clipped to the drawing area unless `clip` is false (VRAM transfers) */
static void EmitFastRect(float x0, float y0, float x1, float y1, float u0, float v0,
                         float u1, float v1, uint8_t r, uint8_t g, uint8_t b,
                         const TexMap* m, bool clip) {
    static const int order[6] = {0, 1, 2, 1, 3, 2};
    ClipVertex c[4];
    GxmVertex* out;
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    if (clip) {
        float cx0, cy0, cx1, cy1;
        float dudx = (u1 - u0) / (x1 - x0), dvdy = (v1 - v0) / (y1 - y0);
        ClipBounds(&cx0, &cy0, &cx1, &cy1);
        if (x0 >= cx1 || x1 <= cx0 || y0 >= cy1 || y1 <= cy0) {
            return;
        }
        if (x0 < cx0) {
            u0 += (cx0 - x0) * dudx;
            x0 = cx0;
        }
        if (x1 > cx1) {
            u1 -= (x1 - cx1) * dudx;
            x1 = cx1;
        }
        if (y0 < cy0) {
            v0 += (cy0 - y0) * dvdy;
            y0 = cy0;
        }
        if (y1 > cy1) {
            v1 -= (y1 - cy1) * dvdy;
            y1 = cy1;
        }
    } else {
        /* VRAM transfers and fills: same margin (see TILE_MARGIN) */
        float dudx = (u1 - u0) / (x1 - x0), dvdy = (v1 - v0) / (y1 - y0);
        x0 += TILE_MARGIN;
        u0 += TILE_MARGIN * dudx;
        x1 -= TILE_MARGIN;
        u1 -= TILE_MARGIN * dudx;
        y0 += TILE_MARGIN;
        v0 += TILE_MARGIN * dvdy;
        y1 -= TILE_MARGIN;
        v1 -= TILE_MARGIN * dvdy;
    }
    for (int i = 0; i < 4; ++i) {
        c[i].x = (i & 1) ? x1 : x0;
        c[i].y = (i & 2) ? y1 : y0;
        c[i].u = (i & 1) ? u1 : u0;
        c[i].v = (i & 2) ? v1 : v0;
        c[i].r = r;
        c[i].g = g;
        c[i].b = b;
        c[i].w = 1.0f;
    }
    out = Reserve(6);
    for (int i = 0; i < 6; ++i) {
        PutFastVertex(&out[i], &c[order[i]], m);
    }
}

/* ----- slow path: psx_f, exact per-pixel emulation ----- */

static void UseSlowStateW(bool persp) {
    DrawState s = {PROG_SLOW, VIEW_1555, BLEND_NONE, set_mask, check_mask, NULL, persp};
    UseState(&s);
}

static void UseSlowState(void) { UseSlowStateW(false); }

static void PutVertex(GxmVertex* out, const PrimVertex* p, float offset,
                      uint16_t flags, uint16_t clut) {
    out->x = p->x + offset;
    out->y = p->y + offset;
    out->u = (float)p->u;
    out->v = (float)p->v;
    out->r = p->r;
    out->g = p->g;
    out->b = p->b;
    out->a = 255;
    out->clut = clut;
    out->flags = flags;
    memcpy(out->tw, twin, 4);
    out->w = p->w;
}

/* an axis-aligned rectangle in VRAM pixels, x0..x1 exclusive */
static void EmitRectSlow(float x0, float y0, float x1, float y1, int u0, int v0, float u1,
                         float v1, uint8_t r, uint8_t g, uint8_t b, uint16_t flags,
                         uint16_t clut) {
    GxmVertex* out;
    PrimVertex c[4];
    float xs[4] = {x0, x1, x0, x1}, ys[4] = {y0, y0, y1, y1};
    float us[4] = {(float)u0, u1, (float)u0, u1}, vs[4] = {(float)v0, (float)v0, v1, v1};
    static const int order[6] = {0, 1, 2, 1, 3, 2};
    UseSlowState();
    out = Reserve(6);
    for (int i = 0; i < 4; ++i) {
        c[i].x = xs[i];
        c[i].y = ys[i];
        c[i].r = r;
        c[i].g = g;
        c[i].b = b;
        c[i].u = 0;
        c[i].v = 0;
        c[i].w = 1.0f;
    }
    for (int i = 0; i < 6; ++i) {
        int k = order[i];
        PutVertex(&out[i], &c[k], 0.0f, flags, clut);
        out[i].u = us[k];
        out[i].v = vs[k];
    }
    stats.slow++;
}

/* ----- primitives ----- */

/* a triangle's or a quad's area (v0 v1 v2, v1 v3 v2), in PS1 pixels */
static float PrimArea(const PrimVertex* v, int count) {
    float a = fabsf((v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[2].x - v[0].x) * (v[1].y - v[0].y));
    if (count == 4) {
        a += fabsf((v[3].x - v[1].x) * (v[2].y - v[1].y) - (v[2].x - v[1].x) * (v[3].y - v[1].y));
    }
    return a * 0.5f;
}

static void CountSemi(const DrawState* s, bool textured, uint8_t view, float area) {
    int k = IS_TEX_BLEND(s->prog)                     ? SEMI_FIXED
            : !textured                               ? SEMI_FLAT
            : s->check_mask                           ? SEMI_MASK
            : view == VIEW_FB                         ? SEMI_FB
            : (view == VIEW_P4 || view == VIEW_P8)    ? SEMI_MIXED
                                                      : SEMI_DIRECT;
    semi_count[k]++;
    semi_area[k] += area;
}

/* ===== trimming the fixed-function blends =====
 * An explosion's layers are big quads of 4-bit textures, dark or transparent
 * towards their edges (2026-12-13, the tank's shells at s05a with the camera
 * behind Snake: up to 690 such primitives over 570 thousand PS1 pixels in a
 * frame, 8 screens). A texel adds nothing when its palette entry is 0x0000;
 * with the PS1's 5-bit sums (ps1_add) a texel of B+F or B-F adds nothing when
 * every channel times the colour is under 128, of B+F/4 under 512. "trim
 * 0|1" (on): a primitive none of whose texels adds anything is not drawn;
 * otherwise, when its w is constant (texel coordinates affine on the screen),
 * it is cut in texel space to the rectangle of the texels that add something,
 * half a texel of margin round it, which leaves every sample where it was.
 * That rectangle comes from a scan of the primitive's texel rectangle, kept:
 * where each 4-bit index occurs. "abtest 14": every other frame. */
#define TRIM_CACHE 256
typedef struct {
    uint32_t page;   /* the page bits (base, depth) + 1, 0 when empty */
    uint32_t region; /* umin | umax << 8 | vmin << 16 | vmax << 24 */
    uint32_t stamp;  /* 1 + the band_gen of its rows, summed, when scanned */
    uint8_t box[16][4]; /* per index: umin, umax, vmin, vmax (umin > umax: absent) */
} TrimRegion;
static TrimRegion trim_cache[TRIM_CACHE];
static int trim_fixed = 1;
static unsigned trim_skipped, trim_cut, trim_scans, trim_off_frames;
static double trim_skipped_px, trim_saved_px;

/* where each index of a 4-bit texel rectangle occurs (vram_cpu current
 * there: PrepareFastTexture ran) */
static const TrimRegion* TrimScan(uint16_t tpage, int umin, int umax, int vmin, int vmax) {
    int pagex = (tpage & 15) * 64, pagey = ((tpage >> 4) & 1) * 256;
    uint32_t page = (tpage & 0x19Fu) + 1u;
    uint32_t region =
        (uint32_t)umin | (uint32_t)umax << 8 | (uint32_t)vmin << 16 | (uint32_t)vmax << 24;
    uint32_t stamp = 1;
    TrimRegion* e = &trim_cache[((region * 2654435761u) ^ (page * 40503u)) >> 24 & (TRIM_CACHE - 1)];
    for (int band = (pagey + vmin) >> 3; band <= (pagey + vmax) >> 3; ++band) {
        stamp += band_gen[band];
    }
    if (e->page == page && e->region == region && e->stamp == stamp) {
        return e;
    }
    for (int i = 0; i < 16; ++i) {
        e->box[i][0] = 255;
        e->box[i][1] = 0;
        e->box[i][2] = 255;
        e->box[i][3] = 0;
    }
    for (int v = vmin; v <= vmax; ++v) {
        const uint16_t* row = vram_cpu + (size_t)(pagey + v) * VRAM_W + pagex;
        for (int u = umin; u <= umax; ++u) {
            uint8_t* b = e->box[(row[u >> 2] >> ((u & 3) * 4)) & 15];
            if (u < b[0]) {
                b[0] = (uint8_t)u;
            }
            if (u > b[1]) {
                b[1] = (uint8_t)u;
            }
            if (v < b[2]) {
                b[2] = (uint8_t)v;
            }
            if (v > b[3]) {
                b[3] = (uint8_t)v;
            }
        }
    }
    e->page = page;
    e->region = region;
    e->stamp = stamp;
    trim_scans++;
    return e;
}

/* a fixed-function blend of a 4-bit texture: 0 drawn as it is, 1 not drawn
 * (no texel adds anything), 2 cut to box (texels umin, umax, vmin, vmax) */
static int TrimFixedBlend(const DrawState* s, uint16_t tpage, uint16_t clut, int umin, int umax,
                          int vmin, int vmax, const ClipVertex* c, int count, int box[4]) {
    int mode = BLEND_MODE_OF(s->prog);
    bool sums = s->prog >= PROG_TEX_QBLEND1;
    unsigned need = mode == 3 ? 512u : 128u, cmax[3] = {0, 0, 0};
    const uint16_t* entries = vram_cpu + (size_t)((clut >> 6) & 511) * VRAM_W + (clut & 63) * 16;
    unsigned adds = 0;
    const TrimRegion* r;
    for (int i = 0; i < count; ++i) {
        cmax[0] = SDL_max(cmax[0], (unsigned)c[i].r);
        cmax[1] = SDL_max(cmax[1], (unsigned)c[i].g);
        cmax[2] = SDL_max(cmax[2], (unsigned)c[i].b);
    }
    for (int i = 0; i < 16; ++i) {
        unsigned w = entries[i], t[3] = {w & 31, (w >> 5) & 31, (w >> 10) & 31};
        if (!w) {
            continue; /* transparent */
        }
        if (mode == 0) {
            adds |= 1u << i; /* B/2+F/2: any drawn texel halves the background */
            continue;
        }
        for (int ch = 0; ch < 3; ++ch) {
            if (sums ? t[ch] * cmax[ch] >= need : (t[ch] && cmax[ch])) {
                adds |= 1u << i;
                break;
            }
        }
    }
    if (!adds) {
        return 1;
    }
    r = TrimScan(tpage, umin, umax, vmin, vmax);
    box[0] = box[2] = 255;
    box[1] = box[3] = 0;
    for (int i = 0; i < 16; ++i) {
        if ((adds >> i & 1) && r->box[i][0] <= r->box[i][1]) {
            box[0] = SDL_min(box[0], r->box[i][0]);
            box[1] = SDL_max(box[1], r->box[i][1]);
            box[2] = SDL_min(box[2], r->box[i][2]);
            box[3] = SDL_max(box[3], r->box[i][3]);
        }
    }
    if (box[0] > box[1]) {
        return 1; /* none of the texels that add something is there */
    }
    if (box[0] <= umin && box[1] >= umax && box[2] <= vmin && box[3] >= vmax) {
        return 0;
    }
    for (int i = 1; i < count; ++i) {
        if (c[i].w != c[0].w) {
            return 0;
        }
    }
    return 2;
}

/* a triangle cut to the texels of box (see TrimFixedBlend); returns the area
 * kept, in PS1 pixels */
static float EmitTrimmedTriangle(const ClipVertex* a, const ClipVertex* b, const ClipVertex* c,
                                 const TexMap* m, const int box[4]) {
    ClipVertex p[8], q[8];
    float area = 0.0f;
    int n;
    p[0] = *a;
    p[1] = *b;
    p[2] = *c;
    n = ClipEdgeUV(p, 3, q, false, (float)box[0] - 0.5f, 1.0f);
    n = n >= 3 ? ClipEdgeUV(q, n, p, false, (float)box[1] + 1.5f, -1.0f) : 0;
    n = n >= 3 ? ClipEdgeUV(p, n, q, true, (float)box[2] - 0.5f, 1.0f) : 0;
    n = n >= 3 ? ClipEdgeUV(q, n, p, true, (float)box[3] + 1.5f, -1.0f) : 0;
    for (int i = 1; i + 1 < n; ++i) {
        area += fabsf((p[i].x - p[0].x) * (p[i + 1].y - p[0].y) -
                      (p[i + 1].x - p[0].x) * (p[i].y - p[0].y)) *
                0.5f;
        EmitFastTriangle(&p[0], &p[i], &p[i + 1], m);
    }
    return area;
}

/* the vertices of a polygon of a 15-bit page sample within 2.5 texels of
 * where the PS1 draws them, or of that position clamped into the drawing
 * area (clamp), and its texels spread as its pixels do (within 1.5 texels
 * and 5 %: not a mosaic's small quads of one texel each). The positions are
 * the packet's, in the frame (MakeVertex): the texels were computed from
 * them, and the precise geometry moves a vertex by up to a pixel. The
 * stealth camouflage takes texel x = x - x/4 rounded towards zero, which in
 * 16:9 lands within a pixel of x but spreads up to 1.5 texels more or less
 * than its pixels across the screen's centre (the collar), and clamps its
 * texels to the screen's edges (the feet below its bottom row). */
static bool OwnPixelsAt(const PrimVertex* v, int count, uint16_t tpage, bool clamp) {
    float pagex = (float)((tpage & 15) * 64), pagey = (float)(((tpage >> 4) & 1) * 256);
    float x0 = 0.0f, x1 = 0.0f, y0 = 0.0f, y1 = 0.0f;
    int u0 = v[0].u, u1 = v[0].u, v0 = v[0].v, v1 = v[0].v;
    for (int i = 0; i < count; ++i) {
        float x = FrameX(v[i].raw_x), y = (float)(v[i].raw_y + draw_offset.y);
        if (clamp) {
            x = SDL_min(SDL_max(x, (float)area_start.x), (float)area_end.x);
            y = SDL_min(SDL_max(y, (float)area_start.y), (float)area_end.y);
        }
        if (fabsf(pagex + (float)v[i].u - x) > 2.5f || fabsf(pagey + (float)v[i].v - y) > 2.5f) {
            return false;
        }
        x0 = i ? SDL_min(x0, x) : x;
        x1 = i ? SDL_max(x1, x) : x;
        y0 = i ? SDL_min(y0, y) : y;
        y1 = i ? SDL_max(y1, y) : y;
        u0 = SDL_min(u0, v[i].u);
        u1 = SDL_max(u1, v[i].u);
        v0 = SDL_min(v0, v[i].v);
        v1 = SDL_max(v1, v[i].v);
    }
    return fabsf((float)(u1 - u0) - (x1 - x0)) <= 1.5f + 0.05f * (x1 - x0) &&
           fabsf((float)(v1 - v0) - (y1 - y0)) <= 1.5f + 0.05f * (y1 - y0);
}

/* a polygon of a 15-bit page that samples the pixels it covers (see
 * OwnPixelsAt and fb_self) */
static bool SamplesOwnPixels(const PrimVertex* v, int count, uint16_t tpage) {
    return ((tpage >> 7) & 3) >= 2 &&
           (OwnPixelsAt(v, count, tpage, false) || OwnPixelsAt(v, count, tpage, true));
}

/* a polygon of a 15-bit page sampling the drawing area that did not pass
 * SamplesOwnPixels: counted, and each logged in a trace */
static void NoteOwnPixelsMiss(const PrimVertex* v, int count, uint16_t tpage, int umin,
                              int umax, int vmin, int vmax) {
    int pagex = (tpage & 15) * 64, pagey = ((tpage >> 4) & 1) * 256;
    if (((tpage >> 7) & 3) < 2 || pagex + umax < area_start.x || pagex + umin > area_end.x ||
        pagey + vmax < area_start.y || pagey + vmin > area_end.y) {
        return;
    }
    stats.fb_self_missed++;
    if (Tracing()) {
        TraceLine("[trace] own pixels missed: tpage %03x", tpage);
        for (int i = 0; i < count; ++i) {
            TraceLine(" (%.2f,%.2f packet %.2f,%d texel %d,%d)", v[i].x, v[i].y,
                      FrameX(v[i].raw_x), v[i].raw_y + draw_offset.y, pagex + v[i].u,
                      pagey + v[i].v);
        }
        TraceLine("\n");
    }
}

/* such a polygon, drawn with the pixels it covers as its texels: no fb
 * sampling, so nothing to end the scene for (see fb_self) */
static void EmitOwnPixels(PrimVertex* v, int count, bool raw, bool semi, uint16_t tpage,
                          float fx0, float fy0, float fx1, float fy1, float offset) {
    static const TexMap none = {false, 0.0f, 0.0f, 0.0f};
    int pagex = (tpage & 15) * 64, pagey = ((tpage >> 4) & 1) * 256;
    int umin = v[0].u, umax = v[0].u, vmin = v[0].v, vmax = v[0].v;
    DrawState s = {PROG_TEX_FBSELF, VIEW_NONE, semi ? (uint8_t)((tpage >> 5) & 3) : BLEND_NONE,
                   set_mask, check_mask, NULL, 0};
    ClipVertex c[4];
    for (int i = 1; i < count; ++i) {
        umin = SDL_min(umin, v[i].u);
        umax = SDL_max(umax, v[i].u);
        vmin = SDL_min(vmin, v[i].v);
        vmax = SDL_max(vmax, v[i].v);
    }
    if (MovesWrite(pagex + umin, pagey + vmin, SDL_min(pagex + umax, VRAM_W - 1), pagey + vmax)) {
        FlushMoves(); /* a queued move writes the pixels it takes */
    }
    for (int i = 0; i < count; ++i) {
        c[i].x = v[i].x + offset;
        c[i].y = v[i].y + offset;
        c[i].u = 0.0f;
        c[i].v = 0.0f;
        c[i].r = raw ? 128.0f : (float)v[i].r;
        c[i].g = raw ? 128.0f : (float)v[i].g;
        c[i].b = raw ? 128.0f : (float)v[i].b;
        c[i].w = 1.0f;
    }
    if (semi) {
        CountSemi(&s, true, VIEW_FB, PrimArea(v, count));
    }
    stats.fb_self++;
    /* its writes count as those of the polygons sampling fb (see solid_x0) */
    marking_fb_polygon = fb_polygon_feedback;
    BeforeDraw(fx0, fy0, fx1, fy1, true);
    UseState(&s);
    EmitFastTriangle(&c[0], &c[1], &c[2], &none);
    if (count == 4) {
        EmitFastTriangle(&c[1], &c[3], &c[2], &none);
    }
    MarkDrawn(fx0, fy0, fx1, fy1);
    marking_fb_polygon = false;
}

static void EmitTriangles(PrimVertex* v, int count, bool textured, bool raw, bool semi,
                          bool gouraud, uint16_t tpage, uint16_t clut) {
    int minx = v[0].raw_x, maxx = v[0].raw_x, miny = v[0].raw_y, maxy = v[0].raw_y;
    float fx0 = v[0].x, fx1 = v[0].x, fy0 = v[0].y, fy1 = v[0].y;
    int umin = 0, umax = 0, vmin = 0, vmax = 0;
    const void* palette = NULL;
    /* sample where the PS1 samples, at the pixel's corner */
    float offset = 0.5f / (float)scale;
    for (int i = 1; i < count; ++i) {
        minx = SDL_min(minx, v[i].raw_x);
        maxx = SDL_max(maxx, v[i].raw_x);
        miny = SDL_min(miny, v[i].raw_y);
        maxy = SDL_max(maxy, v[i].raw_y);
        fx0 = SDL_min(fx0, v[i].x);
        fx1 = SDL_max(fx1, v[i].x);
        fy0 = SDL_min(fy0, v[i].y);
        fy1 = SDL_max(fy1, v[i].y);
    }
    /* the PS1 GPU drops polygons of 1024x512 or more */
    if (maxx - minx >= 1024 || maxy - miny >= 512) {
        return;
    }
    if (skip_outside) {
        /* wholly outside the drawing area (EmitFastTriangle's test): it draws
         * nothing, so it reads nothing either. The stealth camouflage's
         * polygons below the screen, their texels clamped to its last row,
         * made the scene end for reads of what was drawn there. */
        float cx0, cy0, cx1, cy1;
        ClipBounds(&cx0, &cy0, &cx1, &cy1);
        if (fx1 + offset <= cx0 || fx0 + offset >= cx1 || fy1 + offset <= cy0 ||
            fy0 + offset >= cy1) {
            stats.outside++;
            return;
        }
    }
    if (!gouraud) {
        for (int i = 1; i < count; ++i) {
            v[i].r = v[0].r;
            v[i].g = v[0].g;
            v[i].b = v[0].b;
        }
    }
    if (textured) {
        umin = umax = v[0].u;
        vmin = vmax = v[0].v;
        for (int i = 1; i < count; ++i) {
            umin = SDL_min(umin, v[i].u);
            umax = SDL_max(umax, v[i].u);
            vmin = SDL_min(vmin, v[i].v);
            vmax = SDL_max(vmax, v[i].v);
        }
    }
    if (textured && !FastTexture(tpage, umin, umax, vmin, vmax)) {
        uint16_t flags = (tpage & 0x1FF) | (semi ? F_SEMI : 0);
        GxmVertex* out;
        PrepareTextureRead(tpage, clut, umin, umax, vmin, vmax, true);
        if (raw) {
            flags |= F_RAW;
        } else if (DitherAllowed()) {
            flags |= F_DITHER;
        }
        BeforeDraw(fx0, fy0, fx1, fy1, false);
        UseSlowStateW(v[0].w != 1.0f || v[1].w != 1.0f || v[2].w != 1.0f ||
                      (count == 4 && v[3].w != 1.0f));
        out = Reserve(count == 4 ? 6 : 3);
        PutVertex(&out[0], &v[0], offset, flags, clut);
        PutVertex(&out[1], &v[1], offset, flags, clut);
        PutVertex(&out[2], &v[2], offset, flags, clut);
        if (count == 4) {
            PutVertex(&out[3], &v[1], offset, flags, clut);
            PutVertex(&out[4], &v[3], offset, flags, clut);
            PutVertex(&out[5], &v[2], offset, flags, clut);
        }
        stats.slow++;
        if (semi) {
            semi_count[SEMI_SLOW]++;
            semi_area[SEMI_SLOW] += PrimArea(v, count);
        }
        MarkDrawn(fx0, fy0, fx1, fy1);
        return;
    }
    if (textured && programs[PROG_TEX_FBSELF].fp && (ab_test == 17 ? ab_phase != 0 : fb_self != 0)) {
        if (SamplesOwnPixels(v, count, tpage)) {
            EmitOwnPixels(v, count, raw, semi, tpage, fx0, fy0, fx1, fy1, offset);
            return;
        }
        NoteOwnPixelsMiss(v, count, tpage, umin, umax, vmin, vmax);
    }
    {
        uint8_t view = textured
                           ? PrepareFastTexture(tpage, clut, umin, umax, vmin, vmax, &palette, true)
                           : VIEW_NONE;
        DrawState s = FastState(textured, semi, textured ? tpage : cur_tpage, view, palette);
        float area = semi ? PrimArea(v, count) : 0.0f;
        int trim = 0, box[4];
        if (semi) {
            CountSemi(&s, textured, view, area);
        }
        marking_fb_polygon = view == VIEW_FB && fb_polygon_feedback;
        TexMap m = MakeTexMap(textured, tpage);
        ClipVertex c[4];
        for (int i = 0; i < count; ++i) {
            c[i].x = v[i].x + offset;
            c[i].y = v[i].y + offset;
            c[i].u = (float)v[i].u;
            c[i].v = (float)v[i].v;
            c[i].r = raw ? 128.0f : (float)v[i].r;
            c[i].g = raw ? 128.0f : (float)v[i].g;
            c[i].b = raw ? 128.0f : (float)v[i].b;
            /* a texture sampled from fb is a screen effect laid out on the
             * screen (the stealth camouflage's texels are where its vertices
             * are on screen): affine as before */
            c[i].w = view == VIEW_FB ? 1.0f : v[i].w;
            s.persp |= c[i].w != 1.0f;
        }
        if (semi && view == VIEW_P4 && IS_TEX_BLEND(s.prog) && trim_mask_safe &&
            (ab_test == 14 ? ab_phase != 0 : trim_fixed != 0)) {
            trim = TrimFixedBlend(&s, tpage, clut, umin, umax, vmin, vmax, c, count, box);
            if (trim == 1) {
                trim_skipped++;
                trim_skipped_px += area;
                marking_fb_polygon = false;
                return;
            }
        }
        if (semi && view == VIEW_P4 && IS_TEX_BLEND(s.prog) &&
            (ab_test == 16 ? ab_phase != 0 : pblend != 0)) {
            bool flat = true;
            for (int i = 1; i < count; ++i) {
                flat &= c[i].r == c[0].r && c[i].g == c[0].g && c[i].b == c[0].b;
            }
            if (flat) {
                int mode = BLEND_MODE_OF(s.prog);
                s.palette = GetBlendPalette(clut, ToByte(c[0].r), ToByte(c[0].g), ToByte(c[0].b),
                                            mode, s.prog >= PROG_TEX_QBLEND1);
                s.prog = PROG_TEX_PBLEND0 + mode;
                stats_pblend++;
            }
        }
        BeforeDraw(fx0, fy0, fx1, fy1, view == VIEW_FB);
        UseState(&s);
        if (trim == 2) {
            float kept = EmitTrimmedTriangle(&c[0], &c[1], &c[2], &m, box);
            if (count == 4) {
                kept += EmitTrimmedTriangle(&c[1], &c[3], &c[2], &m, box);
            }
            trim_cut++;
            trim_saved_px += area - kept;
        } else {
            EmitFastTriangle(&c[0], &c[1], &c[2], &m);
            if (count == 4) {
                EmitFastTriangle(&c[1], &c[3], &c[2], &m);
            }
        }
    }
    MarkDrawn(fx0, fy0, fx1, fy1);
    marking_fb_polygon = false;
}

static void EmitLine(PrimVertex a, PrimVertex b, bool semi) {
    static const TexMap flat = {false, 0.0f, 0.0f, 0.0f};
    float dx = fabsf(b.x - a.x), dy = fabsf(b.y - a.y);
    float ox, oy, ex, ey;
    DrawState s;
    if (abs(b.raw_x - a.raw_x) >= 1024 || abs(b.raw_y - a.raw_y) >= 512) {
        return;
    }
    BeforeDraw(SDL_min(a.x, b.x) - 1, SDL_min(a.y, b.y) - 1, SDL_max(a.x, b.x) + 1,
               SDL_max(a.y, b.y) + 1, false);
    s = FastState(false, semi, cur_tpage, VIEW_NONE, NULL);
    UseState(&s);
    if (dx == 0 && dy == 0) {
        EmitFastRect(a.x, a.y, a.x + 1, a.y + 1, 0, 0, 0, 0, a.r, a.g, a.b, &flat, true);
        MarkDrawn(a.x, a.y, a.x, a.y);
        return;
    }
    if (dx >= dy) {
        ox = 0;
        oy = 1;
        ex = b.x >= a.x ? 1.0f : -1.0f;
        ey = 0;
    } else {
        ox = 1;
        oy = 0;
        ex = 0;
        ey = b.y >= a.y ? 1.0f : -1.0f;
    }
    {
        ClipVertex q[4] = {
            {a.x, a.y, 0, 0, a.r, a.g, a.b, 1.0f},
            {b.x + ex, b.y + ey, 0, 0, b.r, b.g, b.b, 1.0f},
            {b.x + ex + ox, b.y + ey + oy, 0, 0, b.r, b.g, b.b, 1.0f},
            {a.x + ox, a.y + oy, 0, 0, a.r, a.g, a.b, 1.0f},
        };
        EmitFastTriangle(&q[0], &q[1], &q[2], &flat);
        EmitFastTriangle(&q[0], &q[2], &q[3], &flat);
    }
    MarkDrawn(SDL_min(a.x, b.x) - 1, SDL_min(a.y, b.y) - 1, SDL_max(a.x, b.x) + 1,
              SDL_max(a.y, b.y) + 1);
}

/* GP0 primitives that span the whole widened output (screen fades, letterbox
 * bands) must not be squeezed by the widescreen transform. Same test as
 * PSY-Z's SDL_GPU backend. */
static bool IsFullWidthBand(const u_long* packets, int length) {
    if (frame_scale_x == 1.0f || length < 3) {
        return false;
    }
    unsigned code = packets[0] >> 24;
    bool tile = (code & 0xfd) == 0x60;
    bool quad = (code & 0xfd) == 0x28;
    bool shaded = (code & 0xfd) == 0x38;
    if (!tile && !frame_transform_clip) {
        return false;
    }
    if ((!tile && !quad && !shaded) || (quad && length < 5) || (shaded && length < 8)) {
        return false;
    }
    int left = frame_centre_x - display_size.x / 2;
    int right = left + display_size.x;
    if (area_start.x != left || area_end.x + 1 != right) {
        return false;
    }
    int ys[4], xs[4];
    int top = 0, bottom = 0;
    for (int index = 0; index < (tile ? 1 : 4); ++index) {
        u_long xy = packets[index * (shaded ? 2 : 1) + 1];
        int x = Sign11((int)(xy & 0xffff));
        int y = Sign11((int)(xy >> 16)) + draw_offset.y;
        float screen_x = x * GridScale() + draw_offset.x;
        if (tile) {
            return screen_x == left &&
                   screen_x + (packets[2] & 0xffff) * GridScale() == right &&
                   (packets[2] >> 16) > 0;
        }
        if (screen_x != left && screen_x != right) {
            return false;
        }
        xs[index] = screen_x == right;
        ys[index] = y;
        if (index == 0 || y < top) {
            top = y;
        }
        if (index == 0 || y > bottom) {
            bottom = y;
        }
    }
    if (top == bottom) {
        return false;
    }
    unsigned corners = 0, colors[2] = {0, 0};
    for (int index = 0; index < 4; ++index) {
        if (ys[index] != top && ys[index] != bottom) {
            return false;
        }
        unsigned row = ys[index] == bottom;
        unsigned color = shaded ? packets[index * 2] & 0xffffff : 0;
        if ((corners & (3u << (row * 2))) && colors[row] != color) {
            return false;
        }
        colors[row] = color;
        corners |= 1u << (xs[index] + 2 * row);
    }
    return corners == 15;
}

/* the GPU thread, around the dispatch of a copied packet that starts with a
 * polygon: the game's projected vertices for it (x, y, depth each) */
void Vita_RenderPacketGeometry(const void* packet, const float* vertices, unsigned count) {
    packet_geom_at = packet;
    packet_geom = vertices;
    packet_geom_count = count;
}

/* the projected vertices of the polygon at `words` (x, y, depth each), or
 * NULL: it is drawn as before */
static const float* PolygonGeometry(const u_long* words, int count, int stride) {
    static bool sync_mode_checked, sync_mode;
    static float local[12];
    if (geom_screen_aligned || geom_fb_sampling) {
        return NULL;
    }
    if (packet_geom_at) {
        return words == packet_geom_at && (int)packet_geom_count == count ? packet_geom : NULL;
    }
    if (!sync_mode_checked) {
        /* without the GPU thread the packets are the game's own, as on PC */
        sync_mode = !Vita_GpuThreadOnRenderThread();
        sync_mode_checked = true;
    }
    if (!geom_callback || !sync_mode) {
        return NULL;
    }
    for (int k = 0; k < count; ++k) {
        PsyzProjectedVertex p;
        if (!geom_callback(words + 1 + k * stride, &p) || !(p.depth >= 1.0f) ||
            !isfinite(p.depth) || !isfinite(p.x) || !isfinite(p.y)) {
            return NULL;
        }
        local[3 * k] = p.x;
        local[3 * k + 1] = p.y;
        local[3 * k + 2] = p.depth;
    }
    return local;
}

/* a projected polygon: its vertices at their float positions (same mapping
 * as MakeVertex) and/or w = depth over the polygon's largest depth for the
 * texture coordinates. raw_x and raw_y keep the packet's, for the PS1 GPU's
 * size limit. */
static void ApplyGeometry(PrimVertex* v, int count, const float* g, bool textured) {
    if (geom_precision && (geom_debug & 1)) {
        float grid = GridScale();
        bool transform = !frame_transform_bypass && frame_scale_x != 1.0f;
        for (int i = 0; i < count; ++i) {
            float x = g[3 * i] * grid + draw_offset.x;
            if (transform) {
                x = frame_centre_x + (x - frame_centre_x) * frame_scale_x;
            }
            v[i].x = x;
            v[i].y = g[3 * i + 1] + (float)draw_offset.y;
            stats.precise_shift +=
                fabsf(g[3 * i] - (float)v[i].raw_x) + fabsf(g[3 * i + 1] - (float)v[i].raw_y);
        }
        stats.precise_vertices += (unsigned)count;
    }
    if (textured && UseWPrograms()) {
        float far = g[2], inverse;
        for (int i = 1; i < count; ++i) {
            far = SDL_max(far, g[3 * i + 2]);
        }
        inverse = 1.0f / far;
        for (int i = 0; i < count; ++i) {
            v[i].w = g[3 * i + 2] * inverse;
        }
    }
    stats.projected++;
}

static int DrawPrimitive(u_long* words, int max_len) {
    int code = (int)(words[0] >> 24);
    bool textured = (code & 0x04) != 0;
    bool gouraud = (code & 0x10) != 0;
    bool semi = (code & 0x02) != 0;
    bool raw = textured && (code & 1);
    bool polygon = !(code & 0x40);
    bool line = (code & 0x40) && !(code & 0x20);
    int at = 1;

    if (polygon && (code & 0x20)) {
        int count = (code & 0x08) ? 4 : 3;
        int required = 1 + count * (1 + textured) + (count - 1) * gouraud;
        PrimVertex v[4];
        uint16_t clut = 0, tpage = cur_tpage;
        uint32_t color = words[0];
        const float* geometry = NULL;
        if (max_len < required) {
            return max_len;
        }
        stats.polygons++;
        if ((geom_precision && (geom_debug & 1)) || (textured && UseWPrograms())) {
            geometry = PolygonGeometry(words, count, 1 + textured + gouraud);
        }
        for (int i = 0; i < count; ++i) {
            v[i] = MakeVertex(words[at++], color);
            if (textured) {
                uint32_t uv = words[at++];
                v[i].u = uv & 0xFF;
                v[i].v = (uv >> 8) & 0xFF;
                if (i == 0) {
                    clut = (uint16_t)(uv >> 16);
                } else if (i == 1) {
                    tpage = (uint16_t)(uv >> 16);
                }
            }
            if (gouraud && i + 1 < count) {
                color = words[at++];
            }
        }
        if (geometry) {
            ApplyGeometry(v, count, geometry, textured);
        }
        EmitTriangles(v, count, textured, raw, semi, gouraud, tpage, clut);
        return at;
    }
    if (line) {
        int points = ((code >> 2) & 3) + 1;
        bool padding = points != 1;
        int required;
        if (points == 1) {
            points = 2;
        }
        required = 1 + points + (points - 1) * gouraud + padding;
        if (max_len < required) {
            return max_len;
        }
        PrimVertex prev = {0};
        uint32_t color = words[0];
        for (int i = 0; i < points && at < max_len; ++i) {
            PrimVertex cur = MakeVertex(words[at++], color);
            if (i) {
                EmitLine(prev, cur, semi);
            }
            prev = cur;
            if (gouraud && i + 1 < points && at < max_len) {
                color = words[at++];
            }
        }
        if (padding && at < max_len) {
            at++;
        }
        return at;
    }
    if ((code & 0x60) == 0x60) {
        int required = 2 + textured + ((code & 0x18) == 0);
        if (max_len < required) {
            return max_len;
        }
        PrimVertex origin = MakeVertex(words[at++], words[0]);
        uint16_t clut = 0;
        int u = 0, v = 0, w, h;
        if (textured) {
            uint32_t uv = words[at++];
            u = uv & 0xFF;
            v = (uv >> 8) & 0xFF;
            clut = (uint16_t)(uv >> 16);
        }
        switch (code & ~3) {
        case 0x60:
        case 0x64:
            w = (short)(words[at] & 0xFFFF);
            h = (short)(words[at++] >> 16);
            break;
        case 0x68:
        case 0x6c:
            w = h = 1;
            break;
        case 0x70:
        case 0x74:
            w = h = 8;
            break;
        default:
            w = h = 16;
            break;
        }
        if (w <= 0 || h <= 0) {
            return at;
        }
        int source_w = w;
        float width = (float)w * GridScale();
        if (!frame_transform_bypass && frame_scale_x != 1.0f) {
            width *= frame_scale_x;
        }
        if (!textured || FastTexture(cur_tpage, u, u + source_w - 1, v, v + h - 1)) {
            const void* palette = NULL;
            uint8_t view = textured ? PrepareFastTexture(cur_tpage, clut, u, u + source_w - 1, v,
                                                         v + h - 1, &palette, false)
                                    : VIEW_NONE;
            DrawState s = FastState(textured, semi, cur_tpage, view, palette);
            if (semi) {
                CountSemi(&s, textured, view, width * (float)h);
            }
            if (semi && view == VIEW_P4 && IS_TEX_BLEND(s.prog) &&
                (ab_test == 16 ? ab_phase != 0 : pblend != 0)) {
                int mode = BLEND_MODE_OF(s.prog);
                s.palette = GetBlendPalette(clut, raw ? 128 : origin.r, raw ? 128 : origin.g,
                                            raw ? 128 : origin.b, mode, s.prog >= PROG_TEX_QBLEND1);
                s.prog = PROG_TEX_PBLEND0 + mode;
                stats_pblend++;
            }
            TexMap m = MakeTexMap(textured, cur_tpage);
            BeforeDraw(origin.x, origin.y, origin.x + width - 1, origin.y + h - 1, view == VIEW_FB);
            UseState(&s);
            EmitFastRect(origin.x, origin.y, origin.x + width, origin.y + h, (float)u, (float)v,
                         (float)(u + source_w), (float)(v + h), raw ? 128 : origin.r,
                         raw ? 128 : origin.g, raw ? 128 : origin.b, &m, true);
        } else {
            uint16_t flags = (cur_tpage & 0x1FF) | (semi ? F_SEMI : 0) | (raw ? F_RAW : 0);
            if (semi) {
                semi_count[SEMI_SLOW]++;
                semi_area[SEMI_SLOW] += width * (float)h;
            }
            PrepareTextureRead(cur_tpage, clut, u, u + source_w - 1, v, v + h - 1, true);
            BeforeDraw(origin.x, origin.y, origin.x + width - 1, origin.y + h - 1, false);
            EmitRectSlow(origin.x, origin.y, origin.x + width, origin.y + h, u, v,
                         (float)(u + source_w), (float)(v + h), origin.r, origin.g, origin.b,
                         flags, clut);
        }
        MarkDrawn(origin.x, origin.y, origin.x + width - 1, origin.y + h - 1);
        return at;
    }
    WARNF("unsupported GP0 primitive %02x", code);
    return 1;
}

static int PushPrim(u_long* packets, int max_len);

/* "profprims 0|1": time every primitive (the profiler's "prims" slot). Off
 * by default: two clock reads per primitive at 0.7 us each (startup line
 * "[vita] profiler clock read") cost the render thread about 0.6 ms per frame,
 * on the path that delays the GPU's start */
static int prof_prims = 0;

int Draw_PushPrim(u_long* packets, int max_len) {
    uint64_t t0;
    int consumed;
    if (!prof_prims) {
        return PushPrim(packets, max_len);
    }
    t0 = Vita_ProfileNow();
    consumed = PushPrim(packets, max_len);
    Vita_ProfileAdd(VPROF_PRIMS, Vita_ProfileNow() - t0);
    return consumed;
}

static int PushPrim(u_long* packets, int max_len) {
    int consumed;
    bool band;
    if (max_len <= 0) {
        return 0;
    }
    if (!context && !InitPlatform()) {
        return max_len;
    }
    stats.prims++;
    if ((packets[0] >> 24) & 0x04) {
        stats.textured++;
    }
    if (check_mask) {
        frame_mask_uses++;
    }
    if (Tracing()) {
        char line[256];
        int n = snprintf(line, sizeof(line), "[trace] prim");
        for (int i = 0; i < max_len && i < 13 && n > 0 && n < (int)sizeof(line); ++i) {
            n += snprintf(line + n, sizeof(line) - n, " %08lx", (unsigned long)packets[i]);
        }
        TraceLine("%s | area %d,%d-%d,%d ofs %d,%d tpage %03x tw %02x%02x%02x%02x mask %d%d\n",
               line, area_start.x, area_start.y, area_end.x, area_end.y, draw_offset.x,
               draw_offset.y, cur_tpage, twin[0], twin[1], twin[2], twin[3], set_mask,
               check_mask);
    }
    if (pending_move_count && MovesTouch(area_start.x, area_start.y, area_end.x, area_end.y)) {
        FlushMoves();
    }
    band = IsFullWidthBand(packets, max_len);
    if (band) {
        /* letterbox bands (at most 64 rows: not a full-screen fill), as
         * tiles or as flat or shaded quads (fades) */
        unsigned code = (unsigned)(packets[0] >> 24);
        int y0 = 0, y1 = -1;
        if ((code & 0xFC) == 0x60 && max_len >= 3) {
            y0 = Sign11((int)(packets[1] >> 16)) + draw_offset.y;
            y1 = y0 + (int)(packets[2] >> 16);
        } else if ((code & 0xE8) == 0x28 && max_len >= ((code & 0x10) ? 8 : 5)) {
            int step = (code & 0x10) ? 2 : 1;
            for (int k = 0; k < 4; ++k) {
                int y = Sign11((int)(packets[1 + k * step] >> 16)) + draw_offset.y;
                if (k == 0 || y < y0) {
                    y0 = y;
                }
                if (k == 0 || y > y1) {
                    y1 = y;
                }
            }
        }
        if (y1 - y0 > 0 && y1 - y0 <= 64) {
            band_bottom_drawn |= y0 <= 186 && y1 >= 223;
            probe_band |= y0 <= 186 && y1 >= 223;
            band_top_drawn |= y0 <= 2 && y1 >= 22;
        }
    }
    if (band) {
        FlushBatch();
        frame_transform_bypass = true;
        clip_dirty = true;
        if (Tracing()) {
            TraceLine("[trace] full-width band\n");
        }
    }
    if (WindowsOn()) {
        /* primitives stay inside the drawing area (GP0 02 fills, which do
         * not, come through Draw_ClearImage and set their own rectangle) */
        float x0, y0, x1, y1;
        ClipBounds(&x0, &y0, &x1, &y1);
        NeedRect(x0, y0, x1, y1);
    }
    consumed = DrawPrimitive(packets, max_len);
    if (band) {
        FlushBatch();
        frame_transform_bypass = false;
        clip_dirty = true;
    }
    return consumed;
}

/* ===== transfers ===== */

static bool ClipRect(PS1_RECT* rect, int* x, int* y, int* w, int* h) {
    *x = CLAMP(rect->x, 0, VRAM_W);
    *y = CLAMP(rect->y, 0, VRAM_H);
    *w = CLAMP(rect->x + rect->w, 0, VRAM_W) - *x;
    *h = CLAMP(rect->y + rect->h, 0, VRAM_H) - *y;
    return *w > 0 && *h > 0;
}

/* fb_split: the PS1 column where a transfer rectangle (fill, copy into fb)
 * that crosses both fixed windows is cut in two (the left window's last
 * whole column + 1), or 0 when it fits one of them */
static int SplitColumn(int x, int w) {
    int cut, right;
    if (!fb_split) {
        return 0;
    }
    cut = (int)(fb_surface_w / scale);
    right = (int)(fb_right_x0 / scale);
    return x < right && x + w > cut ? cut : 0;
}

/* mirrors a vram16 rectangle into fb; the transfer already applied the mask
 * rules to vram16, so the copy writes it as is (mask bit included) */
static void CopyToFb(int x, int y, int w, int h) {
    static const TexMap copy_map = {true, 0.0f, 0.0f, 1.0f / VRAM_W};
    DrawState s = {PROG_COPY, VIEW_1555, BLEND_NONE, 0, 0, NULL};
    int cut = SplitColumn(x, w);
    if (cut) {
        CopyToFb(x, y, cut - x, h);
        CopyToFb(cut, y, x + w - cut, h);
        return;
    }
    BeforeFbWrite(x, y, x + w - 1, y + h - 1, false);
    UseState(&s);
    NeedRect((float)x, (float)y, (float)(x + w), (float)(y + h));
    EmitFastRect((float)x, (float)y, (float)(x + w), (float)(y + h), (float)x, (float)y,
                 (float)(x + w), (float)(y + h), 0, 0, 0, &copy_map, false);
    TilesMark(reads_now, x, y, x + w - 1, y + h - 1);
    SceneMark(x, y, x + w - 1, y + h - 1);
}

/* the same from a staged rectangle (see StageRect): its own texture, so the
 * copy goes in the current scene without waiting for vram16 to get it */
static void CopyToFbStaged(int x, int y, int w, int h, const SceGxmTexture* tex,
                           const TexMap* map) {
    DrawState s = {PROG_COPY, VIEW_STAGE, BLEND_NONE, 0, 0, tex};
    int cut = SplitColumn(x, w);
    if (cut) {
        CopyToFbStaged(x, y, cut - x, h, tex, map);
        CopyToFbStaged(cut, y, x + w - cut, h, tex, map);
        return;
    }
    BeforeFbWrite(x, y, x + w - 1, y + h - 1, false);
    UseState(&s);
    NeedRect((float)x, (float)y, (float)(x + w), (float)(y + h));
    EmitFastRect((float)x, (float)y, (float)(x + w), (float)(y + h), (float)x, (float)y,
                 (float)(x + w), (float)(y + h), 0, 0, 0, map, false);
    SceneMark(x, y, x + w - 1, y + h - 1);
}

/* the words of a vram_cpu rectangle copied into this frame's staging region,
 * and a texture over them for the copy draw; false when there is no room */
static bool StageRect(int x, int y, int w, int h, void** data, unsigned* stride,
                      SceGxmTexture** tex) {
    unsigned pitch = ((unsigned)w * 2u + 31u) & ~31u;
    uint8_t* at = (uint8_t*)(((uintptr_t)stage_cursor + 63u) & ~(uintptr_t)63u);
    SceGxmTexture* t;
    if (stage_texture_count == STAGE_TEXTURES || at + (size_t)pitch * (unsigned)h > stage_end) {
        return false;
    }
    for (int row = 0; row < h; ++row) {
        memcpy(at + (size_t)row * pitch, vram_cpu + (size_t)(y + row) * VRAM_W + x, (size_t)w * 2);
    }
    t = &stage_textures[frame_parity][stage_texture_count];
    if (sceGxmTextureInitLinearStrided(t, at, SCE_GXM_TEXTURE_FORMAT_U1U5U5U5_ABGR, pitch / 2u,
                                       (unsigned)h, pitch) < 0) {
        return false;
    }
    sceGxmTextureSetMinFilter(t, SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetMagFilter(t, SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetUAddrMode(t, SCE_GXM_TEXTURE_ADDR_CLAMP);
    sceGxmTextureSetVAddrMode(t, SCE_GXM_TEXTURE_ADDR_CLAMP);
    stage_texture_count++;
    stage_cursor = at + (size_t)pitch * (unsigned)h;
    *data = at;
    *stride = pitch;
    *tex = t;
    return true;
}

/* the staged writes into vram16 now: the current scene ends first when one
 * is open (a draw is about to sample them) */
static void FlushUploads(void) {
    if (in_scene) {
        stats.upload_breaks++;
        EndScene(); /* which issues them */
    } else if (upload_count) {
        IssueUploads();
    }
}

/* after the CPU wrote a rectangle of vram_cpu: vram16 and fb get it, in order
 * with the GPU's work (see the comment at the top). mirror: fb gets it by a
 * copy draw (a fill draws its colour itself) */
static void SyncWrite(int x, int y, int w, int h, bool mirror) {
    if (CpuWriteStaged(x, y, x + w - 1, y + h - 1)) {
        void* data;
        unsigned stride;
        SceGxmTexture* tex;
        if (upload_count == MAX_UPLOADS) {
            FlushUploads();
        }
        if (StageRect(x, y, w, h, &data, &stride, &tex)) {
            TexMap map = {true, (float)-x, (float)-y, 2.0f / (float)stride, 1.0f / (float)h};
            uploads[upload_count++] = (Upload){x, y, w, h, data, stride};
            TilesMark(vram_staged, x, y, x + w - 1, y + h - 1);
            stats.staged++;
            stats.staged_px += (unsigned)(w * h);
            if (!in_scene) {
                IssueUploads(); /* no open scene of reads to wait for */
            }
            if (mirror) {
                CopyToFbStaged(x, y, w, h, tex, &map);
            }
            return;
        }
        FinishGpuAt("staging region full"); /* nothing reads or writes vram16 then */
    }
    for (int row = 0; row < h; ++row) {
        memcpy(vram16 + (size_t)(y + row) * VRAM_W + x, vram_cpu + (size_t)(y + row) * VRAM_W + x,
               (size_t)w * 2);
    }
    if (mirror) {
        CopyToFb(x, y, w, h);
    }
}

static void TraceTransfer(const char* what, int x, int y, int w, int h) {
    if (Tracing()) {
        TraceLine("[trace] %s %d,%d %dx%d mask %d%d\n", what, x, y, w, h, set_mask, check_mask);
    }
}

static void WriteTransfer(uint16_t* target, uint16_t source) {
    if (!check_mask || !(*target & 0x8000)) {
        *target = source | (set_mask ? 0x8000 : 0);
    }
}

static void XferLoadImage(PS1_RECT* rect, u_long* p);

void Draw_LoadImage(PS1_RECT* rect, u_long* p) {
    uint64_t t0 = Vita_ProfileNow();
    XferLoadImage(rect, p);
    Vita_ProfileAdd(VPROF_XFER, Vita_ProfileNow() - t0);
}

static void XferLoadImage(PS1_RECT* rect, u_long* p) {
    const uint16_t* src = (const uint16_t*)p;
    int x, y, w, h;
    if (!context && !InitPlatform()) {
        return;
    }
    stats.load++;
    if (!ClipRect(rect, &x, &y, &w, &h)) {
        return;
    }
    stats.load_px += (unsigned)(w * h);
    TraceTransfer("load", x, y, w, h);
    PresentationMark(x, y, x + w - 1, y + h - 1);
    if (set_mask || check_mask) {
        Resolve(x, y, x + w - 1, y + h - 1); /* the mask test reads the target */
    }
    PrepareCpuWrite(x, y, x + w - 1, y + h - 1);
    for (int row = 0; row < h; ++row) {
        const uint16_t* in = src + (size_t)(row + y - rect->y) * rect->w + (x - rect->x);
        uint16_t* out = vram_cpu + (size_t)(y + row) * VRAM_W + x;
        if (!set_mask && !check_mask) {
            memcpy(out, in, (size_t)w * 2);
        } else {
            for (int col = 0; col < w; ++col) {
                WriteTransfer(&out[col], in[col]);
            }
        }
    }
    RowsChanged(y, h);
    SyncWrite(x, y, w, h, true);
    TilesClearCovered(gpu_dirty, x, y, w, h);
}

static void XferStoreImage(PS1_RECT* rect, u_long* p);

void Draw_StoreImage(PS1_RECT* rect, u_long* p) {
    uint64_t t0 = Vita_ProfileNow();
    XferStoreImage(rect, p);
    Vita_ProfileAdd(VPROF_XFER, Vita_ProfileNow() - t0);
}

static void XferStoreImage(PS1_RECT* rect, u_long* p) {
    uint16_t* dst = (uint16_t*)p;
    if (rect->w <= 0 || rect->h <= 0) {
        return;
    }
    stats.store++;
    stats.store_px += (unsigned)(rect->w * rect->h);
    TraceTransfer("store", rect->x, rect->y, rect->w, rect->h);
    if (context) {
        int x0 = SDL_max(rect->x, 0), y0 = SDL_max(rect->y, 0);
        int x1 = SDL_min(rect->x + rect->w, VRAM_W) - 1, y1 = SDL_min(rect->y + rect->h, VRAM_H) - 1;
        Resolve(x0, y0, x1, y1);
        PrepareCpuRead(x0, y0, x1, y1);
    }
    for (int row = 0; row < rect->h; ++row) {
        for (int col = 0; col < rect->w; ++col) {
            int vx = rect->x + col, vy = rect->y + row;
            dst[row * rect->w + col] =
                ((unsigned)vx < VRAM_W && (unsigned)vy < VRAM_H && vram_cpu)
                    ? vram_cpu[vy * VRAM_W + vx]
                    : 0;
        }
    }
}

static void XferMoveImage(PS1_RECT* rect, unsigned int x, unsigned int y);

/* A VRAM move done by the GPU's transfer engine, in order with the drawing:
 * the copy waits for the scenes before it (which read the old contents), the
 * next scene waits for the copy, and the CPU goes on without waiting. fb,
 * the master copy, is always moved; vram16 too when it is current there,
 * otherwise the destination is left "drawn by the GPU" like its source.
 * (Moving on the CPU made it wait for every queued draw that read either
 * rectangle: up to 19 ms per frame in the opening demo.) */
/* one rectangle within a surface; sceGxmTransferCopy takes at most 1024x1024
 * pixels per call (0x805B0003 beyond), so larger ones go in blocks */
static bool TransferCopy(SceGxmTransferFormat format, void* src, int src_stride, int sx, int sy,
                         void* dst, int dst_stride, int dx, int dy, int w, int h) {
    for (int y = 0; y < h; y += 1024) {
        for (int x = 0; x < w; x += 1024) {
            int bw = SDL_min(1024, w - x), bh = SDL_min(1024, h - y);
            int err = sceGxmTransferCopy(
                (uint32_t)bw, (uint32_t)bh, 0, 0, SCE_GXM_TRANSFER_COLORKEY_NONE, format,
                SCE_GXM_TRANSFER_LINEAR, src, (uint32_t)(sx + x), (uint32_t)(sy + y), src_stride,
                format, SCE_GXM_TRANSFER_LINEAR, dst, (uint32_t)(dx + x), (uint32_t)(dy + y),
                dst_stride, NULL, SCE_GXM_TRANSFER_FRAGMENT_SYNC, NULL);
            if (err < 0) {
                static bool reported;
                if (!reported) {
                    ERRORF("sceGxmTransferCopy(%dx%d) 0x%08X", bw, bh, (unsigned)err);
                    reported = true;
                }
                return false;
            }
        }
    }
    return true;
}

static bool TransferRect(SceGxmTransferFormat format, void* base, int stride, int sx, int sy,
                         int dx, int dy, int w, int h) {
    return TransferCopy(format, base, stride, sx, sy, base, stride, dx, dy, w, h);
}

/* the staged writes into vram16 by the transfer engine: after the scenes
 * already submitted (FRAGMENT_SYNC: their draws read the old words), before
 * the next one (transfer_pending makes it wait) */
static void IssueUploads(void) {
    int n = upload_count, failed = 0;
    upload_count = 0;
    memset(vram_staged, 0, sizeof(vram_staged));
    for (int i = 0; i < n; ++i) {
        const Upload* u = &uploads[i];
        if (!TransferCopy(SCE_GXM_TRANSFER_FORMAT_U1U5U5U5_ABGR, u->data, (int)u->stride, 0, 0,
                          vram16, VRAM_W * 2, u->x, u->y, u->w, u->h)) {
            failed++;
        }
        TilesMark(vram_pending[frame_parity], u->x, u->y, u->x + u->w - 1, u->y + u->h - 1);
    }
    transfer_pending = true;
    stats.uploads += (unsigned)n;
    if (failed) {
        /* the transfer engine refused: wait for the GPU and copy them on the CPU */
        sceGxmFinish(context);
        sceGxmTransferFinish();
        for (int i = 0; i < n; ++i) {
            const Upload* u = &uploads[i];
            for (int row = 0; row < u->h; ++row) {
                memcpy(vram16 + (size_t)(u->y + row) * VRAM_W + u->x,
                       (const uint8_t*)u->data + (size_t)row * u->stride, (size_t)u->w * 2);
            }
        }
    }
}

/* false if the GPU could not do it (the caller moves on the CPU) */
static bool GpuMoveNow(int sx, int sy, int dx, int dy, int w, int h) {
    bool stale = TilesHit(gpu_dirty, sx, sy, sx + w - 1, sy + h - 1);
    int s = (int)scale;
    EndScene(); /* transfers are ordered between scenes */
    if (!TransferRect(SCE_GXM_TRANSFER_FORMAT_U8U8U8U8_ABGR, fb_data, (int)fb_stride * 4, sx * s,
                      sy * s, dx * s, dy * s, w * s, h * s)) {
        return false;
    }
    transfer_pending = true;
    if (stale) {
        TilesMark(gpu_dirty, dx, dy, dx + w - 1, dy + h - 1);
    } else {
        if (!TransferRect(SCE_GXM_TRANSFER_FORMAT_U1U5U5U5_ABGR, vram16, VRAM_W * 2, sx, sy, dx,
                          dy, w, h)) {
            /* fb was moved but vram16 not: let a resolve bring it over */
            TilesMark(gpu_dirty, dx, dy, dx + w - 1, dy + h - 1);
        } else {
            /* vram_cpu at once (the rectangles do not overlap) */
            for (int row = 0; row < h; ++row) {
                memcpy(vram_cpu + (size_t)(dy + row) * VRAM_W + dx,
                       vram_cpu + (size_t)(sy + row) * VRAM_W + sx, (size_t)w * 2);
            }
            TilesMark(vram_pending[frame_parity], dx, dy, dx + w - 1, dy + h - 1);
            TilesMark(reads_now, sx, sy, sx + w - 1, sy + h - 1);
            TilesClearCovered(gpu_dirty, dx, dy, w, h);
            RowsChanged(dy, h);
        }
    }
    stats.gpu_moves++;
    return true;
}

static void CpuMove(int src_x, int src_y, int dst_x, int dst_y, int w, int h);

static bool MovesTouch(int x0, int y0, int x1, int y1) {
    return pending_move_count &&
           (TilesHit(move_src, x0, y0, x1, y1) || TilesHit(move_dst, x0, y0, x1, y1));
}

static bool MovesWrite(int x0, int y0, int x1, int y1) {
    return pending_move_count && TilesHit(move_dst, x0, y0, x1, y1);
}

/* issues the queued moves in order (the queue is emptied first: the CPU
 * fallback must not flush it again) */
static void FlushMoves(void) {
    PendingMove moves[MAX_PENDING_MOVES];
    int n = pending_move_count;
    if (!n) {
        return;
    }
    memcpy(moves, pending_moves, sizeof(PendingMove) * (size_t)n);
    pending_move_count = 0;
    memset(move_src, 0, sizeof(move_src));
    memset(move_dst, 0, sizeof(move_dst));
    if (Tracing()) {
        TraceLine("[trace] moves issued (%d)\n", n);
    }
    for (int i = 0; i < n; ++i) {
        const PendingMove* m = &moves[i];
        if (!GpuMoveNow(m->sx, m->sy, m->dx, m->dy, m->w, m->h)) {
            /* queued without mask rules: run the fallback without them too */
            int saved_set = set_mask, saved_check = check_mask;
            set_mask = check_mask = 0;
            CpuMove(m->sx, m->sy, m->dx, m->dy, m->w, m->h);
            set_mask = saved_set;
            check_mask = saved_check;
        }
    }
}

/* a move the GPU can do: queued, so that it does not end the scene */
static bool GpuMove(int sx, int sy, int dx, int dy, int w, int h) {
    if (!defer_moves) {
        return GpuMoveNow(sx, sy, dx, dy, w, h);
    }
    if (pending_move_count == MAX_PENDING_MOVES) {
        FlushMoves();
    }
    pending_moves[pending_move_count++] = (PendingMove){sx, sy, dx, dy, w, h};
    TilesMark(move_src, sx, sy, sx + w - 1, sy + h - 1);
    TilesMark(move_dst, dx, dy, dx + w - 1, dy + h - 1);
    return true;
}

void Draw_MoveImage(PS1_RECT* rect, unsigned int x, unsigned int y) {
    uint64_t t0 = Vita_ProfileNow();
    XferMoveImage(rect, x, y);
    Vita_ProfileAdd(VPROF_XFER, Vita_ProfileNow() - t0);
}

static void XferMoveImage(PS1_RECT* rect, unsigned int x, unsigned int y) {
    int src_x = CLAMP(rect->x, 0, VRAM_W - 1);
    int src_y = CLAMP(rect->y, 0, VRAM_H - 1);
    int dst_x = CLAMP((int)x, 0, VRAM_W - 1);
    int dst_y = CLAMP((int)y, 0, VRAM_H - 1);
    int max_w = SDL_min(VRAM_W - src_x, VRAM_W - dst_x);
    int max_h = SDL_min(VRAM_H - src_y, VRAM_H - dst_y);
    int w = CLAMP(rect->w, 0, max_w);
    int h = CLAMP(rect->h, 0, max_h);
    if (!context && !InitPlatform()) {
        return;
    }
    stats.move++;
    if (!w || !h) {
        return;
    }
    stats.move_px += (unsigned)(w * h);
    if (Tracing()) {
        TraceLine("[trace] move %d,%d %dx%d -> %d,%d\n", src_x, src_y, w, h, dst_x, dst_y);
    }
    PresentationMark(dst_x, dst_y, dst_x + w - 1, dst_y + h - 1);
    /* the mask rules and overlapping rectangles stay on the CPU */
    if (!set_mask && !check_mask &&
        (src_x + w <= dst_x || dst_x + w <= src_x || src_y + h <= dst_y ||
         dst_y + h <= src_y) &&
        gpu_moves_on && GpuMove(src_x, src_y, dst_x, dst_y, w, h)) {
        return;
    }
    CpuMove(src_x, src_y, dst_x, dst_y, w, h);
}

/* a move on the CPU (mask rules, overlapping rectangles, no GPU path) */
static void CpuMove(int src_x, int src_y, int dst_x, int dst_y, int w, int h) {
    static uint16_t line[VRAM_W];
    Resolve(src_x, src_y, src_x + w - 1, src_y + h - 1);
    PrepareCpuRead(src_x, src_y, src_x + w - 1, src_y + h - 1);
    if (set_mask || check_mask) {
        Resolve(dst_x, dst_y, dst_x + w - 1, dst_y + h - 1);
    }
    PrepareCpuWrite(dst_x, dst_y, dst_x + w - 1, dst_y + h - 1);
    /* rows in the order that never reads a row already overwritten */
    for (int i = 0; i < h; ++i) {
        int row = dst_y > src_y ? h - 1 - i : i;
        memcpy(line, vram_cpu + (size_t)(src_y + row) * VRAM_W + src_x, (size_t)w * 2);
        uint16_t* out = vram_cpu + (size_t)(dst_y + row) * VRAM_W + dst_x;
        for (int col = 0; col < w; ++col) {
            WriteTransfer(&out[col], line[col]);
        }
    }
    RowsChanged(dst_y, h);
    SyncWrite(dst_x, dst_y, w, h, true);
    TilesClearCovered(gpu_dirty, dst_x, dst_y, w, h);
}

static void XferClearImage(PS1_RECT* rect, u_char r, u_char g, u_char b);

void Draw_ClearImage(PS1_RECT* rect, u_char r, u_char g, u_char b) {
    uint64_t t0 = Vita_ProfileNow();
    XferClearImage(rect, r, g, b);
    Vita_ProfileAdd(VPROF_XFER, Vita_ProfileNow() - t0);
}

static void XferClearImage(PS1_RECT* rect, u_char r, u_char g, u_char b) {
    static const TexMap flat = {false, 0.0f, 0.0f, 0.0f};
    /* the fill ignores the drawing area and the mask, and clears the mask bit */
    DrawState s = {PROG_FLAT, VIEW_NONE, BLEND_NONE, 0, 0, NULL};
    int x, y, w, h;
    unsigned r5 = r >> 3, g5 = g >> 3, b5 = b >> 3;
    uint16_t color = (uint16_t)(r5 | (g5 << 5) | (b5 << 10));
    if (!context && !InitPlatform()) {
        return;
    }
    stats.clear++;
    if (!ClipRect(rect, &x, &y, &w, &h)) {
        return;
    }
    stats.clear_px += (unsigned)(w * h);
    TraceTransfer("clear", x, y, w, h);
    PresentationMark(x, y, x + w - 1, y + h - 1);
    PrepareCpuWrite(x, y, x + w - 1, y + h - 1);
    for (int row = 0; row < h; ++row) {
        uint16_t* out = vram_cpu + (size_t)(y + row) * VRAM_W + x;
        for (int col = 0; col < w; ++col) {
            out[col] = color;
        }
    }
    RowsChanged(y, h);
    SyncWrite(x, y, w, h, false); /* fb: the fill below */
    BeforeFbWrite(x, y, x + w - 1, y + h - 1, false);
    UseState(&s);
    {
        /* fb gets the colour vram16 has, so a resolve finds the same word;
         * in two parts when the rectangle crosses both fb windows */
        int cut = SplitColumn(x, w);
        int parts[2][2] = {{x, cut ? cut : x + w}, {cut, x + w}};
        for (int i = 0; i < (cut ? 2 : 1); ++i) {
            float px0 = (float)parts[i][0], px1 = (float)parts[i][1];
            NeedRect(px0, (float)y, px1, (float)(y + h));
            EmitFastRect(px0, (float)y, px1, (float)(y + h), 0, 0, 0, 0,
                         (uint8_t)((r5 << 3) | (r5 >> 2)), (uint8_t)((g5 << 3) | (g5 >> 2)),
                         (uint8_t)((b5 << 3) | (b5 >> 2)), &flat, false);
        }
    }
    TilesClearCovered(gpu_dirty, x, y, w, h);
    SceneMark(x, y, x + w - 1, y + h - 1);
}

/* ===== drawing state (GP0 E1h-E6h) ===== */

void Draw_SetTexpageMode(ParamDrawTexpageMode* p) {
    uint16_t mode = *(uint16_t*)p;
    cur_tpage = mode & 0x1FF;
    dither_enabled = (mode & 0x200) != 0;
}

void Draw_SetTextureWindow(unsigned int mask_x, unsigned int mask_y,
                           unsigned int off_x, unsigned int off_y) {
    mask_x &= 31;
    mask_y &= 31;
    twin[0] = (uint8_t)~(mask_x * 8);
    twin[1] = (uint8_t)~(mask_y * 8);
    twin[2] = (uint8_t)((off_x & mask_x) * 8);
    twin[3] = (uint8_t)((off_y & mask_y) * 8);
}

void Draw_SetAreaStart(int x, int y) {
    if (area_start.x != x || area_start.y != y) {
        FlushBatch();
        area_start = (Posi){x, y};
        clip_dirty = true;
    }
}

void Draw_SetAreaEnd(int x, int y) {
    if (area_end.x != x || area_end.y != y) {
        FlushBatch();
        area_end = (Posi){x, y};
        clip_dirty = true;
    }
}

void Draw_SetOffset(int x, int y) {
    draw_offset = (Posi){Sign11(x), Sign11(y)};
}

static void GridOnGpuThread(void* arg) {
    const unsigned* a = arg;
    Draw_SetHorizontalGrid(a[0], a[1]);
}

int Draw_SetHorizontalGrid(unsigned int source_width, unsigned int target_width) {
    if (!source_width || !target_width) {
        return -1;
    }
    if (Vita_GpuThreadForward()) {
        unsigned a[2] = {source_width, target_width};
        Vita_GpuThreadCall(GridOnGpuThread, a, sizeof(a), false);
        return 0;
    }
    grid_source = source_width;
    grid_target = target_width;
    if (Tracing()) {
        TraceLine("[trace] grid %u/%u\n", target_width, source_width);
    }
    return 0;
}

void Draw_SetMask(int bit0, int bit1) {
    if (set_mask != (bit0 != 0) || check_mask != (bit1 != 0)) {
        FlushBatch();
        set_mask = bit0 != 0;
        check_mask = bit1 != 0;
    }
}

void Draw_Reset(void) {
    FlushBatch();
    cur_tpage = 0;
    draw_offset = (Posi){0, 0};
    area_start = (Posi){0, 0};
    area_end = (Posi){VRAM_W - 1, VRAM_H - 1};
    set_mask = check_mask = false;
    clip_dirty = true;
}

void Draw_ResetBuffer(void) {}
static void FlushOnGpuThread(void* arg) {
    (void)arg;
    FlushBatch();
}

void Draw_FlushBuffer(void) {
    if (!Vita_GpuThreadCall(FlushOnGpuThread, NULL, 0, false)) {
        FlushBatch();
    }
}
int Draw_ExequeSync(void) { return 0; }

/* ===== presentation ===== */

bool InitPlatform(void) {
    if (is_platform_initialized) {
        return is_platform_init_successful;
    }
    is_platform_initialized = true; /* don't re-initialize on failures */
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        ERRORF("SDL_Init: %s", SDL_GetError());
        return false;
    }
    requested_window_size = (WndSize){SCREEN_W, SCREEN_H};
    sdl3_window = SDL_CreateWindow(window_title, SCREEN_W, SCREEN_H, 0);
    if (!sdl3_window) {
        ERRORF("SDL_CreateWindow: %s", SDL_GetError());
        return false;
    }
    wnd_size_in_pixels = (WndSize){SCREEN_W, SCREEN_H};
    if (!InitGxm()) {
        ERRORF("GXM renderer initialisation failed");
        return false;
    }
    Sdl3Common_TimingInit();
    is_platform_init_successful = true;
    return true;
}

static bool PlatformBackend_SetDriverVsync(bool enable) {
    vsync_wait = enable ? 1 : 0;
    return enable;
}

static QuadVertex* ReserveQuad(void) {
    /* presentation vertices come from the same per-frame region */
    if (vertex_cursor + 4 * sizeof(QuadVertex) > vertex_end) {
        FinishGpu();
        vertex_cursor = vertex_block[frame_parity].base;
    }
    QuadVertex* q = (QuadVertex*)vertex_cursor;
    vertex_cursor += 4 * sizeof(QuadVertex);
    return q;
}

static void DrawQuad(float x0, float y0, float x1, float y1, float u0, float v0, float u1,
                     float v1) {
    QuadVertex* q = ReserveQuad();
    q[0] = (QuadVertex){x0, y0, u0, v0};
    q[1] = (QuadVertex){x1, y0, u1, v0};
    q[2] = (QuadVertex){x0, y1, u0, v1};
    q[3] = (QuadVertex){x1, y1, u1, v1};
    sceGxmSetVertexStream(context, 0, q);
    sceGxmDraw(context, SCE_GXM_PRIMITIVE_TRIANGLE_STRIP, SCE_GXM_INDEX_FORMAT_U16, indices,
               4);
}

static void BeginNextFrame(void) {
    /* this frame's reads are now the previous frame's */
    memcpy(reads_prev, reads_now, sizeof(reads_now));
    memset(reads_now, 0, sizeof(reads_now));
    frame_parity ^= 1;
    if (frame_used[frame_parity]) {
        /* the regions we are about to overwrite were the frame before last's */
        sceGxmNotificationWait(&frame_notify[frame_parity]);
    }
    /* that frame's transfers ran before its display scene (transfer sync) */
    memset(vram_pending[frame_parity], 0, sizeof(vram_pending[frame_parity]));
    stage_cursor = stage_block[frame_parity].base;
    stage_end = stage_cursor + STAGE_REGION_BYTES;
    stage_texture_count = 0;
    ResetPalettes();
    vertex_cursor = vertex_block[frame_parity].base;
    vertex_end = vertex_cursor + VERTEX_REGION_BYTES;
    batch_start = (GxmVertex*)vertex_cursor;
    batch_count = 0;
}

/* autotrace: is the displayed buffer's left edge (first 4 internal pixels)
 * coloured on a row whose inner part is black? Then the band is there. */
/* autotrace 2 and 4: a letterbox band showing picture. Rows y0..y1 of the
 * displayed buffer whose first internal pixel is black (a band is there) but
 * that hold coloured pixels further along (text is grey or white); returns
 * the count of the worst row, sampled every 2 internal pixels */
static int BandLeak(int y0, int y1, int* worst_row) {
    const uint32_t* fb = fb_data;
    int worst = 0;
    *worst_row = -1;
    for (int row = y0; row <= y1; row += 2) {
        const uint32_t* line =
            fb + (size_t)row * scale * fb_stride + (size_t)display_area.x * scale;
        int colored = 0;
        for (int i = 0; i < 320 * (int)scale; i += 2) {
            uint32_t c = line[i];
            int r = (int)(c & 255), g = (int)((c >> 8) & 255), b = (int)((c >> 16) & 255);
            int mx = SDL_max(r, SDL_max(g, b)), mn = SDL_min(r, SDL_min(g, b));
            if (mx > 24 && mx - mn > 24) {
                colored++;
            }
        }
        if (colored > worst) {
            worst = colored;
            *worst_row = row;
        }
    }
    return worst;
}

/* a native row of the displayed buffer, one character per 4 internal pixels:
 * '.' black, 'w' grey or white, 'C' coloured (8 characters = a 32-pixel tile) */
static void RowMap(FILE* out, int row) {
    const uint32_t* fb = fb_data;
    const uint32_t* line = fb + (size_t)row * scale * fb_stride + (size_t)display_area.x * scale;
    char map[1024];
    int n = 0;
    for (int i = 0; i < 320 * (int)scale && n < (int)sizeof(map) - 1; i += 4) {
        uint32_t c = line[i];
        int r = (int)(c & 255), g = (int)((c >> 8) & 255), b = (int)((c >> 16) & 255);
        int mx = SDL_max(r, SDL_max(g, b)), mn = SDL_min(r, SDL_min(g, b));
        map[n++] = mx <= 24 ? '.' : mx - mn > 24 ? 'C' : 'w';
    }
    map[n] = 0;
    fprintf(out, "row %3d: %s\n", row, map);
}

/* a native rectangle of fb, every internal pixel, as a binary PPM */
static void DumpFbPpm(const char* path, int x, int y, int w, int h) {
    FILE* out = fopen(path, "wb");
    static uint8_t line[3 * VRAM_W * 4];
    const uint32_t* fb = fb_data;
    int iw = w * (int)scale, ih = h * (int)scale;
    if (!out) {
        return;
    }
    fprintf(out, "P6\n%d %d\n255\n", iw, ih);
    for (int r = 0; r < ih; ++r) {
        const uint32_t* row = fb + (size_t)(y * (int)scale + r) * fb_stride + (size_t)x * scale;
        for (int i = 0; i < iw; ++i) {
            line[i * 3] = (uint8_t)(row[i] & 255);
            line[i * 3 + 1] = (uint8_t)((row[i] >> 8) & 255);
            line[i * 3 + 2] = (uint8_t)((row[i] >> 16) & 255);
        }
        fwrite(line, 3, (size_t)iw, out);
    }
    fclose(out);
}

static void AutotraceCheck(void) {
    const uint32_t* fb = fb_data;
    FinishGpu();
    if (autotrace >= 2) {
        int brow, trow;
        int bottom = band_bottom_drawn ? BandLeak(186, 222, &brow) : 0;
        int top = band_top_drawn ? BandLeak(2, 21, &trow) : 0;
        if (!band_bottom_drawn) {
            brow = -1;
        }
        if (!band_top_drawn) {
            trow = -1;
        }
        leak_banded += band_bottom_drawn || band_top_drawn;
        band_bottom_drawn = band_top_drawn = false;
        leak_frames++;
        leak_bottom += bottom > 24;
        leak_top += top > 24;
        if (autotrace == 4) {
            if (leak_frames % 60 == 0) {
                printf("[leak] %u frames (%u with bands): bottom band %u, top band %u "
                       "(native %d)\n",
                       leak_frames, leak_banded, leak_bottom, leak_top, debug_native);
            }
            return;
        }
        if (bottom > 24 || top > 24) {
            FILE* out = fopen("ux0:data/mgs/autotrace.txt", "w");
            int row = bottom >= top ? brow : trow;
            printf("[autotrace] band leak: display %d, bottom %d (row %d), top %d (row %d)\n",
                   display_area.x, bottom, brow, top, trow);
            if (out) {
                fprintf(out, "band leak: display %d, bottom %d (row %d), top %d (row %d)\n",
                        display_area.x, bottom, brow, top, trow);
                for (int r = row - 8; r <= row + 8; r += 2) {
                    if (r >= 0 && r < 224) {
                        RowMap(out, r);
                    }
                }
                for (int i = 1; i <= TRACE_RING; ++i) {
                    int k = (trace_cur + i) % TRACE_RING;
                    fprintf(out, "==== interval %d\n", i - TRACE_RING);
                    fwrite(trace_buf[k], 1, trace_len[k], out);
                }
                fclose(out);
            }
            DumpFbPpm("ux0:data/mgs/leak-frame.ppm", display_area.x, 0, 320, 224);
            DumpFbPpm("ux0:data/mgs/leak-tex.ppm", 0, 256, 128, 256);
            printf("[autotrace] dumps written\n");
            autotrace = 0;
            return;
        }
        trace_cur = (trace_cur + 1) % TRACE_RING;
        trace_len[trace_cur] = 0;
        return;
    }
    for (int row = 190; row < 224; row += 6) {
        size_t base = (size_t)row * scale * fb_stride + (size_t)display_area.x * scale;
        uint32_t edge = fb[base + 2], inner = fb[base + 40 * scale];
        if ((inner & 0xFFFFFF) == 0 && (edge & 0xFFFFFF) != 0) {
            FILE* out = fopen("ux0:data/mgs/autotrace.txt", "w");
            printf("[autotrace] band: display %d, row %d, edge %08X inner %08X\n",
                   display_area.x, row, (unsigned)edge, (unsigned)inner);
            if (out) {
                fprintf(out, "band: display %d, row %d, edge %08X inner %08X\n",
                        display_area.x, row, (unsigned)edge, (unsigned)inner);
                for (int i = 1; i <= TRACE_RING; ++i) {
                    int k = (trace_cur + i) % TRACE_RING;
                    fprintf(out, "==== interval %d\n", i - TRACE_RING);
                    fwrite(trace_buf[k], 1, trace_len[k], out);
                }
                fclose(out);
            }
            autotrace = 0;
            return;
        }
    }
    trace_cur = (trace_cur + 1) % TRACE_RING;
    trace_len[trace_cur] = 0;
}

static void PlatformBackend_Present(void);

static void PresentOnGpuThread(void* arg) {
    (void)arg;
    PlatformBackend_Present();
}

static void PlatformBackend_Present(void) {
    uint64_t t0, t1;
    DisplayData data;
    if (Vita_GpuThreadPresent(PresentOnGpuThread)) {
        return; /* runs on the GPU thread, after this frame's drawing */
    }
    if (!context && !InitPlatform()) {
        return;
    }
    if (Sdl3Common_IsInBackground()) {
        finish_time = SDL_GetPerformanceCounter();
        return;
    }
    t0 = Vita_ProfileNow();
    EndScene();
    FlushMoves();
    present_end_us += Vita_ProfileNow() - t0;
    if (vita_gxm_gpu_timing) {
        sceGxmFinish(context);
        gpu_fb_us += Vita_ProfileNow() - t0;
    }
    vertex_cursor = (uint8_t*)(batch_start + batch_count);
    if (debug_syncprobe) {
        char post_map[256];
        int post;
        sceGxmFinish(context);
        sceGxmTransferFinish();
        post = ProbeBand(DrawBufferX(), post_map);
        probe_frames++;
        if (probe_band && post > 40) {
            probe_leaks++;
            if (probe_leaks <= 12) {
                printf("[syncprobe] frame %u, buffer %d, %u fb scenes: band leak after the frame %d,"
                       " at the starts of scenes 2..:", probe_frames, DrawBufferX(),
                       fb_scenes_this_frame, post);
                for (int i = 0; i < probe_n; ++i) {
                    printf(" %d", probe_count[i]);
                }
                printf("\n[syncprobe] end   %s\n", post_map);
                for (int i = 0; i < probe_n; ++i) {
                    printf("[syncprobe] s%d    %s\n", i + 2, probe_map[i]);
                }
            }
        }
        if (probe_frames % 120 == 0) {
            printf("[syncprobe] %u frames, %u with a band leak\n", probe_frames, probe_leaks);
        }
        probe_n = 0;
        probe_band = false;
    }
    if (tracefb_threshold && frame_fb_reads > (unsigned)tracefb_threshold) {
        printf("[gpu] tracefb: %u fb reads in a frame, tracing the next ones\n", frame_fb_reads);
        trace_frames = 4;
        tracefb_threshold = 0;
    }
    trim_mask_safe = !frame_fb_reads && !frame_mask_uses;
    trim_off_frames += !trim_mask_safe;
    frame_mask_uses = 0;
    frame_fb_reads = 0;
    if (ab_test && fb_scenes_this_frame) {
        ab_phase ^= 1; /* the next game frame draws with the other setting */
    }
    fb_scenes_this_frame = 0;

    /* The display scene also sets a dependency, which the next fb scene waits
     * for: otherwise the next frame's first scene could run while this
     * frame's last one is still storing its tiles. The GPU bins primitives
     * by bounding box, so geometry clipped exactly at the edge of the other
     * PS1 buffer (x 320, a 32-pixel tile boundary at 3x) still makes it load
     * and store that buffer's first tile column -- the stale copy written
     * back showed as a 32-pixel band at the left of the picture. */
    uint64_t tb = Vita_ProfileNow();
    sceGxmBeginScene(context,
                     (debug_deps ? SCE_GXM_SCENE_FRAGMENT_SET_DEPENDENCY |
                                       (dependency_pending ? SCE_GXM_SCENE_VERTEX_WAIT_FOR_DEPENDENCY : 0)
                                 : 0) |
                         (transfer_pending ? SCE_GXM_SCENE_FRAGMENT_TRANSFER_SYNC : 0),
                     display_target, NULL, NULL, display_sync[back_buffer],
                     &display_surface[back_buffer], NULL);
    present_begin_us += Vita_ProfileNow() - tb;
    dependency_pending = true;
    transfer_pending = false;
    sceGxmSetViewport(context, SCREEN_W * 0.5f, SCREEN_W * 0.5f, SCREEN_H * 0.5f,
                      SCREEN_H * 0.5f, 0.5f, 0.5f);
    SetFixedState();
    sceGxmSetVertexProgram(context, present_vp);
    PresentationShow(display_area.x, display_area.y, SDL_min(display_size.x, VRAM_W),
                     display_size.y);
    if (present_clear || !disp_on || debug_show_vram ||
        GetCurrentGameAspectRatio(display_size.x, display_size.y) !=
            (float)SCREEN_W / (float)SCREEN_H) {
        void* uniforms;
        static const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        sceGxmSetFragmentProgram(context, clear_fp);
        sceGxmReserveFragmentDefaultUniformBuffer(context, &uniforms);
        sceGxmSetUniformDataF(uniforms, u_clear_color, 0, 4, black);
        DrawQuad(-1.0f, -1.0f, 1.0f, 1.0f, 0, 0, 0, 0);
    }
    if (disp_on) {
        int w = SDL_min(display_size.x, VRAM_W);
        /* the rows the aspect counts: in the display aspect mode it comes from
         * the vertical display range (MGS: 224 lines), so only those are shown
         * -- with the 240 of display_size, the 4:3 picture (--resolution
         * 960x720) came out 7% too wide over a black band (2026-12-10) */
        int h = presentation_source_height ? (int)presentation_source_height
                : aspect_mode == PSYZ_ASPECT_DISPLAY && set_disp_vert > 0
                    ? SDL_min(set_disp_vert, display_size.y)
                    : display_size.y;
        float aspect = GetCurrentGameAspectRatio(display_size.x, display_size.y);
        float u0 = (float)display_area.x / VRAM_W, v0 = (float)display_area.y / VRAM_H;
        float u1 = (float)(display_area.x + w) / VRAM_W;
        float v1 = (float)(display_area.y + SDL_min(h, VRAM_H)) / VRAM_H;
        SDL_Rect fit;
        if (debug_show_vram) {
            u0 = v0 = 0.0f;
            u1 = v1 = 1.0f;
            aspect = (float)VRAM_W / (float)VRAM_H;
        }
        fit = FitGameToWindow(aspect, wnd_size_in_pixels);
        sceGxmSetFragmentProgram(context, present_fp);
        sceGxmSetFragmentTexture(context, present_unit, &fb_texture);
        DrawQuad(fit.x * (2.0f / SCREEN_W) - 1.0f, fit.y * (2.0f / SCREEN_H) - 1.0f,
                 (fit.x + fit.w) * (2.0f / SCREEN_W) - 1.0f,
                 (fit.y + fit.h) * (2.0f / SCREEN_H) - 1.0f, u0, v0, u1, v1);
    }
    if (overlay_frame_cb) {
        overlay_frame_cb();
    }
    frame_notify[frame_parity].value = ++frame_counter;
    {
        uint64_t te = Vita_ProfileNow();
        sceGxmEndScene(context, NULL, &frame_notify[frame_parity]);
        present_display_us += Vita_ProfileNow() - te;
    }
    frame_used[frame_parity] = true;
    if (vita_gxm_gpu_timing) {
        uint64_t t = Vita_ProfileNow();
        sceGxmFinish(context);
        gpu_display_us += Vita_ProfileNow() - t;
    }
    t1 = Vita_ProfileNow();
    Vita_ProfileAdd(VPROF_RENDER, t1 - t0);
    finish_time = SDL_GetPerformanceCounter();

    if (Tracing()) {
        TraceLine("[trace] ---- present: display %d,%d %dx%d on %d\n", display_area.x,
                  display_area.y, display_size.x, display_size.y, disp_on);
        if (trace_frames > 0) {
            trace_frames--;
        }
    }
    if (autotrace) {
        AutotraceCheck();
    }
    data.address = display_block[back_buffer].base;
    {
        uint64_t tq = Vita_ProfileNow(), tn;
        sceGxmDisplayQueueAddEntry(display_sync[front_buffer], display_sync[back_buffer], &data);
        front_buffer = back_buffer;
        back_buffer = (back_buffer + 1) % DISPLAY_BUFFERS;
        tn = Vita_ProfileNow();
        present_queue_us += tn - tq;
        BeginNextFrame();
        present_next_us += Vita_ProfileNow() - tn;
    }
    Vita_ProfileAdd(VPROF_PRESENT, Vita_ProfileNow() - t1);
    gpu_stats.last_submit_time_us =
        GetElapsedMicroseconds(finish_time, SDL_GetPerformanceCounter());
}

static void QuitPlatform(void) {
    Sdl3Common_Shutdown();
    if (context) {
        EndScene();
        sceGxmFinish(context);
        sceGxmDisplayQueueFinish();
    }
    if (sdl3_window) {
        SDL_DestroyWindow(sdl3_window);
        sdl3_window = NULL;
        is_window_visible = false;
    }
    SDL_Quit();
    is_platform_initialized = false;
    is_platform_init_successful = false;
}

void ResetPlatform(void) { QuitPlatform(); }

static void ApplyDisplayPendingChanges(void) {
    if (!sdl3_window && !InitPlatform()) {
        return;
    }
    if (!is_window_visible) {
        SDL_ShowWindow(sdl3_window);
        is_window_visible = true;
    }
    cur_disp_horiz = set_disp_horiz;
    cur_disp_vert = set_disp_vert;
}

/* ===== captures: native RGB888 from the resolved VRAM ===== */

static unsigned char* AllocRgb888Region(int x0, int y0, int w, int h) {
    unsigned char* pixels = malloc((size_t)w * h * 3);
    unsigned char* out = pixels;
    if (!pixels || !vram_cpu) {
        free(pixels);
        return NULL;
    }
    Resolve(SDL_max(x0, 0), SDL_max(y0, 0), SDL_min(x0 + w, VRAM_W) - 1,
            SDL_min(y0 + h, VRAM_H) - 1);
    PrepareCpuRead(SDL_max(x0, 0), SDL_max(y0, 0), SDL_min(x0 + w, VRAM_W) - 1,
                   SDL_min(y0 + h, VRAM_H) - 1);
    for (int y = 0; y < h; ++y) {
        const uint16_t* row = vram_cpu + ((y0 + y) & (VRAM_H - 1)) * VRAM_W;
        for (int x = 0; x < w; ++x) {
            uint16_t v = row[(x0 + x) & (VRAM_W - 1)];
            *out++ = color_5to8(v & 31);
            *out++ = color_5to8((v >> 5) & 31);
            *out++ = color_5to8((v >> 10) & 31);
        }
    }
    return pixels;
}

static void PresentationOnGpuThread(void* arg) {
    const unsigned* a = arg;
    PresentationRequest(a[0], a[1], a[2]);
}

/* applied to the pictures drawn after it (see PresentationShow) */
int Psyz_VideoSetPresentation(unsigned width, unsigned height, unsigned source_height) {
    bool reset = !width && !height && !source_height;
    if (!reset && (!width || !height || !source_height || width > 16384 || height > 16384 ||
                   source_height > 512)) {
        return -1;
    }
    if (Vita_GpuThreadForward()) {
        unsigned a[3] = {width, height, source_height};
        Vita_GpuThreadCall(PresentationOnGpuThread, a, sizeof(a), false);
        return 0;
    }
    PresentationRequest(width, height, source_height);
    return 0;
}

/* captures: on the GPU thread, the game thread waiting for the pixels */
typedef struct {
    int which;
    int* w;
    int* h;
    unsigned char* result;
} CaptureCall;
static unsigned char* CaptureNow(int which, int* w, int* h);

static void CaptureOnGpuThread(void* arg) {
    CaptureCall* c = *(CaptureCall**)arg;
    c->result = CaptureNow(c->which, c->w, c->h);
}

static unsigned char* Capture(int which, int* w, int* h) {
    CaptureCall c = {which, w, h, NULL};
    CaptureCall* p = &c;
    if (Vita_GpuThreadCall(CaptureOnGpuThread, &p, sizeof(p), true)) {
        return c.result;
    }
    return CaptureNow(which, w, h);
}

unsigned char* Psyz_VideoAllocCapturedFrame(int* w, int* h) { return Capture(0, w, h); }

unsigned char* Psyz_VideoAllocPresentedFrame(int* w, int* h) {
    if (!w || !h) {
        return NULL;
    }
    return Capture(0, w, h);
}

unsigned char* Psyz_VideoAllocVramDump(int* w, int* h) { return Capture(1, w, h); }

static unsigned char* CaptureNow(int which, int* w, int* h) {
    if (which == 1) {
        *w = VRAM_W;
        *h = VRAM_H;
        return AllocRgb888Region(0, 0, VRAM_W, VRAM_H);
    }
    *w = display_size.x;
    *h = display_size.y;
    return AllocRgb888Region(display_area.x, display_area.y, *w, *h);
}


/* ===== RE:INTEGRAL renderer options ===== */

/* --geometry-precision and --texture-correction (see geom_callback). The
 * depth buffer (--depth-buffer) is not supported: refused, as the contract
 * asks of backends without it. */
typedef struct {
    PsyzGeometryCallback callback;
    bool textures, precision;
    int* result;
} GeometryConfig;

static void ConfigureGeometry(void* arg) {
    const GeometryConfig* c = arg;
    /* the w programs once GXM runs (InitGxm loads them otherwise) */
    if (c->textures && context && !LoadWPrograms()) {
        *c->result = -1;
        return;
    }
    FlushBatch();
    geom_callback = c->callback;
    geom_textures = c->textures;
    geom_precision = c->precision;
    *c->result = 0;
}

int Psyz_GpuConfigureGeometry(PsyzGeometryCallback callback, int textures, int precision,
                              int depth) {
    int result = -1;
    GeometryConfig c = {callback, textures != 0, precision != 0, &result};
    if (depth || ((textures || precision) && !callback)) {
        return -1;
    }
    if (!textures && !precision) {
        c.callback = NULL;
    }
    if (!Vita_GpuThreadCall(ConfigureGeometry, &c, sizeof(c), true)) {
        ConfigureGeometry(&c);
    }
    if (result == 0) {
        /* the lookup at DrawOTag, on the game thread (vita_gpu_thread.c) */
        Vita_GpuThreadSetGeometry(c.callback);
        if (c.callback) {
            printf("[gpu] RE:INTEGRAL geometry:%s%s\n", c.precision ? " subpixel precision" : "",
                   c.textures ? " perspective-correct textures" : "");
        }
    }
    return result;
}

/* the depth lifetime of a frame: nothing without a depth buffer */
void Psyz_GpuResetGeometryDepth(void) {}

static void FrameTransformOnGpuThread(void* arg) {
    const unsigned* a = arg;
    Psyz_GpuSetFrameTransform(a[0], a[1], (int)a[2], (int)a[3]);
}

int Psyz_GpuSetFrameTransform(unsigned numerator, unsigned denominator, int centre_x,
                              int transform_clip) {
    float s;
    if (!numerator || !denominator || (transform_clip != 0 && transform_clip != 1)) {
        return -1;
    }
    s = (float)numerator / (float)denominator;
    if (s < 0.0625f || s > 16.0f) {
        return -1;
    }
    if (Vita_GpuThreadForward()) {
        unsigned a[4] = {numerator, denominator, (unsigned)centre_x, (unsigned)transform_clip};
        Vita_GpuThreadCall(FrameTransformOnGpuThread, a, sizeof(a), false);
        return 0;
    }
    FlushBatch();
    frame_scale_x = s;
    frame_centre_x = centre_x;
    frame_transform_clip = transform_clip != 0;
    clip_dirty = true;
    if (Tracing()) {
        TraceLine("[trace] transform %u/%u centre %d clip %d\n", numerator, denominator,
                  centre_x, transform_clip);
    }
    return 0;
}

/* RE:INTEGRAL's channel state (mgs_video.c): it changes nothing else in this
 * renderer, but the projected geometry follows it, in draw order (set by
 * the game thread at the frame's start and end, by its F3 command in the
 * table) */
static void ChannelStateOnGpuThread(void* arg) {
    const int* a = arg;
    if (a[0]) {
        geom_fb_sampling = a[1] != 0;
    } else {
        geom_screen_aligned = a[1] != 0;
    }
}

static int SetChannelState(int which, int value) {
    int a[2] = {which, value};
    if (value != 0 && value != 1) {
        return -1;
    }
    if (!geom_callback) {
        return 0; /* only the projected geometry reads it */
    }
    if (!Vita_GpuThreadCall(ChannelStateOnGpuThread, a, sizeof(a), false)) {
        ChannelStateOnGpuThread(a);
    }
    return 0;
}

int Psyz_GpuSetFramebufferSampling(int enabled) { return SetChannelState(1, enabled); }

int Psyz_GpuSetTextureAlignment(int screen_aligned) { return SetChannelState(0, screen_aligned); }

unsigned Psyz_VideoGetInternalResolution(void) {
    return context ? scale : requested_scale;
}

int Psyz_VideoSetInternalResolution(unsigned multiplier) {
    if (multiplier < 1 || multiplier > 4) {
        return -1;
    }
    if (vita_gxm_scale_override >= 1 && vita_gxm_scale_override <= 4) {
        /* --vita-scale N: the internal scale whatever the output size */
        multiplier = (unsigned)vita_gxm_scale_override;
    }
    if (!context) {
        requested_scale = multiplier;
        return 0;
    }
    return multiplier == scale ? 0 : -1;
}

/* ===== display control (GP1) ===== */

void Draw_DisplayEnable(unsigned int on) {
    disp_on = on;
    if (on) {
        ApplyDisplayPendingChanges();
    }
}

void Draw_DisplayArea(unsigned int x, unsigned int y) {
    display_area.x = (int)x;
    display_area.y = (int)y;
    ApplyDisplayPendingChanges();
}

void Draw_DisplayHorizontalRange(unsigned int start, unsigned int end) {
    static unsigned last_start, last_end;
    if (start != last_start || end != last_end) {
        printf("[gpu] horizontal display range %u..%u\n", start, end);
        last_start = start;
        last_end = end;
    }
    set_disp_horiz = (int)(end - start) / 10;
    ApplyDisplayPendingChanges();
}

void Draw_DisplayVerticalRange(unsigned int start, unsigned int end) {
    static unsigned last_start, last_end;
    if (start != last_start || end != last_end) {
        printf("[gpu] vertical display range %u..%u\n", start, end);
        last_start = start;
        last_end = end;
    }
    set_disp_vert = (int)(end - start);
    ApplyDisplayPendingChanges();
}

void Draw_SetDisplayMode(DisplayMode* mode) {
    if (mode->reversed) {
        WARNF("reverse mode not supported");
    }
    is_pal = mode->pal;
    if (mode->horizontal_resolution_368) {
        display_size.x = 368;
    } else {
        static const int widths[] = {256, 320, 512, 640};
        display_size.x = widths[mode->horizontal_resolution & 3];
    }
    display_size.y = mode->vertical_resolution ? 480 : 240;
    ApplyDisplayPendingChanges();
    double fps = mode->pal ? VSYNC_PAL : VSYNC_NTSC;
    if (fps != target_frame_rate) {
        UpdateTargetFramerate(fps);
    }
}

/* ===== diagnostics ===== */

/* what the GPU actually wrote: a few fb pixels (native coordinates) next to
 * their vram16 words, and one pixel of the last displayed buffer */
static void ProbeOnGpuThread(void* arg) { Vita_RenderDebugProbe(arg); }

void Vita_RenderDebugProbe(const char* tag) {
    if (Vita_GpuThreadCall(ProbeOnGpuThread, tag, (uint32_t)strlen(tag) + 1, true)) {
        return;
    }
    static const int points[][2] = {{4, 4},   {60, 50},  {100, 80}, {150, 100},
                                    {250, 160}, {640, 10}, {30, 220}};
    if (!context) {
        printf("[probe] %s: no GXM context\n", tag);
        return;
    }
    FinishGpu();
    sceGxmDisplayQueueFinish();
    for (unsigned i = 0; i < sizeof(points) / sizeof(points[0]); ++i) {
        int x = points[i][0], y = points[i][1];
        uint32_t c = ((const uint32_t*)fb_data)[(size_t)y * scale * fb_stride + (size_t)x * scale];
        printf("[probe] %s: (%d,%d) fb %08X vram16 %04X\n", tag, x, y, (unsigned)c,
               vram16[y * VRAM_W + x]);
    }
    {
        const uint32_t* shown = display_block[front_buffer].base;
        printf("[probe] %s: display[%u] centre %08X, (100,100) %08X, disp_on %d, "
               "display area %d,%d size %dx%d\n",
               tag, front_buffer, (unsigned)shown[272 * SCREEN_W + 480],
               (unsigned)shown[100 * SCREEN_W + 100], disp_on, display_area.x,
               display_area.y, display_size.x, display_size.y);
    }
}

/* debug commands (ux0:data/mgs/cmd.txt, polled by vita_profile.c, one per
 * line):
 *   vram         toggles the view of the whole emulated VRAM
 *   trace N      logs the GPU commands of the next N frames (default 1)
 *   autotrace 1  keeps the last three frames' commands in memory and writes
 *                them to ux0:data/mgs/autotrace.txt when the displayed
 *                buffer's left edge shows a band (edit AutotraceCheck)
 *   probe X Y N  internal-resolution pixels of native row Y, from column X
 *   dprobe Y     the last displayed screen buffer, row Y, first 48 columns
 *   gpumove 0|1, fbread 0|1   the GPU paths (VRAM moves, fb sampling)
 *   gputiming 0|1             full GPU sync and timing at every present
 *   xfertest     checks sceGxmTransferCopy beyond 16 MiB of fb
 *   spu N        profiling: skips parts of the SPU mixer (see psyz_spu.c)
 *   audiosync 0|1  the SPU's reverb and final mix on the mixer thread (0) or
 *                the game thread (1)
 *   loadtest X Y [V]  unit test of the tile reload at scene start, at native
 *                (X,Y): red written by the CPU, one green pixel drawn, the
 *                rest of its tile read back (red = reloaded, 0 = lost)
 *   breakevery N ends the fb scene every N primitive batches (0: off): every
 *                tile reload shows on screen
 *   warbreak 0|1|2  a draw over texels a primitive of the scene sampled from
 *                fb ends the scene: never, unless it samples fb itself
 *                (default), always (see fbread_x0) */
static void CommandOnGpuThread(void* arg) { Vita_RenderCommand(arg); }

void Vita_RenderCommand(const char* cmd) {
    if (Vita_GpuThreadCall(CommandOnGpuThread, cmd, (uint32_t)strlen(cmd) + 1, false)) {
        return;
    }
    if (strncmp(cmd, "vram", 4) == 0) {
        debug_show_vram = !debug_show_vram;
        printf("[gpu] VRAM view %s\n", debug_show_vram ? "on" : "off");
    } else if (strncmp(cmd, "tracefb", 7) == 0) {
        tracefb_threshold = atoi(cmd + 7);
        printf("[gpu] tracefb armed: %d fb reads\n", tracefb_threshold);
    } else if (strncmp(cmd, "mixprio", 7) == 0) {
        extern int Vita_AudioSetMixerPriority(int priority);
        int priority = atoi(cmd + 7);
        printf("[gpu] audio mixer priority %d: 0x%08X\n", priority,
               (unsigned)Vita_AudioSetMixerPriority(priority));
    } else if (strncmp(cmd, "profprims", 9) == 0) {
        prof_prims = atoi(cmd + 9);
        printf("[gpu] per-primitive timing %s\n", prof_prims ? "on" : "off");
    } else if (strncmp(cmd, "footprint", 9) == 0) {
        footprint_opaque = atoi(cmd + 9);
        printf("[gpu] texel footprints %s\n", footprint_opaque ? "on" : "off");
    } else if (strncmp(cmd, "fixedblend", 10) == 0) {
        FlushBatch();
        fixed_blend = atoi(cmd + 10);
        printf("[gpu] fixed-function blending %s\n", fixed_blend ? "on" : "off");
    } else if (strncmp(cmd, "ps1add", 6) == 0) {
        FlushBatch();
        ps1_add = atoi(cmd + 6);
        printf("[gpu] PS1 5-bit sums for B+F, B-F, B+F/4 %s\n", ps1_add ? "on" : "off");
    } else if (strncmp(cmd, "pblend", 6) == 0) {
        FlushBatch();
        pblend = atoi(cmd + 6);
        printf("[gpu] fixed-function blends of flat primitives through palettes %s\n",
               pblend ? "on" : "off");
    } else if (strncmp(cmd, "trim", 4) == 0) {
        FlushBatch();
        trim_fixed = atoi(cmd + 4);
        printf("[gpu] trimming the fixed-function blends %s\n", trim_fixed ? "on" : "off");
    } else if (strncmp(cmd, "trace", 5) == 0) {
        trace_frames = atoi(cmd + 5);
        if (trace_frames <= 0) {
            trace_frames = 1;
        }
        printf("[gpu] tracing %d frame(s)\n", trace_frames);
    } else if (strncmp(cmd, "probe", 5) == 0) {
        /* probe X Y N: fb pixels of native row Y, columns X..X+N-1 (all the
         * internal-resolution pixels of the first sub-row), after the GPU */
        int x = 0, y = 0, n = 8;
        sscanf(cmd + 5, "%d %d %d", &x, &y, &n);
        x = CLAMP(x, 0, VRAM_W - 1);
        y = CLAMP(y, 0, VRAM_H - 1);
        n = CLAMP(n, 1, VRAM_W - x);
        n = SDL_min(n, 32);
        FinishGpu();
        sceGxmDisplayQueueFinish();
        printf("[probe] fb row %d (native %d), from native x %d, display %d,%d:", y * (int)scale,
               y, x, display_area.x, display_area.y);
        for (int i = 0; i < n * (int)scale; ++i) {
            uint32_t c = ((const uint32_t*)fb_data)[(size_t)y * scale * fb_stride + (size_t)x * scale + i];
            printf(" %06X%s", (unsigned)(c & 0xFFFFFF), c >> 31 ? "m" : "");
        }
        printf("\n[probe] vram16:");
        for (int i = 0; i < n; ++i) {
            printf(" %04X", vram16[y * VRAM_W + x + i]);
        }
        printf("\n");
    } else if (strncmp(cmd, "xfertest", 8) == 0) {
        /* does sceGxmTransferCopy reach fb offsets beyond 16 MiB? copies a
         * 4x4 pattern from native (900,500) to (900,490), then reads the
         * destination and where a 16 MiB wrap-around would have put it */
        uint32_t* fb = fb_data;
        size_t src = (size_t)500 * scale * fb_stride + 900 * scale;
        size_t dst = (size_t)490 * scale * fb_stride + 900 * scale;
        size_t wrap = (dst * 4 - 16u * 1024 * 1024) / 4;
        int err;
        FinishGpu();
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) {
                fb[src + (size_t)r * fb_stride + c] = 0xFF000000u | (uint32_t)(0x112233 + r * 16 + c);
                fb[dst + (size_t)r * fb_stride + c] = 0;
                fb[wrap + (size_t)r * fb_stride + c] = 0;
            }
        }
        err = sceGxmTransferCopy(4, 4, 0, 0, SCE_GXM_TRANSFER_COLORKEY_NONE,
                                 SCE_GXM_TRANSFER_FORMAT_U8U8U8U8_ABGR, SCE_GXM_TRANSFER_LINEAR,
                                 fb_data, 900 * scale, 500 * scale, (int32_t)fb_stride * 4,
                                 SCE_GXM_TRANSFER_FORMAT_U8U8U8U8_ABGR, SCE_GXM_TRANSFER_LINEAR,
                                 fb_data, 900 * scale, 490 * scale, (int32_t)fb_stride * 4, NULL,
                                 0, NULL);
        sceGxmTransferFinish();
        printf("[xfertest] err 0x%08X, src offset %u MiB, dst offset %u MiB: dst %08X %08X, "
               "wrapped %08X %08X\n",
               (unsigned)err, (unsigned)(src * 4 >> 20), (unsigned)(dst * 4 >> 20),
               (unsigned)fb[dst], (unsigned)fb[dst + 3], (unsigned)fb[wrap],
               (unsigned)fb[wrap + 3]);
    } else if (strncmp(cmd, "autotrace", 9) == 0) {
        autotrace = atoi(cmd + 9);
        trace_cur = 0;
        memset(trace_len, 0, sizeof(trace_len));
        leak_frames = leak_bottom = leak_top = leak_banded = 0;
        band_bottom_drawn = band_top_drawn = false;
        printf("[gpu] autotrace %s\n", autotrace ? "armed" : "off");
    } else if (strncmp(cmd, "native", 6) == 0) {
        debug_native = atoi(cmd + 6);
        leak_frames = leak_bottom = leak_top = leak_banded = 0;
        printf("[gpu] native programs forced: %d\n", debug_native);
    } else if (strncmp(cmd, "gputiming", 9) == 0) {
        /* also a full CPU-side sync before each display scene */
        vita_gxm_gpu_timing = atoi(cmd + 9);
        printf("[gpu] GPU timing %s\n", vita_gxm_gpu_timing ? "on" : "off");
    } else if (strncmp(cmd, "opaquepal", 9) == 0) {
        opaque_palettes = atoi(cmd + 9);
        printf("[gpu] opaque palettes %s\n", opaque_palettes ? "on" : "off");
    } else if (strncmp(cmd, "nodiscard", 9) == 0) {
        debug_nodiscard = atoi(cmd + 9);
        printf("[gpu] no discard %s\n", debug_nodiscard ? "on" : "off");
    } else if (strncmp(cmd, "presentclear", 12) == 0) {
        present_clear = atoi(cmd + 12);
        printf("[gpu] present clear %s\n", present_clear ? "on" : "off");
    } else if (strncmp(cmd, "abtest", 6) == 0) {
        EndScene();
        ab_test = atoi(cmd + 6);
        ab_phase = 0;
        memset(gpu_scene_us, 0, sizeof(gpu_scene_us));
        memset(gpu_scene_n, 0, sizeof(gpu_scene_n));
        printf("[gpu] abtest %d\n", ab_test);
    } else if (strncmp(cmd, "fbwindow", 8) == 0) {
        EndScene();
        fb_windows = atoi(cmd + 8);
        printf("[gpu] fb scenes %s\n", fb_windows ? "through windows" : "on the whole surface");
    } else if (strncmp(cmd, "loadtest", 8) == 0) {
        /* unit test of the tile reload at scene start: red written by the
         * CPU into fb memory, then a scene draws one green native pixel in
         * the middle of it; after the GPU, the rest of that 32-pixel tile
         * should still be red (reloaded), black means the reload failed */
        static const TexMap flat = {false, 0.0f, 0.0f, 0.0f};
        DrawState s = {PROG_FLAT, VIEW_NONE, BLEND_NONE, 0, 0, NULL};
        int nx = 600, ny = 300; /* native, out of the picture ("loadtest X Y V") */
        int vp = 0; /* 1: a 2048x1024 viewport current when the scene begins */
        uint32_t* fb = fb_data;
        sscanf(cmd + 8, "%d %d %d", &nx, &ny, &vp);
        nx = CLAMP(nx, 24, VRAM_W - 24);
        ny = CLAMP(ny, 24, VRAM_H - 24);
        /* vp 2: the whole scene drawn through a 2x viewport (scale 1024):
         * the pixel lands at twice its native position */
        int k = vp == 2 ? 2 : (int)scale;
        FinishGpu();
        if (vp == 1) {
            sceGxmSetViewport(context, 1024.0f, 1024.0f, 512.0f, 512.0f, 0.5f, 0.5f);
        }
        for (int y = (ny - 20) * k; y < (ny + 20) * k; ++y) {
            for (int x = (nx - 20) * k; x < (nx + 20) * k; ++x) {
                fb[(size_t)y * fb_stride + x] = 0xFF0000FFu; /* opaque red */
            }
        }
        UseState(&s);
        NeedRect((float)nx, (float)ny, (float)(nx + 1), (float)(ny + 1));
        if (vp == 2) {
            BeginFbScene();
            sceGxmSetViewport(context, 1024.0f, 1024.0f, 512.0f, 512.0f, 0.5f, 0.5f);
        }
        EmitFastRect((float)nx, (float)ny, (float)(nx + 1), (float)(ny + 1), 0, 0, 0, 0, 0, 255, 0,
                     &flat, false);
        FinishGpu();
        {
            int cx = nx * k, cy = ny * k;
            int tx = cx & ~31, ty = cy & ~31;
            printf("[gpu] loadtest %ux: drawn pixel %08X, same tile corners %08X %08X %08X %08X, "
                   "other tile %08X\n",
                   scale, (unsigned)fb[(size_t)cy * fb_stride + cx],
                   (unsigned)fb[(size_t)(ty + 1) * fb_stride + tx + 1],
                   (unsigned)fb[(size_t)(ty + 1) * fb_stride + tx + 30],
                   (unsigned)fb[(size_t)(ty + 30) * fb_stride + tx + 1],
                   (unsigned)fb[(size_t)(ty + 30) * fb_stride + tx + 30],
                   (unsigned)fb[(size_t)(ty + 40) * fb_stride + tx + 40]);
        }
    } else if (strncmp(cmd, "breakevery", 10) == 0) {
        debug_break_every = atoi(cmd + 10);
        debug_break_count = 0;
        printf("[gpu] scene break every %d primitive(s)\n", debug_break_every);
    } else if (strncmp(cmd, "deps", 4) == 0) {
        debug_deps = atoi(cmd + 4);
        printf("[gpu] scene dependencies %s\n", debug_deps ? "on" : "off");
    } else if (strncmp(cmd, "defermove", 9) == 0) {
        FlushMoves();
        defer_moves = atoi(cmd + 9);
        leak_frames = leak_bottom = leak_top = leak_banded = 0;
        probe_frames = probe_leaks = 0;
        printf("[gpu] deferred moves %s\n", defer_moves ? "on" : "off");
    } else if (strncmp(cmd, "syncprobe", 9) == 0) {
        debug_syncprobe = atoi(cmd + 9);
        probe_frames = probe_leaks = 0;
        probe_n = 0;
        printf("[gpu] syncprobe %d\n", debug_syncprobe);
    } else if (strncmp(cmd, "xfersync", 8) == 0) {
        debug_xfersync = atoi(cmd + 8);
        leak_frames = leak_bottom = leak_top = leak_banded = 0;
        printf("[gpu] xfersync %d\n", debug_xfersync);
    } else if (strncmp(cmd, "gpumove", 7) == 0) {
        gpu_moves_on = atoi(cmd + 7);
        leak_frames = leak_bottom = leak_top = leak_banded = 0;
        printf("[gpu] GPU moves %s\n", gpu_moves_on ? "on" : "off");
    } else if (strncmp(cmd, "fbread", 6) == 0) {
        fb_reads_on = atoi(cmd + 6);
        printf("[gpu] fb reads %s\n", fb_reads_on ? "on" : "off");
    } else if (strncmp(cmd, "warbreak", 8) == 0) {
        war_mode = atoi(cmd + 8);
        printf("[gpu] draws over texels sampled from fb end the scene: %s\n",
               war_mode == 0 ? "never" : war_mode == 1 ? "unless they sample fb too" : "always");
    } else if (strncmp(cmd, "warnear", 7) == 0) {
        war_near = atoi(cmd + 7);
        printf("[gpu] fb reads of polygons within their footprint %s\n",
               war_near ? "not recorded" : "recorded");
    } else if (strncmp(cmd, "outside", 7) == 0) {
        skip_outside = atoi(cmd + 7);
        printf("[gpu] polygons wholly outside the drawing area %s\n",
               skip_outside ? "dropped first" : "prepared as before");
    } else if (strncmp(cmd, "fbself", 6) == 0) {
        FlushBatch();
        fb_self = atoi(cmd + 6);
        printf("[gpu] polygons sampling their own pixels: %s\n",
               !programs[PROG_TEX_FBSELF].fp ? "program unavailable"
               : fb_self                      ? "read from the tile"
                                              : "sampled from fb");
    } else if (strncmp(cmd, "geometry", 8) == 0) {
        /* A/B tests of RE:INTEGRAL's projected geometry (bits: see geom_debug) */
        extern volatile int vita_geometry_lookups, vita_geometry_profile;
        extern volatile int vita_geometry_keep_culled;
        extern int vita_geometry_thin_faces;
        FlushBatch();
        geom_debug = atoi(cmd + 8);
        vita_geometry_lookups = !(geom_debug & 4);
        vita_geometry_profile = (geom_debug & 8) != 0;
        vita_geometry_thin_faces = geom_debug & 16    ? 3
                                   : geom_debug & 128 ? 2
                                   : geom_debug & 64  ? 1
                                                      : 0;
        vita_geometry_keep_culled = !(geom_debug & 32);
        printf("[gpu] projected geometry: precision %s, texture correction %s\n",
               geom_precision && (geom_debug & 1) ? "on" : "off", UseWPrograms() ? "on" : "off");
    } else if (strncmp(cmd, "fbpoly", 6) == 0) {
        fb_polygon_feedback = atoi(cmd + 6);
        printf("[gpu] polygons sampling fb end the scene for %s\n",
               fb_polygon_feedback ? "other primitives only" : "any overlap");
    } else if (strncmp(cmd, "dprobe", 6) == 0) {
        /* dprobe Y: the last displayed buffer, screen row Y, columns 0..47 */
        int y = 0;
        const uint32_t* shown;
        sscanf(cmd + 6, "%d", &y);
        y = CLAMP(y, 0, SCREEN_H - 1);
        FinishGpu();
        sceGxmDisplayQueueFinish();
        shown = display_block[front_buffer].base;
        printf("[dprobe] display %u row %d:", front_buffer, y);
        for (int i = 0; i < 48; i += 2) {
            printf(" %06X", (unsigned)(shown[y * SCREEN_W + i] & 0xFFFFFF));
        }
        printf("\n");
    } else if (strncmp(cmd, "spu", 3) == 0) {
        extern int Psyz_SpuDebugSkip;
        Psyz_SpuDebugSkip = atoi(cmd + 3);
        printf("[gpu] SPU parts skipped: %d\n", Psyz_SpuDebugSkip);
    } else if (strncmp(cmd, "audiosync", 9) == 0) {
        extern volatile int vita_audio_sync_request;
        vita_audio_sync_request = atoi(cmd + 9);
        printf("[gpu] SPU back stage on the %s thread\n",
               vita_audio_sync_request ? "game" : "mixer");
    } else {
        printf("[gpu] unknown command: %s\n", cmd);
    }
}

/* ===== statistics ===== */

static void StatsOnGpuThread(void* arg) { Vita_RenderStatsReport(*(unsigned*)arg); }

void Vita_RenderStatsReport(unsigned frames) {
    if (Vita_GpuThreadCall(StatsOnGpuThread, &frames, sizeof(frames), false)) {
        return;
    }
    if (!frames) {
        frames = 1;
    }
    printf("[gpu] per frame: %u prims (%u textured, %u slow, %u clipped, %u feedback,"
           " %u fb reads), %u draws, %u scenes (%u breaks), %u palettes, %u GPU moves, load %u px,"
           " store %u px, move %u px, clear %u px; totals: %u finishes, %u resolves"
           " (%u tiles)\n",
           stats.prims / frames, stats.textured / frames, stats.slow / frames,
           stats.clipped / frames, stats.feedback / frames, stats.fb_reads / frames,
           stats.draws / frames, stats.scenes / frames, stats.breaks / frames,
           stats.palettes / frames, stats.gpu_moves / frames, stats.load_px / frames,
           stats.store_px / frames,
           stats.move_px / frames, stats.clear_px / frames, stats.finishes,
           stats.resolves, stats.resolved_tiles);
    printf("[gpu] scene extent: %u of %u fb scenes within 640x256, widest to x %d, lowest to y %d;"
           " %u window breaks; %.2f breaks per frame for draws over texels sampled from fb"
           " (%u reads per frame within their footprint not recorded); %u polygons per frame"
           " with their own pixels as texels (%u others of a 15-bit page sampling the drawing"
           " area), %u wholly outside the drawing area\n",
           extent_inside, extent_scenes, extent_xmax, extent_ymax, stats.window_breaks,
           (double)stats.war_breaks / frames, stats.fb_reads_near / frames,
           stats.fb_self / frames, stats.fb_self_missed / frames, stats.outside / frames);
    if (stats.staged || stats.uploads) {
        printf("[gpu] staged CPU writes: %u (%u px), transfers into vram16 %u, scenes ended "
               "for draws sampling them %u\n",
               stats.staged, stats.staged_px, stats.uploads, stats.upload_breaks);
    }
    if (finish_causes[0].who) {
        printf("[gpu] full GPU waits:");
        for (unsigned i = 0; i < sizeof(finish_causes) / sizeof(finish_causes[0]) &&
                             finish_causes[i].who; ++i) {
            printf(" %s %u (%.1f ms);", finish_causes[i].who, finish_causes[i].n,
                   finish_causes[i].us / 1000.0);
        }
        printf("\n");
        memset(finish_causes, 0, sizeof(finish_causes));
    }
    printf("[gpu] texel footprints: %u opaque primitives per frame; fixed-function blending: "
           "%u semi-transparent ones (%u through palettes of their own, %u palettes made)\n",
           stats.footprint_opaque / frames, stats.fixed_blend / frames, stats_pblend / frames,
           stats_blend_palettes / frames);
    stats_pblend = stats_blend_palettes = 0;
    {
        static const char* const kinds[SEMI_KINDS] = {"fixed", "palette with opaque texels",
                                                      "15-bit", "fb", "mask test", "untextured",
                                                      "slow path"};
        printf("[gpu] semi-transparent per frame (primitives, thousands of PS1 pixels):");
        for (int k = 0; k < SEMI_KINDS; ++k) {
            printf(" %s %u %.1f;", kinds[k], semi_count[k] / frames,
                   semi_area[k] / 1000.0 / frames);
            semi_count[k] = 0;
            semi_area[k] = 0;
        }
        printf("\n");
    }
    printf("[gpu] fixed-function blends trimmed per frame: %u not drawn (%.1f thousand PS1 "
           "pixels), %u cut (%.1f thousand saved); %u texel rectangles scanned, %u frames "
           "without trimming (mask bits used)\n",
           trim_skipped / frames, trim_skipped_px / 1000.0 / frames, trim_cut / frames,
           trim_saved_px / 1000.0 / frames, trim_scans, trim_off_frames);
    trim_skipped = trim_cut = trim_scans = trim_off_frames = 0;
    trim_skipped_px = trim_saved_px = 0;
    if (geom_callback) {
        extern uint64_t Vita_GpuThreadTakeGeometryTime(void);
        printf("[gpu] projected geometry: %u of %u polygons per frame (precision %s, mean "
               "vertex shift %.3f px; textures %s); lookups at DrawOTag %.2f ms per frame\n",
               stats.projected / frames, stats.polygons / frames,
               geom_precision && (geom_debug & 1) ? "on" : "off",
               stats.precise_vertices ? stats.precise_shift / stats.precise_vertices : 0.0,
               UseWPrograms() ? "corrected" : "affine",
               Vita_GpuThreadTakeGeometryTime() / 1000.0 / frames);
    }
    extent_scenes = extent_inside = 0;
    extent_xmax = extent_ymax = -1;
    {
        uint64_t thread[3]; /* zeros without the GPU thread */
        Vita_GpuThreadTakeTimes(thread);
        printf("[gpu] render thread per frame: idle %.2f, drawing %.2f, present %.2f ms (fb scene end "
               "%.2f, display begin %.2f, display end %.2f, queue %.2f, next frame %.2f)\n",
               thread[0] / 1000.0 / frames, thread[2] / 1000.0 / frames, thread[1] / 1000.0 / frames,
               present_end_us / 1000.0 / frames, present_begin_us / 1000.0 / frames,
               present_display_us / 1000.0 / frames, present_queue_us / 1000.0 / frames,
               present_next_us / 1000.0 / frames);
        present_end_us = present_begin_us = present_display_us = present_queue_us =
            present_next_us = 0;
    }
    if (vita_gxm_gpu_timing) {
        printf("[gpu] GPU time per frame: fb scenes %.2f ms, display scene %.2f ms\n",
               gpu_fb_us / 1000.0 / frames, gpu_display_us / 1000.0 / frames);
        gpu_fb_us = gpu_display_us = 0;
        if (vita_gxm_gpu_timing == 2) {
            for (int h = 0; h < (ab_test ? 2 : 1); ++h) {
                const uint64_t* us = gpu_scene_us[h];
                const unsigned* n = gpu_scene_n[h];
                printf("[gpu] GPU time per scene%s: 1st %.2f ms (%u), 2nd %.2f ms (%u), later %.2f ms (%u)\n",
                       h ? " B" : "", n[0] ? us[0] / 1000.0 / n[0] : 0.0, n[0],
                       n[1] ? us[1] / 1000.0 / n[1] : 0.0, n[1], n[2] ? us[2] / 1000.0 / n[2] : 0.0,
                       n[2]);
            }
            memset(gpu_scene_us, 0, sizeof(gpu_scene_us));
            memset(gpu_scene_n, 0, sizeof(gpu_scene_n));
        }
    }
    memset(&stats, 0, sizeof(stats));
}
