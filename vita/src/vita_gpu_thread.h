/* GPU thread of the Vita port: see vita_gpu_thread.c. */
#ifndef VITA_GPU_THREAD_H
#define VITA_GPU_THREAD_H

#include <stdbool.h>
#include <stdint.h>
#include <psyz/gpu.h>

/* installs the hooks into PSY-Z's GPU queue; the thread starts on first use,
 * from the game thread, after the renderer's initialisation */
void Vita_GpuThreadInstall(void);

/* true when the caller is on the game thread and the GPU thread owns the
 * renderer: the caller forwards instead of running (starts the thread) */
bool Vita_GpuThreadForward(void);

/* runs fn(copy of the size bytes at arg) on the GPU thread after everything
 * queued before; wait: return only once it ran (arg may then point to the
 * caller's outputs). false: not forwarded, the caller runs it itself. */
bool Vita_GpuThreadCall(void (*fn)(void* arg), const void* arg, uint32_t size, bool wait);

/* VSync(0): queues the presentation fn and lets the game run at most one
 * frame ahead of the GPU thread. false: the caller presents itself. */
bool Vita_GpuThreadPresent(void (*fn)(void* arg));

/* waits until everything queued has run (no-op without the thread) */
void Vita_GpuThreadDrain(void);

/* on the GPU thread: its time since the last call, in microseconds: waiting
 * for records, presenting, the rest */
void Vita_GpuThreadTakeTimes(uint64_t out[3]);

/* RE:INTEGRAL's projected-geometry lookup (NULL: off), called on the game
 * thread when DrawOTag copies a table; the renderer then gets each polygon
 * packet's vertices through Vita_RenderPacketGeometry */
void Vita_GpuThreadSetGeometry(PsyzGeometryCallback callback);

/* true on the GPU thread once it runs */
bool Vita_GpuThreadOnRenderThread(void);

/* "vramcopy N" (debug command): 0 StoreImage and DrawSync(0) wait for the
 * GPU thread, 1 the game thread's copy of the VRAM answers StoreImage (the
 * default), 3 and each answer is checked against the renderer's */
extern volatile int vita_vram_copy;

/* on the game thread: what the copy of the VRAM answered since the last
 * call, printed when anything was asked */
void Vita_GpuThreadCopyReport(void);

#endif
