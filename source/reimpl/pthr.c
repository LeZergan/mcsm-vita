/*
 * Copyright (C) 2021      Andy Nguyen
 * Copyright (C) 2022      Rinnegatamante
 * Copyright (C) 2022      GrapheneCt
 * Copyright (C) 2022-2024 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "reimpl/pthr.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/error.h>
#include <sys/time.h>
#include <stdint.h>
#include <psp2/kernel/threadmgr.h>
#include <stdatomic.h>

#include "utils/utils.h"
#include "utils/logger.h"
#include "utils/config.h"   /* gc_core3 */

#define PTHR_MAX_OBJECTS 1024

#define BIONIC_PTHREAD_COND_INITIALIZER              0
#define BIONIC_PTHREAD_MUTEX_INITIALIZER             0
#define BIONIC_PTHREAD_RECURSIVE_MUTEX_INITIALIZER   0x4000
#define BIONIC_PTHREAD_ERRORCHECK_MUTEX_INITIALIZER  0x8000

enum {
    BIONIC_PTHREAD_MUTEX_NORMAL = 0,
    BIONIC_PTHREAD_MUTEX_RECURSIVE = 1,
    BIONIC_PTHREAD_MUTEX_ERRORCHECK = 2,

    BIONIC_PTHREAD_MUTEX_ERRORCHECK_NP = BIONIC_PTHREAD_MUTEX_ERRORCHECK,
    BIONIC_PTHREAD_MUTEX_RECURSIVE_NP  = BIONIC_PTHREAD_MUTEX_RECURSIVE,

    BIONIC_PTHREAD_MUTEX_DEFAULT = BIONIC_PTHREAD_MUTEX_NORMAL
};

#define PTHR_INLINE static inline __attribute__((always_inline))

/* Each emulated object's address and the real object published in it. The
 * pair tells a re-init of a live object (leave it) from storage the game
 * freed without destroying and handed to a new object (initialize again). */
typedef struct { const void *obj; void *real; } PthrEntry;
static PthrEntry *initializedObjects;
static SceKernelLwMutexWork pthr_mutex;
static atomic_int pthr_state = ATOMIC_VAR_INIT(0);
static unsigned object_count, object_capacity;

/* Publish the work area only after the kernel has initialized it. */
static int registry_lock(void) {
    while (atomic_load_explicit(&pthr_state, memory_order_acquire) != 2) {
        int expected = 0;
        if (atomic_compare_exchange_strong(&pthr_state, &expected, 1)) {
            int rc = sceKernelCreateLwMutex(&pthr_mutex, "pthr_init", 0, 0, NULL);
            atomic_store_explicit(&pthr_state, rc < 0 ? 0 : 2, memory_order_release);
            if (rc < 0) return EAGAIN;
            break;
        }
        if (expected == 1) sceKernelDelayThread(50);
    }
    return sceKernelLockLwMutex(&pthr_mutex, 1, NULL) < 0 ? EAGAIN : 0;
}

#define PTHR_LOCK do { if (registry_lock()) return EAGAIN; } while (0);
#define PTHR_UNLOCK sceKernelUnlockLwMutex(&pthr_mutex, 1);

/* Keep the live prefix dense so insert is constant time and lookups
 * only visit active objects. All registry access holds pthr_mutex. */
static int object_index(const void *object) {
    for (unsigned i = 0; i < object_count; ++i)
        if (initializedObjects[i].obj == object) return (int)i;
    return -1;
}

static void remove_object(unsigned index) {
    initializedObjects[index] = initializedObjects[--object_count];
    initializedObjects[object_count] = (PthrEntry){ NULL, NULL };
}

/* Grow rather than fail: a full fixed table used to only lose dedup, but
 * refusing here would make every later lock/wait on a new object fail. */
static int reserve_object(void) {
    if (object_count < object_capacity) return 0;
    unsigned capacity = object_capacity ? object_capacity * 2 : PTHR_MAX_OBJECTS;
    PthrEntry *grown = realloc(initializedObjects, capacity * sizeof(*grown));
    if (!grown) return ENOMEM;
    initializedObjects = grown;
    object_capacity = capacity;
    return 0;
}

int forgetObject(const void *object) {
    if (registry_lock()) return 0;
    int index = object_index(object);
    if (index >= 0) remove_object((unsigned)index);
    PTHR_UNLOCK
    return index >= 0;
}

// null check for `attr` must be performed before this
PTHR_INLINE int _attr_t_static_init(pthread_attr_t_bionic * attr) {
    if (attr->magic != 0x42424242) {
        pthread_attr_t *real = malloc(sizeof(*real));
        if (!real) return ENOMEM;
        int rc = pthread_attr_init(real);
        if (rc) { free(real); return rc; }
        attr->real_ptr = real;
        attr->magic = 0x42424242;
    }
    return 0;
}

/* Called with the registry held, which orders `published` after any
 * concurrent first-touch. A registered address whose published pointer no
 * longer matches is storage the game freed without destroying and reused
 * (bionic initializer or explicit init in fresh memory): forget the stale
 * entry -- its real object is leaked, never freed under a possible waiter --
 * so the caller initializes afresh instead of locking through NULL. */
static int registered_live(const void *object, const void *published) {
    const int index = object_index(object);
    if (index < 0) return 0;
    if (initializedObjects[index].real == published) return 1;
    remove_object((unsigned)index);
    return 0;
}

// null check for `mutex` param must be performed before this, `attr` is fine as null
PTHR_INLINE int _mutex_t_static_init(pthread_mutex_t_bionic * mutex, const pthread_mutexattr_t * attr) {
    int ret = 0, kind = PTHREAD_MUTEX_NORMAL;

    /* Hold the lock across the ENTIRE check-init-remember so two threads can't
     * both initialize the same statically-initialized mutex (which produced two
     * real mutexes and a missed-wakeup race). */
    PTHR_LOCK
    if (registered_live(mutex, __atomic_load_n(&mutex->real_ptr, __ATOMIC_ACQUIRE))) {
        PTHR_UNLOCK
        return 0;
    }
    ret = reserve_object();
    if (ret) {
        PTHR_UNLOCK
        return ret;
    }

    if (attr) {
        ret = pthread_mutexattr_gettype((pthread_mutexattr_t *)attr, &kind);
        if (ret) { PTHR_UNLOCK return ret; }
    } else {
        if (* (int *) mutex == BIONIC_PTHREAD_MUTEX_INITIALIZER) kind = PTHREAD_MUTEX_NORMAL;
        else if (* (int *) mutex == BIONIC_PTHREAD_RECURSIVE_MUTEX_INITIALIZER) kind = PTHREAD_MUTEX_RECURSIVE;
        else if (* (int *) mutex == BIONIC_PTHREAD_ERRORCHECK_MUTEX_INITIALIZER) kind = PTHREAD_MUTEX_ERRORCHECK;
    }

    pthread_mutex_t *real = malloc(sizeof(pthread_mutex_t));
    if (!real) {
        PTHR_UNLOCK
        return ENOMEM;
    }
    sceClibMemset(real, 0, sizeof(pthread_mutex_t));

    pthread_mutexattr_t mutattr;
    ret = pthread_mutexattr_init(&mutattr);
    if (!ret) {
        ret = pthread_mutexattr_settype(&mutattr, kind);
        if (!ret) ret = pthread_mutex_init(real, &mutattr);
        pthread_mutexattr_destroy(&mutattr);
    }

    if (ret == 0) {
        /* Publish real_ptr only AFTER the mutex is fully constructed, with a
         * release barrier, so the lock-free fast path (which reads real_ptr
         * without PTHR_LOCK) can never observe a non-null pointer to a
         * half-initialized mutex on a concurrent first-touch. */
        __atomic_store_n(&mutex->real_ptr, real, __ATOMIC_RELEASE);
        initializedObjects[object_count++] = (PthrEntry){ mutex, real };
    } else {
        free(real);
        l_error("mutex initialization for %p has failed", mutex);
    }

    PTHR_UNLOCK
    return ret;
}

// null check for `cond` param must be performed before this, `attr` is fine as null
PTHR_INLINE int _cond_t_static_init(pthread_cond_t_bionic * cond, const pthread_condattr_t * attr) {
    int ret = 0;

    /* Atomic check-init-remember (see _mutex_t_static_init) to avoid two
     * threads creating two real conds for the same statically-initialized cond,
     * which caused signals/waits to target different conds → missed wakeup. */
    PTHR_LOCK
    if (registered_live(cond, __atomic_load_n(&cond->real_ptr, __ATOMIC_ACQUIRE))) {
        PTHR_UNLOCK
        return 0;
    }
    ret = reserve_object();
    if (ret) {
        PTHR_UNLOCK
        return ret;
    }

    pthread_cond_t *real = malloc(sizeof(pthread_cond_t));
    if (!real) {
        PTHR_UNLOCK
        return ENOMEM;
    }
    sceClibMemset(real, 0, sizeof(pthread_cond_t));

    ret = pthread_cond_init(real, attr);

    if (ret == 0) {
        /* Publish only after full init, release-ordered (see _mutex_t_static_init). */
        __atomic_store_n(&cond->real_ptr, real, __ATOMIC_RELEASE);
        initializedObjects[object_count++] = (PthrEntry){ cond, real };
    } else {
        free(real);
        l_error("cond initialization for %p has failed", cond);
    }

    PTHR_UNLOCK
    return ret;
}

/* 4TH-CORE FIX (2026-07-03). The user runs GrapheneCt's capUnlocker, which
 * unlocks CPU core 3 (the normally system-reserved core) for the app. But
 * threads still default to cores 0-2 unless we explicitly widen their affinity.
 * Wrap every engine thread's entry so that, on its first instruction, it sets
 * its own CPU-affinity mask to include core 3, letting the Vita scheduler put
 * the engine's ~15 worker threads (audio, streaming, asset decode) on all 4
 * cores. Masks: USER_0=0x10000, USER_1=0x20000, USER_2=0x40000, and the
 * system core 3 = 0x80000. Try all-4 (0xF0000); if capUnlocker isn't active
 * the kernel rejects the system core and we fall back to 0-2 (0x70000) so we
 * never break thread startup. Read the toggle once: settings/no_core3.txt
 * forces the 3-core mask. */
static atomic_int g_core3_mask = ATOMIC_VAR_INIT(-1); /* -1=unresolved */
static int mcsm_resolve_core_mask(void) {
    int cached = atomic_load_explicit(&g_core3_mask, memory_order_acquire);
    if (cached >= 0) return cached;
    /* Raw read, NOT mcsm_cfg(): this runs from inside thread creation, which can
     * happen before the rest of the loader is ready, and the full parser opens
     * two files and logs. See mcsm_flag_raw(). */
    const int want4 = mcsm_flag_raw("graphics.txt", "gc_core3", 1) ? 1 : 0;
    const int resolved = want4 ? 0x000F0000 : 0x00070000;
    int expected = -1;
    (void)atomic_compare_exchange_strong_explicit(&g_core3_mask,
                                                   &expected,
                                                   resolved,
                                                   memory_order_release,
                                                   memory_order_acquire);
    return atomic_load_explicit(&g_core3_mask, memory_order_acquire);
}

/* Affinity mask for auxiliary threads we ask vitaGL to spawn (the GC thread).
 * Returns system core 3 (0x00080000) ONLY if capUnlocker actually frees it this
 * boot; otherwise the 3 user cores (0x00070000). Pinning a thread to the locked
 * core 3 (as a hardcoded 0x00080000 does) leaves it unschedulable on any Vita
 * WITHOUT capUnlocker -> vitaGL's GC never runs -> the GPU present wedges. Honors
 * no_core3.txt via mcsm_resolve_core_mask(). */
int mcsm_gc_core_mask(void) {
    int mask = atomic_load_explicit(&g_core3_mask, memory_order_acquire);
    if (mask < 0) {
        /* Not yet resolved by a loader thread's probe — resolve + confirm now. */
        mask = mcsm_resolve_core_mask();
        if (mask & 0x00080000) {
            SceUID self = sceKernelGetThreadId();
            if (sceKernelChangeThreadCpuAffinityMask(self, 0x000F0000) < 0)
                atomic_store_explicit(&g_core3_mask, 0x00070000, memory_order_release);
        }
    }
    mask = atomic_load_explicit(&g_core3_mask, memory_order_acquire);
    return (mask & 0x00080000) ? 0x00080000 : 0x00070000;
}

typedef struct { void *(*start)(void *); void *param; } mcsm_thr_wrap;
static void *mcsm_thr_entry(void *arg) {
    mcsm_thr_wrap *w = (mcsm_thr_wrap *)arg;
    void *(*start)(void *) = w->start;
    void *param = w->param;
    free(w);
    SceUID self = sceKernelGetThreadId();
    int mask = mcsm_resolve_core_mask();
    int rc = sceKernelChangeThreadCpuAffinityMask(self, mask);
    if (rc < 0 && mask != 0x00070000) {
        /* capUnlocker not granting core 3 -> fall back to the 3 user cores. */
        atomic_store_explicit(&g_core3_mask, 0x00070000, memory_order_release);
        rc = sceKernelChangeThreadCpuAffinityMask(self, 0x00070000);
        mask = 0x00070000;
    }
    static int s_logged = 0;
    if (!s_logged) {
        s_logged = 1;
        l_info("CPU: thread affinity mask=0x%05X rc=0x%08X (%s)", mask, (unsigned)rc,
               (mask & 0x00080000) ? "4 cores incl core3 via capUnlocker" : "3 user cores");
    }
    return start(param);
}

int pthread_create_soloader(pthread_t *thread, const pthread_attr_t_bionic *attr, void *(*start)(void *), void *param) {
    int ret;
    const size_t default_stack = 128 * 1024;
    const size_t min_stack = 64 * 1024;
    size_t requested_stack = 0;
    size_t stack_to_use = default_stack;
    pthread_attr_t local_attr;
    pthread_attr_t *real_attr = NULL;

    if (!thread || !start) {
        return EINVAL;
    }

    if (!attr) {
        ret = pthread_attr_init(&local_attr);
        if (ret) return ret;
        real_attr = &local_attr;
    } else {
        ret = _attr_t_static_init((pthread_attr_t_bionic *)attr);
        if (ret) return ret;
        real_attr = attr->real_ptr;
    }

    if (real_attr && pthread_attr_getstacksize(real_attr, &requested_stack) != 0) {
        requested_stack = 0;
    }

    if (requested_stack >= min_stack && requested_stack <= default_stack) {
        stack_to_use = requested_stack;
    }

    if (real_attr) {
        pthread_attr_setstacksize(real_attr, stack_to_use);
    }

    /* Wrap the entry so the new thread widens its own CPU affinity to include
     * core 3 (capUnlocker). Falls back cleanly to plain start on alloc fail. */
    void *(*entry)(void *) = start;
    void *entry_arg = param;
    mcsm_thr_wrap *wrap = (mcsm_thr_wrap *)malloc(sizeof(mcsm_thr_wrap));
    if (wrap) {
        wrap->start = start;
        wrap->param = param;
        entry = mcsm_thr_entry;
        entry_arg = wrap;
    }

    ret = pthread_create(thread, real_attr, entry, entry_arg);
    if (ret != 0 && real_attr && stack_to_use > min_stack) {
        pthread_attr_setstacksize(real_attr, min_stack);
        stack_to_use = min_stack;
        ret = pthread_create(thread, real_attr, entry, entry_arg);
        l_warn("pthread_create retry with %u KB stack -> ret=%d", (unsigned)(min_stack / 1024), ret);
    }

    if (ret == EAGAIN && real_attr) {
        // Resource pressure can be transient while worker threads bootstrap.
        for (int i = 0; i < 8 && ret == EAGAIN; ++i) {
            sceKernelDelayThread(20000);
            ret = pthread_create(thread, real_attr, entry, entry_arg);
            if (ret == 0) {
                l_warn("pthread_create recovered after %d EAGAIN retries", i + 1);
                break;
            }
        }
    }

    /* Reclaim the wrapper ONLY if no attempt ever started the thread; on
     * success the new thread owns it and frees it in mcsm_thr_entry. */
    if (ret != 0 && wrap && entry == mcsm_thr_entry) {
        free(wrap);
    }

    if (ret == 0) {
        l_info("pthread_create(start=%p, stack=%u KB) ok thread=%p",
               start, (unsigned)(stack_to_use / 1024), (void *)*thread);
    } else {
        l_warn("pthread_create(start=%p, stack=%u KB) failed ret=%d",
               start, (unsigned)(stack_to_use / 1024), ret);
    }

    if (!attr) {
        pthread_attr_destroy(&local_attr);
    }

    return ret;
}

int pthread_mutexattr_init_soloader(pthread_mutexattr_t *attr)
{
    return pthread_mutexattr_init(attr);
}

int pthread_mutexattr_settype_soloader(pthread_mutexattr_t *attr, int type)
{
    return pthread_mutexattr_settype(attr, type);
}

int pthread_mutexattr_destroy_soloader(pthread_mutexattr_t *attr)
{
    return pthread_mutexattr_destroy(attr);
}

int pthread_kill_soloader(pthread_t thread, int sig)
{
    return pthread_kill(thread, sig);
}

int pthread_mutex_init_soloader(pthread_mutex_t_bionic *uid, const pthread_mutexattr_t *attr)
{
    if (!uid) return EINVAL;
    return _mutex_t_static_init(uid, attr);
}

int pthread_mutex_destroy_soloader(pthread_mutex_t_bionic *mutex)
{
    if (!mutex) return 0;
    PTHR_LOCK
    int index = object_index(mutex);
    if (index < 0) { PTHR_UNLOCK return 0; }
    pthread_mutex_t *real = mutex->real_ptr;
    int ret = pthread_mutex_destroy(real);
    /* Always detach: libc++/SDL free the storage even after EBUSY, and a
     * stale entry would make a new object at this address skip init.
     * A busy object is leaked rather than freed under its users. */
    remove_object((unsigned)index);
    __atomic_store_n(&mutex->real_ptr, NULL, __ATOMIC_RELEASE);
    if (!ret) free(real);
    PTHR_UNLOCK
    return ret;
}

int pthread_mutex_lock_soloader(pthread_mutex_t_bionic *mutex)
{
    if (!mutex) return EINVAL;
    /* Fast path: an initialized mutex holds a real heap pointer in real_ptr,
     * published with a release barrier only AFTER pthread_mutex_init completes
     * (see _mutex_t_static_init); a still-static bionic mutex holds a small
     * sentinel (<=0x8000). The acquire load pairs with that release so we never
     * fast-path onto a half-initialized mutex, and skips the global init lock +
     * 1024-entry scan for the common inited case. */
    pthread_mutex_t *rp = __atomic_load_n(&mutex->real_ptr, __ATOMIC_ACQUIRE);
    if ((uintptr_t)rp > 0x10000u) return pthread_mutex_lock(rp);
    int rc = _mutex_t_static_init(mutex, NULL);
    if (rc) return rc;
    return pthread_mutex_lock(mutex->real_ptr);
}

int pthread_mutex_trylock_soloader(pthread_mutex_t_bionic *mutex)
{
    if (!mutex) return EINVAL;
    pthread_mutex_t *rp = __atomic_load_n(&mutex->real_ptr, __ATOMIC_ACQUIRE);
    if ((uintptr_t)rp > 0x10000u) return pthread_mutex_trylock(rp);
    int rc = _mutex_t_static_init(mutex, NULL);
    if (rc) return rc;
    return pthread_mutex_trylock(mutex->real_ptr);
}

int pthread_mutex_unlock_soloader(pthread_mutex_t_bionic *mutex)
{
    if (!mutex) return EINVAL;
    pthread_mutex_t *rp = __atomic_load_n(&mutex->real_ptr, __ATOMIC_ACQUIRE);
    if ((uintptr_t)rp <= 0x10000u) return EINVAL;
    return pthread_mutex_unlock(rp);
}

int pthread_join_soloader(pthread_t thread, void **value_ptr)
{
    return pthread_join(thread, value_ptr);
}

int pthread_cond_init_soloader(pthread_cond_t_bionic *cond,
                               const pthread_condattr_t *attr)
{
    if (!cond) return EINVAL;

    return _cond_t_static_init(cond, attr);
}

int pthread_cond_destroy_soloader(pthread_cond_t_bionic *cond)
{
    if (!cond) return 0;
    PTHR_LOCK
    int index = object_index(cond);
    if (index < 0) { PTHR_UNLOCK return 0; }
    pthread_cond_t *real = cond->real_ptr;
    int ret = pthread_cond_destroy(real);
    /* Always detach (see pthread_mutex_destroy_soloader). */
    remove_object((unsigned)index);
    __atomic_store_n(&cond->real_ptr, NULL, __ATOMIC_RELEASE);
    if (!ret) free(real);
    PTHR_UNLOCK
    return ret;
}

/* Acquire the published object once. Only first use enters the registry. */
static inline int resolve_condition(pthread_cond_t_bionic *cond, pthread_cond_t **out) {
    if (!cond) return EINVAL;
    pthread_cond_t *real = __atomic_load_n(&cond->real_ptr, __ATOMIC_ACQUIRE);
    if ((uintptr_t)real <= 0x10000u) {
        int rc = _cond_t_static_init(cond, NULL);
        if (rc) return rc;
        real = cond->real_ptr;
    }
    *out = real;
    return 0;
}

int pthread_cond_signal_soloader(pthread_cond_t_bionic *cond) {
    pthread_cond_t *real;
    int rc = resolve_condition(cond, &real);
    return rc ? rc : pthread_cond_signal(real);
}

static inline int wait_condition(pthread_cond_t_bionic *cond, pthread_mutex_t_bionic *mutex,
                                 const struct timespec *deadline) {
    if (!mutex) return EINVAL;
    pthread_mutex_t *lock = __atomic_load_n(&mutex->real_ptr, __ATOMIC_ACQUIRE);
    if ((uintptr_t)lock <= 0x10000u) return EINVAL; /* Must already be held. */
    pthread_cond_t *real;
    int rc = resolve_condition(cond, &real);
    if (rc) return rc;
    return deadline ? pthread_cond_timedwait(real, lock, deadline) : pthread_cond_wait(real, lock);
}

int pthread_cond_timedwait_soloader(pthread_cond_t_bionic *cond, pthread_mutex_t_bionic *mutex,
                                   struct timespec *abstime) {
    /* bionic treats a NULL deadline as an untimed wait. */
    return wait_condition(cond, mutex, abstime);
}

int pthread_cond_wait_soloader(pthread_cond_t_bionic *cond, pthread_mutex_t_bionic *mutex) {
    return wait_condition(cond, mutex, NULL);
}

int pthread_cond_broadcast_soloader(pthread_cond_t_bionic *cond) {
    pthread_cond_t *real;
    int rc = resolve_condition(cond, &real);
    return rc ? rc : pthread_cond_broadcast(real);
}

int pthread_attr_init_soloader(pthread_attr_t_bionic *attr)
{
    if (!attr) return EINVAL;

    return _attr_t_static_init(attr);
}

int pthread_attr_destroy_soloader(pthread_attr_t_bionic *attr)
{
    if (!attr) return 0;
    if (attr->magic != 0x42424242) return 0;

    int ret = pthread_attr_destroy(attr->real_ptr);
    if (ret) return ret;
    free(attr->real_ptr);
    attr->real_ptr = NULL;
    attr->magic = 0x0;

    return ret;
}

int pthread_attr_setdetachstate_soloader(pthread_attr_t_bionic *attr, int state)
{
    if (!attr) return -1;
    int rc = _attr_t_static_init(attr);
    if (rc) return rc;
    state = !state; // pthread-embedded has JOINABLE/DETACHED swapped compared to BIONIC...
    return pthread_attr_setdetachstate(attr->real_ptr, state);
}

int pthread_attr_setstacksize_soloader(pthread_attr_t_bionic *attr, size_t stacksize) {
    if (!attr) return -1;
    int rc = _attr_t_static_init(attr);
    if (rc) return rc;
    return pthread_attr_setstacksize(attr->real_ptr, stacksize);
}

int pthread_setschedparam_soloader(pthread_t thread, int policy,
                                   const struct sched_param *param)
{
   return pthread_setschedparam(thread, policy, param);
}

int pthread_getschedparam_soloader(pthread_t thread, int *policy,
                                   struct sched_param *param)
{
    return pthread_getschedparam(thread, policy, param);
}

int pthread_detach_soloader(pthread_t thread)
{
    return pthread_detach(thread);
}

int pthread_equal_soloader(const pthread_t t1, const pthread_t t2)
{
    if (t1 == t2)
        return 1;
    if (!t1 || !t2)
        return 0;
    return pthread_equal(t1, t2);
}

pthread_t pthread_self_soloader()
{
    return pthread_self();
}

int pthread_once_soloader(volatile int *once_control, void (*init_routine)(void)) {
    if (!once_control || !init_routine) {
        return EINVAL;
    }

    int state = __atomic_load_n(once_control, __ATOMIC_ACQUIRE);
    if (state == 2) {
        return 0;
    }

    if (state == 0 && __sync_bool_compare_and_swap(once_control, 0, 1)) {
        init_routine();
        __atomic_store_n(once_control, 2, __ATOMIC_RELEASE);
        return 0;
    }

    while (__atomic_load_n(once_control, __ATOMIC_ACQUIRE) == 1) {
        sceKernelDelayThread(100);   /* same as sched_yield_soloader */
    }

    return 0;
}

#ifndef MAX_TASK_COMM_LEN
#define MAX_TASK_COMM_LEN 16
#endif

int pthread_setname_np_soloader(pthread_t thread, const char* thread_name) {
    if (thread == 0 || thread_name == NULL) {
        return EINVAL;
    }
    size_t thread_name_len = strlen(thread_name);
    if (thread_name_len >= MAX_TASK_COMM_LEN) {
        return ERANGE;
    }

    /* Kept for logs only, and only when a thread names itself: a pthread_t
     * cannot be turned into a kernel thread UID through pthread-embedded's API. */
    if (pthread_equal(thread, pthread_self())) {
        extern void mcsm_thread_name_set(int tid, const char *name);
        mcsm_thread_name_set(sceKernelGetThreadId(), thread_name);
    }
    return 0;
}

int sem_destroy_soloader(int * uid) {
    if (!uid) { errno = EINVAL; return -1; }
    if (sceKernelDeleteSema(*uid) < 0)
        return -1;
    return 0;
}

int sem_getvalue_soloader (int * uid, int * sval) {
    if (!uid || !sval) {
        errno = EINVAL;
        return -1;
    }

    SceKernelSemaInfo info;
    info.size = sizeof(SceKernelSemaInfo);

    if (sceKernelGetSemaInfo(*uid, &info) < 0) return -1;
    *sval = info.currentCount;
    return 0;
}

int sem_init_soloader (int * uid, int pshared, unsigned int value) {
    if (!uid) { errno = EINVAL; return -1; }
    if (value > 0x7fffffffu) { errno = EINVAL; return -1; }
    *uid = sceKernelCreateSema("sema", 0, (int) value, 0x7fffffff, NULL);
    if (*uid < 0)
        return -1;
    return 0;
}

int sem_post_soloader (int * uid) {
    if (!uid) { errno = EINVAL; return -1; }
    if (sceKernelSignalSema(*uid, 1) < 0)
        return -1;
    return 0;
}

int sem_trywait_soloader(int *uid) {
    if (!uid) { errno = EINVAL; return -1; }
    int rc = sceKernelPollSema(*uid, 1);
    if (rc >= 0) return 0;
    errno = (rc == (int)SCE_KERNEL_ERROR_SEMA_ZERO ||
             rc == (int)SCE_KERNEL_ERROR_WAIT_TIMEOUT) ? EAGAIN : EINVAL;
    return -1;
}

int sem_timedwait_soloader(int *uid, const struct timespec *abstime) {
    /* An immediately available token requires neither a timer nor a
     * preliminary sleep, even for a deadline that has just passed. */
    if (sem_trywait_soloader(uid) == 0) return 0;
    if (errno != EAGAIN) return -1;
    if (!abstime || abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000L) {
        errno = EINVAL;
        return -1;
    }
    for (;;) {
        struct timeval now;
        if (gettimeofday(&now, NULL)) return -1;
        if (abstime->tv_sec < now.tv_sec) { errno = ETIMEDOUT; return -1; }
        uint64_t seconds = (uint64_t)abstime->tv_sec - (uint64_t)now.tv_sec;
        /* Cap before multiplying. The kernel timeout is in 32-bit
         * microseconds and is updated in place by the wait. */
        int64_t us = seconds > 4295 ? (int64_t)UINT32_MAX + 1 :
            (int64_t)seconds * 1000000 + (abstime->tv_nsec + 999L) / 1000 - now.tv_usec;
        if (us <= 0) { errno = ETIMEDOUT; return -1; }
        SceUInt timeout = us > UINT32_MAX ? UINT32_MAX : (SceUInt)us;
        int rc = sceKernelWaitSema(*uid, 1, &timeout);
        if (rc >= 0) return 0;
        if (rc != (int)SCE_KERNEL_ERROR_WAIT_TIMEOUT) {
            errno = rc == (int)SCE_KERNEL_ERROR_WAIT_DELETE ? EINVAL : EINTR;
            return -1;
        }
        if (us <= UINT32_MAX) { errno = ETIMEDOUT; return -1; }
    }
}

int sem_wait_soloader (int * uid) {
    if (!uid) {
        errno = EINVAL;
        return -1;
    }

    if (sceKernelWaitSema(*uid, 1, NULL) < 0) {
        errno = EINTR;
        return -1;
    }

    return 0;
}
