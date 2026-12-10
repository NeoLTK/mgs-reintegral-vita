/* RE:INTEGRAL's PSX thread layer (src/mgs_threads.c) on SceFiber.
 *
 * Same contract as the Windows-fiber version it replaces: thread 0 is the
 * host (the code that called mgs_main), OpenTh hands out slots 1..limit,
 * ChangeTh carries each thread's own "critical section" state across the
 * switch, and every game thread runs on the one OS thread that owns the psyz
 * kernel lock.
 *
 * The one structural difference: SceFiber cannot turn a running thread into
 * a fiber the way ConvertThreadToFiber does. So the host is a fiber too.
 * Vita_ThreadsRunHost() starts it from the boot thread with sceFiberRun, and
 * from then on every ChangeTh is a sceFiberSwitch between two fibers. The
 * host fiber hands control back to the boot thread when the game returns.
 */

#include <psp2/fiber.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/sysmodule.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <kernel.h>
#include <libapi.h>
#include <libetc.h>
#include "mgs_threads.h"
#include "vita_port.h"

enum {
    MGS_THREAD_COUNT = 16,
    /* the Windows build reserves 1 MB per fiber; newlib's printf, SDL's
     * audio pump and the software rasterizer all run on these stacks */
    MGS_STACK_BYTES = 1024 * 1024,
    MGS_HOST_STACK_BYTES = 2 * 1024 * 1024,
    MGS_REGISTER_GP = 28,
    MGS_REGISTER_SP = 29
};

typedef struct {
    SceFiber fiber; /* SCE_ALIGN(8) by its own declaration */
    unsigned char* stack;
    unsigned stack_bytes;
    SceUID stack_block; /* the memory block holding the stack */
    int live; /* initialised, not closed */
    unsigned long (*entry)(void);
    struct TCB tcb;
    int critical;
    int peak_stack;
    int used_stack;
} MgsThread;

static MgsThread threads[MGS_THREAD_COUNT] __attribute__((aligned(8)));
static SceUID owner_thread = -1;
static unsigned long current_thread;
static unsigned long thread_limit = MGS_THREAD_COUNT;
static unsigned long configuration_stack;
static int (*host_main)(void);

void MgsThreadsFail(const char* message) {
    fputs("MGS scheduler: ", stderr);
    fputs(message, stderr);
    fputc('\n', stderr);
    fflush(stdout);
    fflush(stderr);
    abort();
}

static void CheckOwner(void) {
    if (owner_thread < 0) {
        MgsThreadsFail("the host fiber is not running (Vita_ThreadsRunHost)");
    }
    if (sceKernelGetThreadId() != owner_thread) {
        MgsThreadsFail("game callbacks must run on the owning OS thread");
    }
}

static MgsThread* GetThread(unsigned long thread) {
    CheckOwner();
    if (thread >= thread_limit || !threads[thread].live) {
        MgsThreadsFail("invalid or closed thread descriptor");
    }
    return &threads[thread];
}

static void RecordStack(void) {
    volatile unsigned char marker = 0;
    uintptr_t stack = (uintptr_t)&marker;
    MgsThread* thread = &threads[current_thread];
    uintptr_t low = (uintptr_t)thread->stack;
    uintptr_t high = low + thread->stack_bytes;
    if (stack < low || stack > high) {
        MgsThreadsFail("fiber stack pointer is outside its context");
    }
    thread->tcb.reg[MGS_REGISTER_SP] = (unsigned long)stack;
    thread->used_stack = (int)(high - stack);
    if (thread->used_stack > thread->peak_stack) {
        thread->peak_stack = thread->used_stack;
    }
}

/* Fiber stacks live in their own memory blocks, NOT in newlib's heap: the
 * game ends with exit() called from a fiber, and newlib's exit frees its
 * whole heap (_free_vita_heap) before the process is gone. A stack in that
 * heap faults on the very next push (seen on console: DABT in
 * _free_vita_heap with the fault address equal to sp). */
static void FreeStack(MgsThread* thread) {
    if (thread->stack_block > 0) {
        sceKernelFreeMemBlock(thread->stack_block);
    }
    thread->stack_block = 0;
    thread->stack = NULL;
    thread->stack_bytes = 0;
}

static void AllocStack(MgsThread* thread, unsigned bytes) {
    void* base = NULL;
    SceUID block;
    bytes = (bytes + 0xFFFu) & ~0xFFFu; /* USER_RW blocks are 4 KB pages */
    block = sceKernelAllocMemBlock("mgs_fiber_stack",
                                   SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, bytes, NULL);
    if (block < 0 || sceKernelGetMemBlockBase(block, &base) < 0) {
        printf("[thread] sceKernelAllocMemBlock(%u) failed: 0x%08X\n", bytes,
               (unsigned)block);
        MgsThreadsFail("no memory for a fiber context");
    }
    thread->stack_block = block;
    thread->stack = base;
    thread->stack_bytes = bytes;
}

static void InitFiber(MgsThread* thread, unsigned index, const char* name,
                      SceFiberEntry* entry, unsigned bytes) {
    char message[96];
    int r;
    if (!thread->stack || thread->stack_bytes != ((bytes + 0xFFFu) & ~0xFFFu)) {
        FreeStack(thread);
        AllocStack(thread, bytes);
    }
    memset(&thread->fiber, 0, sizeof(thread->fiber));
    r = _sceFiberInitializeImpl(&thread->fiber, (char*)name, entry,
                                (SceUInt32)index, thread->stack,
                                thread->stack_bytes, NULL);
    if (r < 0) {
        snprintf(message, sizeof(message),
                 "sceFiberInitialize(%s) failed: 0x%08X", name, (unsigned)r);
        MgsThreadsFail(message);
    }
}

static void ThreadEntry(SceUInt32 index, SceUInt32 arg_on_run) {
    MgsThread* thread = &threads[index];
    (void)arg_on_run;
    RecordStack();
    thread->entry();
    MgsThreadsFail("a game thread returned without exiting through mts_ext_tsk");
}

static void HostEntry(SceUInt32 index, SceUInt32 arg_on_run) {
    int code;
    (void)index;
    (void)arg_on_run;
    RecordStack();
    code = host_main();
    /* back to Vita_ThreadsRunHost, on the boot thread */
    sceFiberReturnToThread((SceUInt32)code, NULL);
    MgsThreadsFail("the host fiber resumed after returning to its thread");
}

int Vita_ThreadsRunHost(int (*host)(void)) {
    MgsThread* thread = &threads[0];
    SceUInt32 code = 0;
    int r;

    /* SceFiber is not preloaded; without this every fiber call fails */
    r = sceSysmoduleLoadModule(SCE_SYSMODULE_FIBER);
    if (r < 0) {
        printf("[thread] sceSysmoduleLoadModule(FIBER) failed: 0x%08X\n",
               (unsigned)r);
        return r;
    }
    owner_thread = sceKernelGetThreadId();
    host_main = host;
    current_thread = 0;
    InitFiber(thread, 0, "mgs_host", HostEntry, MGS_HOST_STACK_BYTES);
    thread->live = 1;
    thread->tcb.status = TcbStACTIVE;
    r = sceFiberRun(&thread->fiber, 0, &code);
    if (r < 0) {
        printf("[thread] sceFiberRun(host) failed: 0x%08X\n", (unsigned)r);
        return r;
    }
    return (int)code;
}

unsigned long OpenTh(unsigned long (*func)(), unsigned long sp,
                     unsigned long gp) {
    unsigned long index;
    MgsThread* thread;
    char name[32];

    CheckOwner();
    if (!func) {
        MgsThreadsFail("cannot create a thread with no entry point");
    }
    for (index = 1; index < thread_limit; ++index) {
        if (!threads[index].live) {
            break;
        }
    }
    if (index == thread_limit) {
        MgsThreadsFail("the configured thread table is full");
    }
    thread = &threads[index];
    thread->entry = (unsigned long (*)(void))func;
    thread->critical = 1;
    thread->peak_stack = 0;
    thread->used_stack = 0;
    memset(&thread->tcb, 0, sizeof(thread->tcb));
    thread->tcb.status = TcbStACTIVE;
    thread->tcb.reg[MGS_REGISTER_SP] = sp;
    thread->tcb.reg[MGS_REGISTER_GP] = gp;
    snprintf(name, sizeof(name), "mgs_th%lu", index);
    InitFiber(thread, (unsigned)index, name, ThreadEntry, MGS_STACK_BYTES);
    thread->live = 1;
    return index;
}

long ChangeTh(unsigned long thread) {
    MgsThread* target = GetThread(thread);
    MgsThread* source = &threads[current_thread];
    char message[96];
    int r;

    if (CheckCallback()) {
        MgsThreadsFail("fiber switch attempted inside a PsyZ interrupt callback");
    }
    if (thread == current_thread) {
        return 1;
    }
    RecordStack();
    if (source->critical) {
        PS1_ExitCriticalSection();
    }
    current_thread = thread;
    if (target->critical) {
        PS1_EnterCriticalSection();
    }
    r = sceFiberSwitch(&target->fiber, 0, NULL);
    if (r < 0) {
        snprintf(message, sizeof(message), "sceFiberSwitch(%lu) failed: 0x%08X",
                 thread, (unsigned)r);
        MgsThreadsFail(message);
    }
    return 1;
}

static void ReleaseFiber(MgsThread* thread) {
    int r = sceFiberFinalize(&thread->fiber);
    if (r < 0) {
        /* keep the context: SceFiber may still reference it */
        printf("[thread] sceFiberFinalize failed: 0x%08X\n", (unsigned)r);
    } else {
        FreeStack(thread);
    }
    memset(thread, 0, sizeof(*thread));
}

long CloseTh(unsigned long thread) {
    MgsThread* target = GetThread(thread);
    if (thread == 0 || thread == current_thread) {
        MgsThreadsFail("cannot delete the current fiber or host fiber");
    }
    ReleaseFiber(target);
    return 1;
}

void SwEnterCriticalSection(void) {
    CheckOwner();
    if (!CheckCallback()) {
        threads[current_thread].critical = 1;
        PS1_EnterCriticalSection();
    }
}

void SwExitCriticalSection(void) {
    CheckOwner();
    if (!CheckCallback()) {
        threads[current_thread].critical = 0;
        PS1_ExitCriticalSection();
    }
}

unsigned long GetGp(void) {
    CheckOwner();
    return threads[current_thread].tcb.reg[MGS_REGISTER_GP];
}

unsigned long GetSp(void) {
    CheckOwner();
    RecordStack();
    return threads[current_thread].tcb.reg[MGS_REGISTER_SP];
}

struct TCB* MgsThreadsGetTcb(unsigned long thread) {
    return &GetThread(thread)->tcb;
}

void MgsThreadsStackUsage(unsigned long thread, int* peak, int* used,
                          int* limit) {
    MgsThread* target = GetThread(thread);
    if (thread == current_thread) {
        RecordStack();
    }
    *peak = target->peak_stack;
    *used = target->used_stack;
    *limit = (int)target->stack_bytes;
}

long SetConf(unsigned long ev, unsigned long tcb, unsigned long sp) {
    CheckOwner();
    if (ev != 16 || tcb == 0 || tcb >= MGS_THREAD_COUNT) {
        MgsThreadsFail("unsupported kernel event or thread table size");
    }
    for (unsigned long index = 1; index < MGS_THREAD_COUNT; ++index) {
        if (threads[index].live) {
            MgsThreadsFail("kernel reconfiguration requires all game threads closed");
        }
    }
    thread_limit = tcb + 1;
    configuration_stack = sp;
    return 1;
}

void GetConf(unsigned long* ev, unsigned long* tcb, unsigned long* sp) {
    CheckOwner();
    *ev = 16;
    *tcb = thread_limit - 1;
    *sp = configuration_stack;
}

/* Unlike Windows, the host stays a fiber: only the game threads go away. */
void MgsThreadsShutdown(void) {
    CheckOwner();
    if (current_thread != 0 || CheckCallback()) {
        MgsThreadsFail("scheduler shutdown requires the host fiber");
    }
    for (unsigned long index = 1; index < MGS_THREAD_COUNT; ++index) {
        if (threads[index].live) {
            ReleaseFiber(&threads[index]);
        }
    }
    PS1_ExitCriticalSection();
    threads[0].critical = 0;
    thread_limit = MGS_THREAD_COUNT;
}

void Vita_ThreadsReport(void) {
    for (unsigned long index = 0; index < MGS_THREAD_COUNT; ++index) {
        if (threads[index].live) {
            printf("[thread] %lu: stack peak %d / %u bytes\n", index,
                   threads[index].peak_stack, threads[index].stack_bytes);
        }
    }
}
