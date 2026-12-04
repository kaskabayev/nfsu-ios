/*
 * KeSetTimer / KeWaitForSingleObject through the kernel bridge.
 *
 * kernel_set_timer used to ResetEvent the timer's shadow event after dropping
 * g_timer_lock. The timer thread could fire a 1 ms one-shot in that gap and
 * the late ResetEvent erased the signal, so the waiter blocked forever. Each
 * worker here arms its own timer for 1 ms and waits on it; a wait that times
 * out is a lost wakeup. Same seam as tests/kernel_bridge.
 *
 * The gap is a few instructions wide, so the test widens it. Measured against
 * the code before the fix, none of these alone failed reliably:
 *   - more runnable threads than cores (hogs), so an arming thread is often
 *     preempted inside the gap;
 *   - threads hammering the shadow-object lock (KeSetEvent on a VA with no
 *     object), which the old arming path took inside the gap;
 *   - a thread signalling the interrupt-line event, which makes the timer
 *     thread scan its table at once rather than on its 10 ms tick.
 * Together they fail every run on the old code and none on the fixed code.
 *
 * Unlike tests/kernel_bridge this one needs a loaded image. kernel_timer_thread
 * gives itself a guest TIB, which needs a TLS directory, and without the timer
 * thread no timer ever fires. The synthetic XBE from tools/conformance has
 * none, so the test patches an empty one into a copy of the header.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"   /* RECOMP_TLS */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define XBE_TLS_ADDR_OFFSET 0x012C        /* as in xbox_memory_layout.c */
#define EMPTY_TLS_DIR_VA    0x03F00000u   /* mapped, zero: an empty directory */

/* Provided by the generated title; a regression harness has no title. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp;
extern ptrdiff_t g_xbox_mem_offset;
extern HANDLE xbox_irq_line_event(void);   /* what a device interrupt signals */

/* Guest scratch. These sit inside the 48 MB heap range, which allocates from
 * its bottom (0x00F80000) and holds a few hundred bytes here, so nothing
 * reaches them. Clear of the image and the worker stacks. */
#define THUNK_VA   0x02000000u
#define STACK_VA   0x02100000u   /* + 0x1000 per thread */
#define TIMER_VA   0x02200000u   /* + 0x40 per thread: a KTIMER is 40 bytes */
#define TIMEOUT_VA 0x02300000u   /* + 0x10 per thread */
#define NO_OBJECT  0x02400000u   /* a VA nothing is registered at */

#define NWORKERS   28   /* the pre-fix timer table held 32 */
#define NHAMMERS   2
#define MAXHOGS    64
#define ITERATIONS 1000
#define STATUS_TIMEOUT_ 0x00000102u

static uint8_t *mem;
/* The dispatch slot is thread-local, so every call looks its entry up again,
 * as a guest indirect call does. */
static uint32_t va_init, va_set, va_wait, va_setevent;
static volatile LONG lost, bad_abi, done;

/* Ordinals and stdcall argument bytes are the bridge's own tables:
 * 113 KeInitializeTimerEx 8, 145 KeSetEvent 12, 149 KeSetTimer 16,
 * 159 KeWaitForSingleObject 20. */
static void call(uint32_t va, uint32_t stack, int nargs, const uint32_t *args)
{
    uint32_t *sp = (uint32_t *)(mem + stack);
    sp[0] = 0xBEEF0001u;                      /* guest return address */
    memcpy(sp + 1, args, nargs * sizeof *args);
    g_esp = stack;
    recomp_lookup_kernel(va)();
    if (g_esp != stack + 4 + 4 * nargs)
        InterlockedIncrement(&bad_abi);
}

static DWORD WINAPI worker(LPVOID p)
{
    uint32_t id = (uint32_t)(uintptr_t)p;
    uint32_t stack = STACK_VA + id * 0x1000, timer = TIMER_VA + id * 0x40;
    uint32_t tmo = TIMEOUT_VA + id * 0x10;
    int i;

    /* KeInitializeTimerEx(Timer, NotificationTimer) */
    call(va_init, stack, 2, (uint32_t[]){ timer, 0 });
    /* Wait limit: relative 5 s in 100 ns units; far beyond any real wake. */
    *(int64_t *)(mem + tmo) = -50000000LL;

    for (i = 0; i < ITERATIONS && !lost; i++) {
        /* KeSetTimer(Timer, DueTime = -10000 (1 ms) as lo/hi, Dpc = NULL) */
        call(va_set, stack, 4, (uint32_t[]){ timer, 0xFFFFD8F0u, 0xFFFFFFFFu, 0 });
        /* KeWaitForSingleObject(Object, WaitReason, WaitMode, Alertable, Timeout) */
        call(va_wait, stack, 5, (uint32_t[]){ timer, 0, 0, 0, tmo });
        if (g_eax == STATUS_TIMEOUT_) {
            InterlockedIncrement(&lost);
            fprintf(stderr, "  worker %u iteration %d: lost wakeup\n", id, i);
        }
    }
    return 0;
}

static DWORD WINAPI hog(LPVOID p)
{
    (void)p;
    while (!done)
        ;
    return 0;
}

static DWORD WINAPI hammer(LPVOID p)
{
    uint32_t stack = STACK_VA + (NWORKERS + (uint32_t)(uintptr_t)p) * 0x1000;
    while (!done)
        call(va_setevent, stack, 3, (uint32_t[]){ NO_OBJECT, 0, 0 });
    return 0;
}

static DWORD WINAPI kicker(LPVOID p)
{
    (void)p;
    while (!done) {
        SetEvent(xbox_irq_line_event());
        Sleep(0);
    }
    return 0;
}

int main(int argc, char **argv)
{
    HANDLE w[NWORKERS], bg[MAXHOGS + NHAMMERS + 1];
    int i, nbg = 0, nhogs = 2 * (int)sysconf(_SC_NPROCESSORS_ONLN), failures = 0;
    size_t n;
    unsigned char *xbe;
    FILE *f;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (nhogs > MAXHOGS) nhogs = MAXHOGS;

    f = fopen(argc > 1 ? argv[1] : "tools/conformance/test.xbe", "rb");
    if (!f) { puts("FAIL cannot read the synthetic XBE"); return 2; }
    fseek(f, 0, SEEK_END);
    n = (size_t)ftell(f);
    rewind(f);
    xbe = malloc(n);
    if (!xbe || fread(xbe, 1, n, f) != n) { puts("FAIL short XBE read"); return 2; }
    fclose(f);
    *(uint32_t *)(xbe + XBE_TLS_ADDR_OFFSET) = EMPTY_TLS_DIR_VA;

    if (!xbox_MemoryLayoutInit(xbe, n)) {
        puts("FAIL xbox_MemoryLayoutInit");
        return 1;
    }
    mem = (uint8_t *)g_xbox_mem_offset;   /* the guest window itself */

    ((uint32_t *)(mem + THUNK_VA))[0] = 0x80000000u | 113u;
    ((uint32_t *)(mem + THUNK_VA))[1] = 0x80000000u | 149u;
    ((uint32_t *)(mem + THUNK_VA))[2] = 0x80000000u | 159u;
    ((uint32_t *)(mem + THUNK_VA))[3] = 0x80000000u | 145u;
    xbox_kernel_set_thunk_address(THUNK_VA, 4);
    xbox_kernel_bridge_init();
    va_init     = ((uint32_t *)(mem + THUNK_VA))[0];
    va_set      = ((uint32_t *)(mem + THUNK_VA))[1];
    va_wait     = ((uint32_t *)(mem + THUNK_VA))[2];
    va_setevent = ((uint32_t *)(mem + THUNK_VA))[3];
    if (!recomp_lookup_kernel(va_init) || !recomp_lookup_kernel(va_set) ||
        !recomp_lookup_kernel(va_wait) || !recomp_lookup_kernel(va_setevent)) {
        puts("FAIL ordinals 113/145/149/159 do not resolve to bridge entries");
        return 1;
    }

    /* One call from a single thread first: the shadow-object table is set up
     * lazily and unsynchronised (ke_shadow_init), and many threads making
     * their first call at once can wipe each other's entries. That is a
     * separate bug from the one tested here, and real titles initialise
     * before they spawn threads. */
    call(va_setevent, STACK_VA + 63 * 0x1000, 3, (uint32_t[]){ NO_OBJECT, 0, 0 });

    for (i = 0; i < nhogs; i++)
        bg[nbg++] = CreateThread(NULL, 0, hog, NULL, 0, NULL);
    for (i = 0; i < NHAMMERS; i++)
        bg[nbg++] = CreateThread(NULL, 0, hammer, (LPVOID)(uintptr_t)i, 0, NULL);
    bg[nbg++] = CreateThread(NULL, 0, kicker, NULL, 0, NULL);

    for (i = 0; i < NWORKERS; i++)
        w[i] = CreateThread(NULL, 0, worker, (LPVOID)(uintptr_t)i, 0, NULL);
    for (i = 0; i < NWORKERS; i++)
        WaitForSingleObject(w[i], INFINITE);
    done = 1;
    for (i = 0; i < nbg; i++)
        WaitForSingleObject(bg[i], INFINITE);

    printf("  %d timers x %d one-shot 1 ms waits: %ld lost wakeup(s)  %s\n",
           NWORKERS, ITERATIONS, (long)lost, lost ? "FAIL" : "PASS");
    if (lost) failures++;
    printf("  stdcall argument bytes popped correctly           %s\n",
           bad_abi ? "FAIL" : "PASS");
    if (bad_abi) failures++;

    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
