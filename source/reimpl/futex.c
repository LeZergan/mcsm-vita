/* A futex wait must compare-and-enqueue atomically with respect to wake.
 * Each blocked caller owns one stack record and one kernel semaphore. No
 * fixed waiter limit, polling loop, heap cache or code-patching hook. The
 * registry lock protects links and semaphore lifetime, never a blocking wait.
 * Changing the word alone does not wake a sleeper; its owner must call WAKE.
 */
#include "reimpl/futex.h"
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/error.h>

typedef struct FutexWaiter {
    struct FutexWaiter *next;
    uint32_t *address;
    SceUID semaphore;
    int notified;
} FutexWaiter;
static pthread_mutex_t futex_lock = PTHREAD_MUTEX_INITIALIZER;
static FutexWaiter *futex_waiters;

static long futex_error(int error) { errno = error; return -1; }
static int futex_address(uint32_t *address) {
    return address && !((uintptr_t)address & 3u);
}

long mcsm_futex_wait(uint32_t *address, uint32_t expected,
                     const struct timespec *relative) {
    if (!address) return futex_error(EFAULT);
    if (!futex_address(address)) return futex_error(EINVAL);
    uint64_t deadline = 0;
    if (relative) {
        if (relative->tv_sec < 0 || relative->tv_nsec < 0 ||
            relative->tv_nsec >= 1000000000L) return futex_error(EINVAL);
        const uint64_t duration = (uint64_t)relative->tv_sec * 1000000u +
                                  ((uint64_t)relative->tv_nsec + 999u) / 1000u;
        const uint64_t now = sceKernelGetSystemTimeWide();
        deadline = duration > UINT64_MAX - now ? UINT64_MAX : now + duration;
    }
    if (__atomic_load_n(address, __ATOMIC_SEQ_CST) != expected)
        return futex_error(EAGAIN);
    if (relative && sceKernelGetSystemTimeWide() >= deadline)
        return futex_error(ETIMEDOUT);
    FutexWaiter waiter = { .address = address };
    waiter.semaphore = sceKernelCreateSema("mcsm_futex", 0, 0, 1, NULL);
    if (waiter.semaphore < 0) return futex_error(ENOMEM);
    int rc = pthread_mutex_lock(&futex_lock);
    if (rc) {
        sceKernelDeleteSema(waiter.semaphore);
        return futex_error(rc);
    }
    /* Recheck after allocation under the same lock as WAKE. A release/wake
     * before admission cannot be lost between comparison and enqueue. */
    if (__atomic_load_n(address, __ATOMIC_SEQ_CST) != expected) {
        pthread_mutex_unlock(&futex_lock);
        sceKernelDeleteSema(waiter.semaphore);
        return futex_error(EAGAIN);
    }
    waiter.next = futex_waiters;
    futex_waiters = &waiter;
    pthread_mutex_unlock(&futex_lock);
    int error = 0;
    for (;;) {
        unsigned timeout = 0;
        unsigned *timeout_pointer = NULL;
        if (relative) {
            const uint64_t now = sceKernelGetSystemTimeWide();
            if (now >= deadline) { error = ETIMEDOUT; break; }
            const uint64_t remaining = deadline - now;
            timeout = remaining > UINT32_MAX ? UINT32_MAX : (unsigned)remaining;
            timeout_pointer = &timeout;
        }
        rc = sceKernelWaitSema(waiter.semaphore, 1, timeout_pointer);
        if (rc >= 0) break;
        if ((unsigned)rc == (unsigned)SCE_KERNEL_ERROR_WAIT_TIMEOUT && relative)
            continue; /* absolute monotonic deadline; supports >71-minute waits */
        error = (unsigned)rc == (unsigned)SCE_KERNEL_ERROR_WAIT_CANCEL ? EINTR : EINVAL;
        break;
    }
    /* Serialize removal with signalling. A concurrent successful wake wins a
     * timeout race. No waker retains this stack record or UID after unlock. */
    pthread_mutex_lock(&futex_lock);
    FutexWaiter **link = &futex_waiters;
    while (*link && *link != &waiter) link = &(*link)->next;
    if (*link) *link = waiter.next;
    if (waiter.notified) error = 0;
    pthread_mutex_unlock(&futex_lock);
    sceKernelDeleteSema(waiter.semaphore);
    return error ? futex_error(error) : 0;
}

long mcsm_futex_wake(uint32_t *address, int count) {
    if (!address) return futex_error(EFAULT);
    if (!futex_address(address) || count < 0) return futex_error(EINVAL);
    if (!count) return 0;
    const int rc = pthread_mutex_lock(&futex_lock);
    if (rc) return futex_error(rc);
    int woken = 0, failed = 0;
    for (FutexWaiter *w = futex_waiters; w && woken < count; w = w->next) {
        if (w->address != address || w->notified) continue;
        if (sceKernelSignalSema(w->semaphore, 1) < 0) { failed = 1; break; }
        w->notified = 1;
        ++woken;
    }
    pthread_mutex_unlock(&futex_lock);
    return failed && !woken ? futex_error(EINVAL) : woken;
}
