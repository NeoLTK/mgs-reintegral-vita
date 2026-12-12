/* PSY-Z host audio for the PS Vita (replaces psyz's sdl3_audio.c).
 *
 * The SPU's front stage (volume sweeps, voices, envelopes, interrupts) still
 * runs on the game thread, as RE:INTEGRAL requires (PSYZ_POLL_IRQ_ONLY: SPU
 * interrupts are serviced between samples on the thread that owns the game).
 * MGS's sound driver is clocked by those interrupts: voice 23 loops over
 * blank data and the interrupt address alternates between its two halves,
 * one tick every 448 samples (sd_main.c, sd_str.c). Mixed ahead on another
 * thread, the ticks would be serviced late, and lost while the interrupt
 * stays latched: the music would drag. The back stage (reverb and final mix,
 * a third of the cost) depends on nothing the game reads, so a mixer thread
 * on the second core runs it (--vita-audio-sync keeps it here).
 *
 * The finished samples go into a lock-free ring buffer. A high-priority
 * thread on the second core feeds the ring to sceAudioOut at the SPU's own
 * 44100 Hz (a BGM port accepts it), so nothing is converted or resampled.
 * With SDL's audio stream, the game thread lost about 11 ms per frame on top
 * of the mixing itself: the stream converts and resamples under a lock its
 * device thread shares with the producer.
 *
 * Same behaviour as sdl3_audio.c otherwise: in the normal mode the game
 * thread tops the queue up to BUFFER_FRAMES at every VSync; with the
 * deterministic clock (--fast-loading, input movies) it produces exactly the
 * samples the emulated frame is due, both stages at once (the mixer thread
 * is drained first, so the ring keeps a single producer). */

#include <psp2/audioout.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psyz.h>
#include <psyz/audio.h>
#include <psyz/log.h>
#include <stdbool.h>
#include <string.h>
#include "vita_profile.h"

int Psyz_ClockDeterministic(void);
int Psyz_ClockFrameActive(void);
unsigned Psyz_ClockAudioFramesDue(void);
void Psyz_SpuInit(void);
void Psyz_SpuPullSamplesServiced(short* out, int num_frames, void (*service)(void));

#define N_CHANNELS 2
#define SAMPLE_RATE 44100
/* queue level the game thread keeps: 81 ms. At scene changes MGS runs 55 to
 * 70 ms of game logic without a VSync, so without a pump (77 ms at most
 * between two pumps in the demo, 2026-12-10); with 46 ms the sound broke
 * off about 20 times in 6 minutes. The cost: 35 ms more latency. */
#define BUFFER_FRAMES 3584
/* the level kept, at most BUFFER_FRAMES: --vita-audio-short (options menu)
 * keeps 2048 frames (46 ms), more reactive but with breaks at scene changes */
int vita_audio_queue_frames = BUFFER_FRAMES;
#define PRIME_FRAMES 1024  /* queued before output (re)starts after a gap */
#define RING_FRAMES 16384  /* power of two */
#define GRAIN 256          /* frames per sceAudioOutOutput, multiple of 64 */
#define FRONT_FRAMES 4096  /* power of two, above BUFFER_FRAMES */
#define MIX_CHUNK 256      /* frames the mixer thread finishes at a time */

/* the queue level the pumps keep (vita_audio_queue_frames, bounded) */
static int QueueTarget(void) {
    int target = vita_audio_queue_frames;
    return target < GRAIN * 4 ? GRAIN * 4 : target > BUFFER_FRAMES ? BUFFER_FRAMES : target;
}

/* finished samples: written by the mixer thread (by the game thread with
 * --vita-audio-sync or the deterministic clock), read by the output thread */
static short ring[RING_FRAMES * N_CHANNELS];
static volatile unsigned ring_head; /* frames written */
static volatile unsigned ring_tail; /* frames read */

/* front-stage frames, from the game thread to the mixer thread */
static PsyzSpuFrame fronts[FRONT_FRAMES];
static volatile unsigned front_head; /* frames written, by the game thread */
static volatile unsigned front_tail; /* frames finished, by the mixer thread */

int vita_audio_threaded = 1; /* 0: --vita-audio-sync */
static bool threaded;        /* the mixer thread runs */
static int mixer_priority = 191; /* "mixprio N" changes it */
extern int vita_core3;           /* vita_main.c: the system's core when allowed */
/* debug command "audiosync 1": both stages on the game thread for a while */
volatile int vita_audio_sync_request;
static SceUID mixer = -1, mixer_sema = -1;
static volatile bool mixer_busy;

static int port = -1;
static SceUID thread = -1;
static volatile bool stop_requested, paused, priming = true;
static bool suppressed, loading, pumping, queued_once, is_audio_init;
static void (*service_tasks)(void);

static SceKernelLwMutexWork lock;
static volatile SceUID lock_owner = -1;
static int lock_depth;

static PsyzAudioStats stats;
static volatile unsigned starvation_events, starved_frames;
static uint64_t last_refill_us;

static unsigned Queued(void) { return ring_head - ring_tail; }

static unsigned FrontQueued(void) { return front_head - front_tail; }

/* what the game thread has produced and the output has not played yet */
static unsigned Pending(void) { return Queued() + FrontQueued(); }

static void Push(const short* data, unsigned frames) {
    unsigned room = RING_FRAMES - Queued(), at, first;
    if (frames > room) {
        frames = room; /* the output thread stalled: the excess is lost */
    }
    at = ring_head % RING_FRAMES;
    first = RING_FRAMES - at < frames ? RING_FRAMES - at : frames;
    memcpy(&ring[at * N_CHANNELS], data, first * N_CHANNELS * sizeof(short));
    memcpy(ring, data + first * N_CHANNELS, (frames - first) * N_CHANNELS * sizeof(short));
    __sync_synchronize(); /* the samples before the index that publishes them */
    ring_head += frames;
}

static unsigned Pop(short* out, unsigned frames) {
    unsigned queued = Queued(), at, first;
    if (frames > queued) {
        frames = queued;
    }
    __sync_synchronize();
    at = ring_tail % RING_FRAMES;
    first = RING_FRAMES - at < frames ? RING_FRAMES - at : frames;
    memcpy(out, &ring[at * N_CHANNELS], first * N_CHANNELS * sizeof(short));
    memcpy(out + first * N_CHANNELS, ring, (frames - first) * N_CHANNELS * sizeof(short));
    __sync_synchronize();
    ring_tail += frames;
    return frames;
}

static int OutputThread(SceSize args, void* argp) {
    static short buffers[2][GRAIN * N_CHANNELS] __attribute__((aligned(64)));
    int current = 0;
    (void)args;
    (void)argp;
    while (!stop_requested) {
        short* out = buffers[current];
        unsigned got = 0;
        if (priming && Queued() >= PRIME_FRAMES) {
            priming = false;
        }
        if (!paused && !priming) {
            got = Pop(out, GRAIN);
            if (got < GRAIN) {
                /* underrun: play what there is, then wait for a cushion */
                starvation_events++;
                starved_frames += GRAIN - got;
                priming = true;
            }
        }
        memset(out + got * N_CHANNELS, 0, (GRAIN - got) * N_CHANNELS * sizeof(short));
        sceAudioOutOutput(port, out); /* blocks while the previous one plays */
        current ^= 1;
    }
    sceAudioOutOutput(port, NULL); /* lets the last buffer finish */
    return 0;
}

/* the SPU's back stage: woken after each batch of front-stage frames */
static int MixerThread(SceSize args, void* argp) {
    static short buffer[MIX_CHUNK * N_CHANNELS] __attribute__((aligned(64)));
    (void)args;
    (void)argp;
    while (!stop_requested) {
        unsigned queued;
        SceUInt timeout = 20000;
        sceKernelWaitSema(mixer_sema, 1, &timeout);
        mixer_busy = true;
        __sync_synchronize();
        while ((queued = FrontQueued()) != 0 && !stop_requested) {
            unsigned at = front_tail % FRONT_FRAMES;
            unsigned frames = queued < MIX_CHUNK ? queued : MIX_CHUNK;
            uint64_t t0;
            if (frames > FRONT_FRAMES - at) {
                frames = FRONT_FRAMES - at;
            }
            __sync_synchronize(); /* the frames the index published */
            t0 = Vita_ProfileNow();
            Psyz_SpuMixFrames(&fronts[at], buffer, (int)frames);
            Vita_ProfileAdd(VPROF_MIX, Vita_ProfileNow() - t0);
            Push(buffer, frames);
            __sync_synchronize();
            front_tail += frames; /* counted as pending until pushed */
        }
        __sync_synchronize();
        mixer_busy = false;
    }
    return 0;
}

/* before the game thread pushes finished samples itself: the mixer thread
 * finishes what it has (the ring keeps one producer at a time) */
static void DrainMixer(void) {
    while (threaded && (FrontQueued() != 0 || mixer_busy)) {
        sceKernelDelayThread(200);
    }
    __sync_synchronize();
}

static void StopMixer(void) {
    if (mixer >= 0) {
        sceKernelSignalSema(mixer_sema, 1);
        sceKernelWaitThreadEnd(mixer, NULL, NULL);
        sceKernelDeleteThread(mixer);
        mixer = -1;
    }
    if (mixer_sema >= 0) {
        sceKernelDeleteSema(mixer_sema);
        mixer_sema = -1;
    }
    threaded = false;
}

static void StartMixer(void) {
    int started;
    mixer_sema = sceKernelCreateSema("psyz_audio_mix", 0, 0, 64, NULL);
    if (mixer_sema < 0) {
        ERRORF("audio mixer semaphore: 0x%08X", (unsigned)mixer_sema);
        return;
    }
    /* the second core, at the lowest priority: it only needs that core's idle
     * time (46 ms of sound queued), so it cannot hold up another thread there
     * (no effect on the frame rate could be measured either way at 96 or 191:
     * 2026-12-10, runs a1 and m1, within their noise) */
    mixer = sceKernelCreateThread("psyz_audio_mix", MixerThread, mixer_priority, 0x4000, 0,
                                  SCE_KERNEL_CPU_MASK_USER_1, NULL);
    if (mixer >= 0 && vita_core3) {
        /* the system's core instead, with CapUnlocker (vita_main.c) */
        int moved = sceKernelChangeThreadCpuAffinityMask(mixer, SCE_KERNEL_CPU_MASK_SYSTEM);
        printf("[audio] mixer on the system's core (core 3): %s\n",
               moved >= 0 ? "yes" : "refused, stays on the second core");
    }
    started = mixer >= 0 ? sceKernelStartThread(mixer, 0, NULL) : mixer;
    if (started < 0) {
        ERRORF("audio mixer thread: 0x%08X", (unsigned)started);
        if (mixer >= 0) {
            sceKernelDeleteThread(mixer);
            mixer = -1;
        }
        sceKernelDeleteSema(mixer_sema);
        mixer_sema = -1;
        return;
    }
    threaded = true;
}

int Psyz_AudioInit(void) {
    int volume[2] = {SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB};
    if (is_audio_init) {
        return 0;
    }
    Psyz_SpuInit();
    port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, GRAIN, SAMPLE_RATE,
                               SCE_AUDIO_OUT_MODE_STEREO);
    if (port < 0) {
        ERRORF("sceAudioOutOpenPort(BGM, %d Hz): 0x%08X", SAMPLE_RATE, (unsigned)port);
        return -1;
    }
    sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, volume);
    sceKernelCreateLwMutex(&lock, "psyz_audio", 0, 0, NULL);
    ring_head = ring_tail = 0;
    front_head = front_tail = 0;
    stop_requested = false;
    paused = false;
    priming = true;
    /* high priority on the second core: it only copies and waits */
    thread = sceKernelCreateThread("psyz_audio_out", OutputThread, 64, 0x4000, 0,
                                   SCE_KERNEL_CPU_MASK_USER_1, NULL);
    if (thread < 0) {
        ERRORF("audio output thread: 0x%08X", (unsigned)thread);
        sceAudioOutReleasePort(port);
        port = -1;
        return -1;
    }
    sceKernelStartThread(thread, 0, NULL);
    if (vita_audio_threaded) {
        StartMixer();
    }
    is_audio_init = true;
    INFOF("audio: sceAudioOut BGM port, %d Hz, %d-frame grain, %d-frame queue, %s",
          SAMPLE_RATE, GRAIN, QueueTarget(),
          threaded ? "reverb and final mix on the mixer thread" : "mixed on the game thread");
    return 0;
}

void Psyz_AudioDestroy(void) {
    if (!is_audio_init) {
        return;
    }
    stop_requested = true;
    StopMixer();
    sceKernelWaitThreadEnd(thread, NULL, NULL);
    sceKernelDeleteThread(thread);
    sceAudioOutReleasePort(port);
    sceKernelDeleteLwMutex(&lock);
    thread = -1;
    port = -1;
    is_audio_init = false;
    service_tasks = NULL;
    pumping = queued_once = false;
    paused = suppressed = loading = false;
    memset(&stats, 0, sizeof(stats));
    starvation_events = starved_frames = 0;
    last_refill_us = 0;
}

/* recursive: psyz takes it again from inside the mixer (CD audio) */
void Psyz_AudioLock(void) {
    SceUID self;
    if (!is_audio_init) {
        return;
    }
    self = sceKernelGetThreadId();
    if (lock_owner == self) {
        lock_depth++;
        return;
    }
    sceKernelLockLwMutex(&lock, 1, NULL);
    lock_owner = self;
    lock_depth = 1;
}

void Psyz_AudioUnlock(void) {
    if (!is_audio_init || lock_depth <= 0) {
        return;
    }
    if (--lock_depth == 0) {
        lock_owner = -1;
        sceKernelUnlockLwMutex(&lock, 1);
    }
}

void Psyz_AudioSetServiceCallback(void (*service)(void)) { service_tasks = service; }

void Psyz_AudioSetLoading(int value) { loading = value != 0; }

/* the game tasks run from the SPU loop, timed apart from the mixing */
static void TimedService(void) {
    uint64_t t0 = Vita_ProfileNow();
    service_tasks();
    Vita_ProfileAdd(VPROF_SERVICE, Vita_ProfileNow() - t0);
}

/* both stages here, into finished samples */
static void Mix(short* buffer, int frames) {
    Psyz_AudioLock();
    Psyz_SpuPullSamplesServiced(buffer, frames, service_tasks ? TimedService : NULL);
    Psyz_AudioUnlock();
}

/* the front stage here, the back stage on the mixer thread */
static void MixFront(unsigned frames) {
    unsigned at = front_head % FRONT_FRAMES;
    unsigned first = FRONT_FRAMES - at < frames ? FRONT_FRAMES - at : frames;
    void (*service)(void) = service_tasks ? TimedService : NULL;
    Psyz_AudioLock();
    Psyz_SpuPullFramesServiced(&fronts[at], (int)first, service);
    if (frames > first) {
        Psyz_SpuPullFramesServiced(fronts, (int)(frames - first), service);
    }
    Psyz_AudioUnlock();
    __sync_synchronize(); /* the frames before the index that publishes them */
    front_head += frames;
    sceKernelSignalSema(mixer_sema, 1);
}

static void ObserveRefill(unsigned queued) {
    uint64_t now = sceKernelGetProcessTimeWide();
    double gap_us = last_refill_us ? (double)(now - last_refill_us) : 0.0;
    if (gap_us > stats.max_refill_gap_us) {
        stats.max_refill_gap_us = gap_us;
    }
    last_refill_us = now;
    if (!queued && queued_once) {
        ++stats.empty_refills;
    }
    queued_once = true;
}

static bool Silent(const short* buffer, int frames) {
    for (int i = 0; i < frames * N_CHANNELS; ++i) {
        if (buffer[i]) {
            return false;
        }
    }
    return true;
}

/* deterministic clock: exactly the samples of the emulated frame */
static void PumpTimeline(void) {
    short buffer[BUFFER_FRAMES * N_CHANNELS];
    unsigned due = Psyz_ClockAudioFramesDue();
    DrainMixer();
    while (due) {
        unsigned frames = due > BUFFER_FRAMES ? BUFFER_FRAMES : due;
        Mix(buffer, (int)frames);
        if (!paused && !suppressed && !(loading && Silent(buffer, (int)frames))) {
            /* accelerated loading: keep the queue bounded, not growing */
            while (loading && Queued() > BUFFER_FRAMES && !paused) {
                sceKernelDelayThread(1000);
            }
            if (Queued() > BUFFER_FRAMES * 3) {
                ++stats.backlog_clears; /* far ahead of the output: drop */
            } else {
                ObserveRefill(Queued());
                Push(buffer, frames);
            }
        }
        due = Psyz_ClockAudioFramesDue();
    }
}

void Psyz_AudioPump(void) {
    short buffer[BUFFER_FRAMES * N_CHANNELS];
    unsigned queued;
    int frames;
    if (Psyz_ClockDeterministic()) {
        if (!pumping) {
            pumping = true;
            PumpTimeline();
            pumping = false;
        }
        return;
    }
    if (!is_audio_init || pumping || paused) {
        return;
    }
    queued = Pending();
    frames = QueueTarget() - (int)queued;
    if (frames <= 0) {
        return;
    }
    ObserveRefill(queued);
    pumping = true;
    if (threaded && !vita_audio_sync_request) {
        MixFront((unsigned)frames);
    } else {
        DrainMixer();
        Mix(buffer, frames);
        Push(buffer, (unsigned)frames);
    }
    pumping = false;
}

/* presentation blocked outside a frame: keep servicing the SPU */
void Psyz_AudioPumpWait(void) {
    short buffer[BUFFER_FRAMES * N_CHANNELS];
    int frames;
    if (!is_audio_init || pumping || paused || suppressed || Psyz_ClockFrameActive()) {
        return;
    }
    frames = QueueTarget() - (int)Pending();
    if (frames <= 0) {
        return;
    }
    pumping = true;
    if (threaded && !vita_audio_sync_request && !Psyz_ClockDeterministic()) {
        MixFront((unsigned)frames);
    } else {
        DrainMixer();
        Mix(buffer, frames);
        Push(buffer, (unsigned)frames);
    }
    stats.wait_frames += (unsigned)frames;
    pumping = false;
}

void Psyz_AudioPause(void) {
    paused = true;
    priming = true;
}

void Psyz_AudioUnpause(void) { paused = false; }

/* debug command "mixprio N" (vita_render_gxm.c) */
int Vita_AudioSetMixerPriority(int priority) {
    mixer_priority = priority;
    return mixer >= 0 ? sceKernelChangeThreadPriority(mixer, priority) : -1;
}

int Psyz_AudioSetOutputSuppressed(int value) {
    if (!Psyz_ClockDeterministic()) {
        return -1;
    }
    suppressed = value != 0;
    priming = true;
    queued_once = false;
    last_refill_us = 0;
    return 0;
}

int Psyz_AudioIsPaused(void) { return !is_audio_init || paused; }

int Psyz_AudioStats(PsyzAudioStats* out) {
    if (!out) {
        return -1;
    }
    *out = stats;
    out->starvation_events = starvation_events;
    out->starved_frames = starved_frames;
    out->paused = Psyz_AudioIsPaused();
    out->queued_frames = Pending();
    return 0;
}
