/* PSY-Z renderer backend for the PS Vita, first stage.
 *
 * The PS1 GPU is drawn by PSY-Z's own software rasterizer (sdl3_software.c)
 * into an emulated 1024x512 VRAM, exactly as on a PS1; this file presents the
 * display area through SDL3's GXM 2D renderer, scaled to the 960x544 screen
 * at the aspect the game asks for. It exists to validate the whole game on
 * the console; the hardware GXM renderer (higher internal resolution, 16:9)
 * replaces it later behind the same Draw_* contract.
 *
 * Built like the other SDL3 backends of PSY-Z: it includes sdl3_common.h,
 * which owns the window, the pads, the frame pacing and the aspect maths,
 * and implements the three hooks that header expects. */

#include <psyz.h>
#include <psyz/log.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>
/* PsyZ's shared backend header: its helpers this backend does not use */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "sdl3_common.h"
#pragma GCC diagnostic pop
#include "rasterizer.h"
#include "vita_profile.h"

#define SCREEN_W 960
#define SCREEN_H 544

typedef struct {
    int x, y;
} Posi;

static SDL_Renderer* renderer;
static SDL_Texture* screen; /* streaming copy of the display area */
static Uint32* rgba_of_bgr555; /* 32768-entry colour table */

static Posi display_area = {0, 0};
static Posi display_size = {256, 240};

/* ===== transfer and feedback statistics, to size the GXM scene strategy =====
 * A tile-based GPU must end its scene whenever the CPU touches VRAM or a
 * primitive samples pixels drawn in the same scene: these counters say how
 * often the game does either. */
static struct {
    unsigned prims, textured, feedback;
    unsigned load, load_px, store, store_px, move, move_px, clear, clear_px;
} stats;
static Posi area_start, area_end = {VRAM_W - 1, VRAM_H - 1};
static u16 stats_tpage;

static int RectsHit(int ax, int ay, int aw, int ah, int bx0, int by0, int bx1,
                    int by1) {
    return ax <= bx1 && bx0 < ax + aw && ay <= by1 && by0 < ay + ah;
}

/* textured primitive whose texture page lies in the current drawing area */
static void CountPrimitive(const u_long* words, int len) {
    int code = (int)(words[0] >> 24);
    int textured = (code & 0x04) != 0;
    u16 tpage = stats_tpage;
    int width;
    stats.prims++;
    if (!textured || (code & 0xE0) == 0x40) {
        return; /* untextured, or a line */
    }
    stats.textured++;
    if (!(code & 0x40)) { /* polygon: the page rides on vertex 1's UV word */
        int at = 1 + 2 + ((code & 0x10) ? 1 : 0) + 1;
        if (at >= len) {
            return;
        }
        tpage = (u16)(words[at] >> 16);
    }
    width = ((tpage >> 7) & 3) == 0 ? 64 : ((tpage >> 7) & 3) == 1 ? 128 : 256;
    if (RectsHit((tpage & 15) * 64, ((tpage >> 4) & 1) * 256, width, 256,
                 area_start.x, area_start.y, area_end.x, area_end.y)) {
        stats.feedback++;
    }
}

void Vita_RenderStatsReport(unsigned frames) {
    if (!frames) {
        frames = 1;
    }
    printf("[gpu] per frame: %u prims (%u textured, %u read the drawing area),"
           " load %u (%u px), store %u (%u px), move %u (%u px), clear %u"
           " (%u px)\n",
           stats.prims / frames, stats.textured / frames,
           stats.feedback / frames, stats.load / frames, stats.load_px / frames,
           stats.store / frames, stats.store_px / frames, stats.move / frames,
           stats.move_px / frames, stats.clear / frames, stats.clear_px / frames);
    memset(&stats, 0, sizeof(stats));
}

/* ===== presentation ===== */

static bool BuildColourTable(void) {
    rgba_of_bgr555 = malloc(32768 * sizeof(*rgba_of_bgr555));
    if (!rgba_of_bgr555) {
        return false;
    }
    for (unsigned v = 0; v < 32768; ++v) {
        unsigned r = color_5to8(v & 31);
        unsigned g = color_5to8((v >> 5) & 31);
        unsigned b = color_5to8((v >> 10) & 31);
        /* SDL_PIXELFORMAT_ABGR8888: R in the low byte */
        rgba_of_bgr555[v] = 0xFF000000u | (b << 16) | (g << 8) | r;
    }
    return true;
}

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
    renderer = SDL_CreateRenderer(sdl3_window, NULL);
    if (!renderer) {
        ERRORF("SDL_CreateRenderer: %s", SDL_GetError());
        return false;
    }
    INFOF("SDL renderer %s", SDL_GetRendererName(renderer));
    screen = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888,
                               SDL_TEXTUREACCESS_STREAMING, VRAM_W, VRAM_H);
    if (!screen || !BuildColourTable()) {
        ERRORF("cannot create the screen texture: %s", SDL_GetError());
        return false;
    }
    /* 320x240 lands on 725x544: a filtered scale reads better than
     * uneven nearest-neighbour columns */
    SDL_SetTextureScaleMode(screen, SDL_SCALEMODE_LINEAR);
    SDL_GetWindowSizeInPixels(
        sdl3_window, &wnd_size_in_pixels.w, &wnd_size_in_pixels.h);
    if (wnd_size_in_pixels.w <= 0 || wnd_size_in_pixels.h <= 0) {
        wnd_size_in_pixels = (WndSize){SCREEN_W, SCREEN_H};
    }
    Sdl3Common_TimingInit();
    is_platform_init_successful = true;
    return true;
}

static bool PlatformBackend_SetDriverVsync(bool enable) {
    if (!renderer) {
        return false;
    }
    return SDL_SetRenderVSync(renderer, enable ? 1 : 0) && enable;
}

/* Copy w x h pixels of the display area into the texture, following the PS1
 * VRAM's wrap-around on both axes. */
static void UploadDisplay(int x0, int y0, int w, int h) {
    const u16* vram = SoftwareRasterizer_GetVram();
    void* pixels;
    int pitch;
    SDL_Rect rect = {0, 0, w, h};
    if (!SDL_LockTexture(screen, &rect, &pixels, &pitch)) {
        WARNF("SDL_LockTexture: %s", SDL_GetError());
        return;
    }
    for (int y = 0; y < h; ++y) {
        const u16* src = vram + ((y0 + y) & (VRAM_H - 1)) * VRAM_W;
        Uint32* dst = (Uint32*)((Uint8*)pixels + (size_t)y * pitch);
        int x = x0 & (VRAM_W - 1);
        for (int i = 0; i < w; ++i) {
            dst[i] = rgba_of_bgr555[src[x] & 0x7FFF];
            x = (x + 1) & (VRAM_W - 1);
        }
    }
    SDL_UnlockTexture(screen);
}

static void PlatformBackend_Present(void) {
    if (!renderer && !InitPlatform()) {
        return;
    }
    if (Sdl3Common_IsInBackground()) {
        finish_time = SDL_GetPerformanceCounter();
        return;
    }
    uint64_t t0 = Vita_ProfileNow(), t1;
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);
    if (disp_on) {
        int w = SDL_min(display_size.x, VRAM_W);
        int h = presentation_source_height ? (int)presentation_source_height
                                           : display_size.y;
        h = SDL_min(h, VRAM_H);
        float aspect = GetCurrentGameAspectRatio(display_size.x, display_size.y);
        uint64_t u0 = Vita_ProfileNow();
        if (debug_show_vram) {
            w = VRAM_W;
            h = VRAM_H;
            aspect = (float)VRAM_W / (float)VRAM_H;
            UploadDisplay(0, 0, w, h);
        } else {
            UploadDisplay(display_area.x, display_area.y, w, h);
        }
        Vita_ProfileAdd(VPROF_UPLOAD, Vita_ProfileNow() - u0);
        SDL_Rect fit = FitGameToWindow(aspect, wnd_size_in_pixels);
        SDL_FRect src = {0.0f, 0.0f, (float)w, (float)h};
        SDL_FRect dst = {(float)fit.x, (float)fit.y, (float)fit.w, (float)fit.h};
        SDL_RenderTexture(renderer, screen, &src, &dst);
    }
    if (overlay_frame_cb) {
        overlay_frame_cb();
    }
    finish_time = SDL_GetPerformanceCounter();
    t1 = Vita_ProfileNow();
    Vita_ProfileAdd(VPROF_RENDER, t1 - t0);
    SDL_RenderPresent(renderer);
    Vita_ProfileAdd(VPROF_PRESENT, Vita_ProfileNow() - t1);
    gpu_stats.last_submit_time_us =
        GetElapsedMicroseconds(finish_time, SDL_GetPerformanceCounter());
}

static void QuitPlatform(void) {
    Sdl3Common_Shutdown();
    if (overlay_destroy_cb) {
        overlay_destroy_cb();
    }
    if (screen) {
        SDL_DestroyTexture(screen);
        screen = NULL;
    }
    if (renderer) {
        SDL_DestroyRenderer(renderer);
        renderer = NULL;
    }
    if (sdl3_window) {
        SDL_DestroyWindow(sdl3_window);
        sdl3_window = NULL;
        is_window_visible = false;
    }
    free(rgba_of_bgr555);
    rgba_of_bgr555 = NULL;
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

/* ===== captures: RGB888 copies of the emulated VRAM ===== */

static unsigned char* AllocRgb888Region(int x0, int y0, int w, int h) {
    const u16* vram = SoftwareRasterizer_GetVram();
    unsigned char* pixels = malloc((size_t)w * h * 3);
    unsigned char* out = pixels;
    if (!pixels) {
        return NULL;
    }
    for (int y = 0; y < h; ++y) {
        const u16* row = vram + ((y0 + y) & (VRAM_H - 1)) * VRAM_W;
        for (int x = 0; x < w; ++x) {
            u16 v = row[(x0 + x) & (VRAM_W - 1)];
            *out++ = color_5to8(v & 31);
            *out++ = color_5to8((v >> 5) & 31);
            *out++ = color_5to8((v >> 10) & 31);
        }
    }
    return pixels;
}

unsigned char* Psyz_VideoAllocCapturedFrame(int* w, int* h) {
    *w = display_size.x;
    *h = display_size.y;
    return AllocRgb888Region(display_area.x, display_area.y, *w, *h);
}

/* The software stage presents the native frame; that is what a capture of
 * the presented output means here. */
unsigned char* Psyz_VideoAllocPresentedFrame(int* w, int* h) {
    if (!w || !h) {
        return NULL;
    }
    return Psyz_VideoAllocCapturedFrame(w, h);
}

unsigned char* Psyz_VideoAllocVramDump(int* w, int* h) {
    *w = VRAM_W;
    *h = VRAM_H;
    return AllocRgb888Region(0, 0, VRAM_W, VRAM_H);
}

/* ===== RE:INTEGRAL renderer options: native rendering only ===== */

int Psyz_GpuConfigureGeometry(PsyzGeometryCallback callback, int textures,
                              int precision, int depth) {
    return callback || textures || precision || depth ? -1 : 0;
}

void Psyz_GpuResetGeometryDepth(void) {}

int Psyz_GpuSetFrameTransform(unsigned numerator, unsigned denominator,
                              int centre_x, int transform_clip) {
    (void)centre_x;
    if (!numerator || !denominator ||
        (transform_clip != 0 && transform_clip != 1)) {
        return -1;
    }
    return numerator == denominator ? 0 : -1;
}

/* the software rasterizer always samples the native VRAM, which is what
 * both switches restore */
int Psyz_GpuSetFramebufferSampling(int enabled) {
    return enabled == 0 || enabled == 1 ? 0 : -1;
}

int Psyz_GpuSetTextureAlignment(int screen_aligned) {
    return screen_aligned == 0 || screen_aligned == 1 ? 0 : -1;
}

unsigned Psyz_VideoGetInternalResolution(void) { return 1; }

int Psyz_VideoSetInternalResolution(unsigned multiplier) {
    return multiplier == 1 ? 0 : -1;
}

/* ===== display control (GP1) ===== */

void Draw_Reset(void) { software_rasterizer.reset(); }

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
    set_disp_horiz = (int)(end - start) / 10;
    ApplyDisplayPendingChanges();
}

void Draw_DisplayVerticalRange(unsigned int start, unsigned int end) {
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

    double new_target_fps = mode->pal ? VSYNC_PAL : VSYNC_NTSC;
    if (new_target_fps != target_frame_rate) {
        UpdateTargetFramerate(new_target_fps);
    }
}

/* ===== drawing (GP0): straight to the software rasterizer ===== */

void Draw_SetTexpageMode(ParamDrawTexpageMode* p) {
    stats_tpage = *(u16*)p & 0x1FF;
    software_rasterizer.texpage_mode(p);
}

void Draw_SetTextureWindow(unsigned int mask_x, unsigned int mask_y,
                           unsigned int off_x, unsigned int off_y) {
    software_rasterizer.texture_window(mask_x, mask_y, off_x, off_y);
}

int Draw_SetHorizontalGrid(unsigned int source_width, unsigned int target_width) {
    if (source_width == 0 || target_width == 0) {
        return -1;
    }
    return software_rasterizer.horizontal_grid(source_width, target_width);
}

void Draw_SetAreaStart(int x, int y) {
    area_start = (Posi){x, y};
    software_rasterizer.area_start(x, y);
}
void Draw_SetAreaEnd(int x, int y) {
    area_end = (Posi){x, y};
    software_rasterizer.area_end(x, y);
}
void Draw_SetOffset(int x, int y) { software_rasterizer.offset(x, y); }
void Draw_SetMask(int bit0, int bit1) { software_rasterizer.mask(bit0, bit1); }

void Draw_ClearImage(PS1_RECT* rect, u_char r, u_char g, u_char b) {
    stats.clear++;
    stats.clear_px += (unsigned)(rect->w * rect->h);
    software_rasterizer.clear_image(rect, r, g, b);
}

void Draw_LoadImage(PS1_RECT* rect, u_long* p) {
    stats.load++;
    stats.load_px += (unsigned)(rect->w * rect->h);
    software_rasterizer.load_image(rect, p);
}

void Draw_StoreImage(PS1_RECT* rect, u_long* p) {
    stats.store++;
    stats.store_px += (unsigned)(rect->w * rect->h);
    software_rasterizer.store_image(rect, p);
}

void Draw_MoveImage(PS1_RECT* rect, unsigned int x, unsigned int y) {
    stats.move++;
    stats.move_px += (unsigned)(rect->w * rect->h);
    software_rasterizer.move_image(rect, x, y);
}

void Draw_ResetBuffer(void) { software_rasterizer.reset_buffer(); }
void Draw_FlushBuffer(void) { software_rasterizer.flush_buffer(); }

int Draw_PushPrim(u_long* packets, int max_len) {
    CountPrimitive(packets, max_len);
    return software_rasterizer.push_prim(packets, max_len);
}

int Draw_ExequeSync(void) { return software_rasterizer.exeque_sync(); }
