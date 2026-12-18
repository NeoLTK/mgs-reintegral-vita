/* Per-frame time accounting for the Vita port: a few coarse slots, summed in
 * microseconds and printed as per-frame averages. Cheap enough to stay on;
 * printed only with --vita-profile (vita_profile). */
#ifndef VITA_PROFILE_H
#define VITA_PROFILE_H

#include <stdint.h>

enum {
    VPROF_GAME,    /* game or self-test work between two VSync calls */
    VPROF_UPLOAD,  /* display area -> streaming texture (lock, convert) */
    VPROF_RENDER,  /* SDL clear + textured quad */
    VPROF_PRESENT, /* SDL_RenderPresent (GXM end scene, flip queue) */
    VPROF_AUDIO,   /* SPU emulation: Psyz_SpuPullSamplesServiced */
    VPROF_VSYNC,   /* the whole libetc VSync(0) */
    VPROF_IO,      /* fread/fseek on the game thread (disc image, files) */
    VPROF_DEBUG,   /* this port's own reports and debug command polling */
    /* inside VSync(0) (psyz libetc.c), all part of VPROF_VSYNC: */
    VPROF_PUMP,    /* Psyz_AudioPump: SPU mixing to keep the queue full */
    VPROF_VIDEO,   /* Psyz_VideoVSync: present, events, frame pacing */
    VPROF_CDVBL,   /* Psyz_CdVBlank: CD and XA sector delivery */
    VPROF_KERNEL,  /* Psyz_KernelVBlank: interrupt handlers, threads run */
    /* inside the game's time (VPROF_GAME), spent in the renderer: */
    VPROF_PRIMS,   /* Draw_PushPrim: primitive emission */
    VPROF_XFER,    /* Draw_LoadImage/StoreImage/MoveImage/ClearImage */
    VPROF_GPUWAIT, /* sceGxmFinish: the CPU waiting for the GPU */
    /* inside VPROF_AUDIO: */
    VPROF_SERVICE, /* the game tasks the SPU loop runs (timer interrupts) */
    VPROF_KPOLL,   /* Psyz_KernelPoll called from the SPU loop */
    /* on the mixer thread (second core): */
    VPROF_MIX,     /* the SPU's back stage: reverb and final mix */
    VPROF_COUNT
};

/* --vita-profile: in log.txt, a report each second (these averages, the
 * hitches, the sound, the renderer's and the VRAM copies' counters) and the
 * debug commands of cmd.txt. Without it the log keeps the game's own lines
 * and the port's events: about 150 KB an hour of play instead of 8 MB. */
extern int vita_profile;
uint64_t Vita_ProfileNow(void);
void Vita_ProfileAdd(int slot, uint64_t microseconds);
/* prints the averages over the frames since the last report, then resets */
void Vita_ProfileReport(const char* tag);

/* the renderer's own per-frame counters (vita_render_*.c) */
void Vita_RenderStatsReport(unsigned frames);

/* GXM renderer only: logs what the GPU wrote (weak: absent from sw builds) */
void Vita_RenderDebugProbe(const char* tag) __attribute__((weak));

/* GXM renderer only: a debug command, one line of ux0:data/mgs/cmd.txt */
void Vita_RenderCommand(const char* cmd) __attribute__((weak));

#endif
