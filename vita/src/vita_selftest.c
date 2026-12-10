/* --vita-selftest: exercises the port layer without the game's discs.
 *
 * Runs on the host fiber like the game would, through the same PSY-Q calls
 * the game makes: the software rasterizer (flat, gouraud, textured and
 * semi-transparent primitives, VRAM uploads), the GXM presentation, the frame
 * pacing, the pads (SDL gamepad + rear touch for L2/R2) and the audio device.
 * Draws a moving scene with one lamp per pad button for 20 seconds (or until
 * START + SELECT), and logs frame timings once per second. */

#include <psyz.h>
#include <libapi.h>
#include <libetc.h>
#include <libgpu.h>
#include <stdio.h>
#include <string.h>
#include "vita_port.h"
#include "vita_profile.h"

/* Fill-rate steps: N semi-transparent 40x240 quads (9600 pixels each) per
 * frame, 240 frames per step, to measure the rasterizer's cost per pixel. */
static const int load_steps[] = {0, 4, 16};
#define STEP_FRAMES 240
#define FRAMES (STEP_FRAMES * (int)(sizeof(load_steps) / sizeof(load_steps[0])))

static u_short texture[64 * 64];

static void MakeTexture(void) {
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 64; ++x) {
            int check = ((x >> 3) ^ (y >> 3)) & 1;
            u_short r = check ? 31 : (u_short)(x >> 1);
            u_short g = (u_short)(y >> 1);
            u_short b = check ? 8 : 24;
            texture[y * 64 + x] = (u_short)(r | (g << 5) | (b << 10));
        }
    }
}

int Vita_SelfTest(void) {
    DISPENV disp;
    DRAWENV draw;
    RECT tex_rect = {640, 0, 64, 64};
    PsyzVideoStats stats;
    unsigned prev_pad = 0;
    double draw_us = 0, frame_us = 0;
    int samples = 0;

    printf("[selftest] start\n");
    ResetCallback();
    ResetGraph(0);
    SetDefDispEnv(&disp, 0, 0, 320, 240);
    SetDefDrawEnv(&draw, 0, 0, 320, 240);
    draw.isbg = 1;
    setRGB0(&draw, 16, 24, 48);
    PutDispEnv(&disp);
    PutDrawEnv(&draw);
    SetDispMask(1);
    PadInit(0);
    printf("[selftest] audio init: %s\n", Psyz_AudioInit() == 0 ? "ok" : "FAILED");

    MakeTexture();
    {
        /* GXM diagnostics: the copy of this upload writes raw fetched fields */
        extern int vita_gxm_debug_mode __attribute__((weak));
        if (&vita_gxm_debug_mode) {
            vita_gxm_debug_mode = 0; /* 1: raw fetched fields */
        }
        LoadImage(&tex_rect, (u_long*)texture);
        DrawSync(0);
        if (&vita_gxm_debug_mode) {
            DrawSync(0);
        }
    }

    for (int frame = 0; frame < FRAMES; ++frame) {
        unsigned pad = PadRead(0);
        int x = 20 + (frame * 2) % 220;
        int load = load_steps[frame / STEP_FRAMES];

        PutDrawEnv(&draw); /* clears to the background colour */

        /* fill-rate load: overlapping semi-transparent quads */
        for (int i = 0; i < load; ++i) {
            POLY_F4 quad;
            int qx = (i * 37 + frame) % 280;
            setPolyF4(&quad);
            setSemiTrans(&quad, 1);
            setRGB0(&quad, 4, 2, 6);
            setXY4(&quad, qx, 0, qx + 40, 0, qx, 240, qx + 40, 240);
            DrawPrim(&quad);
        }

        /* gouraud quad */
        {
            POLY_G4 quad;
            setPolyG4(&quad);
            setRGB0(&quad, 255, 0, 0);
            setRGB1(&quad, 0, 255, 0);
            setRGB2(&quad, 0, 0, 255);
            setRGB3(&quad, 255, 255, 0);
            setXY4(&quad, x, 40, x + 80, 40, x, 120, x + 80, 120);
            DrawPrim(&quad);
        }

        /* textured quad, 15-bit direct texture at (640,0) */
        {
            POLY_FT4 quad;
            setPolyFT4(&quad);
            setRGB0(&quad, 128, 128, 128);
            setXY4(&quad, 220 - x / 2, 130, 284 - x / 2, 130, 220 - x / 2, 194,
                   284 - x / 2, 194);
            setUV4(&quad, 0, 0, 63, 0, 0, 63, 63, 63);
            quad.tpage = getTPage(2, 0, 640, 0);
            DrawPrim(&quad);
        }

        /* one lamp per pad button (bits 0..15) */
        for (int bit = 0; bit < 16; ++bit) {
            TILE lamp;
            int on = (pad >> bit) & 1;
            setTile(&lamp);
            setRGB0(&lamp, on ? 255 : 40, on ? 220 : 40, on ? 0 : 40);
            setXY0(&lamp, 16 + bit * 18, 214);
            setWH(&lamp, 14, 14);
            DrawPrim(&lamp);
        }

        DrawSync(0);
        VSync(0);
        if ((frame == 30 || frame == 300) && Vita_RenderDebugProbe) {
            Vita_RenderDebugProbe(frame == 30 ? "frame 30" : "frame 300");
        }

        if (pad != prev_pad) {
            printf("[selftest] frame %d pad %04x\n", frame, pad & 0xFFFF);
            prev_pad = pad;
        }
        if (Psyz_VideoStats(&stats) == 0) {
            draw_us += stats.last_draw_time_us;
            frame_us += stats.last_frame_time_us;
            ++samples;
        }
        if (frame % 60 == 59 && samples) {
            char tag[48];
            printf("[selftest] frame %d, %d quads (%d px): draw %.2f ms, "
                   "frame %.2f ms (%s)\n",
                   frame + 1, load, load * 9600, draw_us / samples / 1000.0,
                   frame_us / samples / 1000.0,
                   stats.using_driver_vsync ? "driver vsync" : "limiter");
            snprintf(tag, sizeof(tag), "%d quads", load);
            Vita_ProfileReport(tag);
            draw_us = frame_us = 0;
            samples = 0;
        }
        if ((pad & PADstart) && (pad & PADselect)) {
            printf("[selftest] stopped by START+SELECT at frame %d\n", frame);
            break;
        }
    }
    printf("[selftest] done\n");
    return 0;
}
