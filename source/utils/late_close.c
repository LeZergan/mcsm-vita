/* ☠ THE C LIBRARY CLOSES A FILE WHILE IT HOLDS THE LOCK OF ALL FILES.
 * sceIoClose() waits for its turn at the card: 10 to 90 ms while something is
 * being read. Until then no other thread can read, open or close anything, and
 * the thread that dropped the file, often the one that draws, stands still.
 *
 * So the library gives its descriptor back at once, and the card's part of the
 * close is left to a helper thread. Only for files that never change while the
 * game runs: a save must really be closed before it is renamed or replaced. */
#include "utils/late_close.h"
#include "utils/logger.h"
#include <psp2/io/fcntl.h>
#include <psp2/kernel/threadmgr.h>
#include <stdatomic.h>
#include <unistd.h>

/* The console allows about 60 open files. 24 chapter files and 16 others may stay
 * open; only a few more may wait here. */
enum { WAITING = 8, CLOSERS = 8 };
static atomic_int waiting[WAITING];   /* files still to be closed; 0: free */
static atomic_int closers[CLOSERS];   /* threads inside mcsm_close_later() */
static atomic_int closing, running, under_way; /* under_way: threads busy closing the waiting ones */
static SceUID wake = -1;

int __real_sceIoClose(SceUID file);

static int put_off(SceUID file) {
    if (file <= 0) return 0;
    for (unsigned i = 0; i < WAITING; ++i) {
        int none = 0;
        if (atomic_compare_exchange_strong_explicit(&waiting[i], &none, file, memory_order_release, memory_order_relaxed)) {
            sceKernelSignalSema(wake, 1);   /* refused when it is already awake */
            return 1;
        }
    }
    return 0;
}
/* The library's own close ends up here, still holding its lock. */
int __wrap_sceIoClose(SceUID file) {
    if (atomic_load_explicit(&closing, memory_order_relaxed)) {
        const int self = sceKernelGetThreadId();
        for (unsigned i = 0; i < CLOSERS; ++i)
            if (atomic_load_explicit(&closers[i], memory_order_relaxed) == self) {
                if (put_off(file)) return 0;
                break;
            }
    }
    return __real_sceIoClose(file);
}

int mcsm_close_later(int fd) {
    if (!atomic_load_explicit(&running, memory_order_acquire)) return close(fd);
    const int self = sceKernelGetThreadId();
    unsigned i = 0;
    for (int none = 0; i < CLOSERS; ++i, none = 0)
        if (atomic_compare_exchange_strong_explicit(&closers[i], &none, self, memory_order_relaxed, memory_order_relaxed)) break;
    if (i == CLOSERS) return close(fd);
    atomic_fetch_add_explicit(&closing, 1, memory_order_relaxed);
    const int result = close(fd);
    atomic_fetch_sub_explicit(&closing, 1, memory_order_relaxed);
    atomic_store_explicit(&closers[i], 0, memory_order_relaxed);
    return result;
}

static void close_waiting(void) {
    atomic_fetch_add_explicit(&under_way, 1, memory_order_acq_rel);
    for (unsigned i = 0; i < WAITING; ++i) {
        const int file = atomic_exchange_explicit(&waiting[i], 0, memory_order_acquire);
        if (file) (void)__real_sceIoClose(file);
    }
    atomic_fetch_sub_explicit(&under_way, 1, memory_order_release);
}
/* Called when files run out: the card counts those still waiting here, and the
 * one the helper is closing at this moment. */
void mcsm_late_close_drain(void) {
    close_waiting();
    for (unsigned i = 0; i < 50u && atomic_load_explicit(&under_way, memory_order_acquire); ++i) sceKernelDelayThread(2000);
}

static int helper(SceSize size, void *arg) {
    (void)size; (void)arg;
    for (;;) {
        if (sceKernelWaitSema(wake, 1, NULL) < 0) sceKernelDelayThread(100000);
        close_waiting();
    }
    return 0;
}
void mcsm_late_close_start(void) {
    if (atomic_load_explicit(&running, memory_order_relaxed)) return;
    if (wake < 0) wake = sceKernelCreateSema("mcsm_close", 0, 0, 1, NULL);
    const SceUID thread = wake < 0 ? -1 : sceKernelCreateThread("mcsm_close", helper, 0x10000100, 0x2000, 0, 0, NULL);
    if (thread < 0 || sceKernelStartThread(thread, 0, NULL) < 0) {
        l_warn("FILES: no helper thread; closing files stays as it was");
        return;
    }
    atomic_store_explicit(&running, 1, memory_order_release);
}
