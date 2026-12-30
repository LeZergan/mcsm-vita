/*
 * Copyright (C) 2021      Andy Nguyen
 * Copyright (C) 2022      Rinnegatamante
 * Copyright (C) 2022      GrapheneCt
 * Copyright (C) 2022-2024 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "utils/cpu_sampler.h"
#include "utils/crowd_perf.h"
#include "reimpl/pthr.h"
#include "reimpl/bits/_errno_bionic.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/error.h>
#include <sys/time.h>
#include <stdatomic.h>
#include <stdint.h>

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

/* Cold-path ownership registry. Most locks use the published real_ptr fast
 * path; initialization and destruction use a hash table rather than scanning
 * 1024 entries twice. Grow under the same lock so long sessions cannot exhaust
 * a fixed registry and accidentally initialize the same object again. */
typedef struct { void *address, *real; } LiveObject;
static LiveObject object_initial[2048];
static LiveObject *objects = object_initial;
static size_t object_capacity = 2048, object_count, object_deleted;
static pthread_mutex_t pthr_mutex = PTHREAD_MUTEX_INITIALIZER;
#define OBJECT_TOMBSTONE ((void *)(uintptr_t)1)
#define PTHR_LOCK do { int rc = pthread_mutex_lock(&pthr_mutex); if (rc) return rc; } while (0);
#define PTHR_UNLOCK pthread_mutex_unlock(&pthr_mutex);

static size_t object_hash(const void *p) {
    uint32_t h = (uint32_t)(uintptr_t)p;
    h ^= h >> 16; h *= 0x7feb352du; h ^= h >> 15;
    return h;
}
static size_t object_slot(const void *p, int insert) {
    size_t first_free = SIZE_MAX;
    size_t h = object_hash(p);
    for (size_t n=0; n<object_capacity; ++n) {
        size_t i = (h+n) & (object_capacity-1);
        if (objects[i].address == p) return i;
        if (objects[i].address == OBJECT_TOMBSTONE && first_free == SIZE_MAX) first_free = i;
        if (!objects[i].address) return insert ? (first_free != SIZE_MAX ? first_free : i) : SIZE_MAX;
    }
    return insert ? first_free : SIZE_MAX;
}
static void remove_object_nl(size_t i) {
    objects[i]=(LiveObject){OBJECT_TOMBSTONE,NULL};
    --object_count; ++object_deleted;
}
/* A game allocator may recycle an address without calling destroy. The
 * abandoned native allocation can still have waiters. Never free it here. */
static int registered_live(const void *p, const void *published) {
    size_t i=object_slot(p,0);
    if(i==SIZE_MAX)return 0;
    if(objects[i].real==published)return 1;
    remove_object_nl(i);
    return 0;
}
static int rememberObject_nl(void *p, void *real) {
    if ((object_count+object_deleted+1)*4 >= object_capacity*3) {
        size_t old_cap = object_capacity;
        size_t new_cap = (object_count+1)*4 >= old_cap*3 ? old_cap*2 : old_cap;
        if (new_cap > 65536) return 0;
        LiveObject *grown = calloc(new_cap, sizeof(*grown));
        if (!grown) return 0;
        LiveObject *old = objects;
        objects = grown; object_capacity = new_cap; object_deleted = 0;
        for (size_t i=0; i<old_cap; ++i) {
            if (old[i].address && old[i].address != OBJECT_TOMBSTONE)
                objects[object_slot(old[i].address, 1)] = old[i];
        }
        if (old != object_initial) free(old);
    }
    size_t i = object_slot(p, 1);
    if (i == SIZE_MAX) return 0;
    if (objects[i].address != p) {
        if (objects[i].address == OBJECT_TOMBSTONE) --object_deleted;
        objects[i] = (LiveObject){p,real}; ++object_count;
    }
    return 1;
}
// null check for `attr` must be performed before this
PTHR_INLINE int _attr_t_static_init(pthread_attr_t_bionic * attr) {
    /* Attribute construction is cold. Serialize lazy first use, and publish
     * only after both allocations (the handle and native object) succeed. */
    PTHR_LOCK
    if (attr->magic != 0x42424242 || !attr->real_ptr) {
        pthread_attr_t *real = malloc(sizeof(*real));
        if (!real) {
            PTHR_UNLOCK
            return ENOMEM;
        }
        int rc = pthread_attr_init(real);
        if (rc) {
            free(real);
            PTHR_UNLOCK
            return rc;
        }
        attr->real_ptr = real;
        attr->magic = 0x42424242;
    }
    PTHR_UNLOCK
    return 0;
}

// null check for `mutex` param must be performed before this, `attr` is fine as null
PTHR_INLINE int _mutex_t_static_init(pthread_mutex_t_bionic * mutex, const pthread_mutexattr_t * attr) {
    int ret = 0, kind = PTHREAD_MUTEX_NORMAL;

    /* Hold the lock across the ENTIRE check-init-remember so two threads can't
     * both initialize the same statically-initialized mutex (which produced two
     * real mutexes and a missed-wakeup race). */
    PTHR_LOCK
    if (registered_live(mutex, __atomic_load_n(&mutex->real_ptr,__ATOMIC_ACQUIRE))) {
        PTHR_UNLOCK
        return ret;
    }

    if (attr) {
        pthread_mutexattr_gettype((pthread_mutexattr_t *) attr, &kind);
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
    pthread_mutexattr_init(&mutattr);
    pthread_mutexattr_settype(&mutattr, kind);
    ret = pthread_mutex_init(real, &mutattr);
    pthread_mutexattr_destroy(&mutattr);

    if (ret == 0) {
        /* Publish real_ptr only AFTER the mutex is fully constructed, with a
         * release barrier, so the lock-free fast path (which reads real_ptr
         * without PTHR_LOCK) can never observe a non-null pointer to a
         * half-initialized mutex on a concurrent first-touch. */
        if (rememberObject_nl(mutex,real))
            __atomic_store_n(&mutex->real_ptr, real, __ATOMIC_RELEASE);
        else { pthread_mutex_destroy(real); free(real); ret = ENOMEM; }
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
    if (registered_live(cond, __atomic_load_n(&cond->real_ptr,__ATOMIC_ACQUIRE))) {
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
        if (rememberObject_nl(cond,real))
            __atomic_store_n(&cond->real_ptr, real, __ATOMIC_RELEASE);
        else { pthread_cond_destroy(real); free(real); ret = ENOMEM; }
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
/* A requested fourth core is not an available core until the kernel accepts
 * it. The native scheduler sizes its groups from sysconf(_SC_NPROCESSORS_ONLN). */
static atomic_int g_confirmed_cores = ATOMIC_VAR_INIT(3);
int mcsm_available_cpu_count(void) {
    if (atomic_load_explicit(&g_core3_mask, memory_order_acquire) == 0x00070000)
        return 3;
    return atomic_load_explicit(&g_confirmed_cores, memory_order_acquire);
}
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
            else
                atomic_store_explicit(&g_confirmed_cores, 4, memory_order_release);
        }
    }
    mask = atomic_load_explicit(&g_core3_mask, memory_order_acquire);
    return (mask & 0x00080000) ? 0x00080000 : 0x00070000;
}

int mcsm_apply_thread_core_mask(const char *role) {
    SceUID self = sceKernelGetThreadId();
    int mask = mcsm_resolve_core_mask();
    int rc = sceKernelChangeThreadCpuAffinityMask(self, mask);
    if (rc < 0 && mask != 0x00070000) {
        /* capUnlocker not granting core 3 -> fall back to the 3 user cores. */
        atomic_store_explicit(&g_core3_mask, 0x00070000, memory_order_release);
        rc = sceKernelChangeThreadCpuAffinityMask(self, 0x00070000);
        mask = 0x00070000;
    }
    static atomic_int engine_logged;
    if (rc >= 0)
        atomic_store_explicit(&g_confirmed_cores, mask == 0x000F0000 ? 4 : 3, memory_order_release);
    if (role || !atomic_exchange_explicit(&engine_logged, 1, memory_order_relaxed)) {
        _log_print(LT_INFO,"CPU: %s requested mask=0x%05X rc=0x%08X",
                   role ? role : "engine worker", mask, (unsigned)rc);
    }
    return rc < 0 ? 0 : mask;
}

/* ---- uncontended locks -------------------------------------------------
 *
 * The engine takes thousands of recursive locks per frame and almost none are
 * contended. The library resolves the calling thread through a linked list on
 * every lock and unlock. Do its uncontended case here on the same fields, so
 * waiting, trylock and condition variables keep working, and leave everything
 * else to it. Verified against the pinned library's disassembly. */
typedef struct { int semaphore; int state; int depth; int kind; void *owner; } PteMutex;
_Static_assert(sizeof(pthread_mutex_t) == sizeof(void *), "pte mutex is a handle");
extern void *sceKernelGetTLSAddr(int key);
volatile int g_mcsm_fast_locks;
static uintptr_t self_offset;
#define SELF_SLOT 0x92
PTHR_INLINE uintptr_t cpu_thread(void) {
    uintptr_t p;
    __asm__("mrc p15, 0, %0, c13, c0, 3" : "=r"(p));
    return p;
}
/* Only threads that announce themselves use the fast path. The slot is cleared
 * when they leave, so recycled storage never carries another thread's name. */
void mcsm_lock_identity(int alive) {
    uint32_t *slot = sceKernelGetTLSAddr(SELF_SLOT);
    if (!slot || (uintptr_t)sceKernelGetTLSAddr(SELF_SLOT + 1) != (uintptr_t)(slot + 1)) return;
    const uint32_t self = alive ? (uint32_t)(uintptr_t)pthread_self() : 0;
    slot[0] = self; slot[1] = ~self;
    if (alive) __atomic_store_n(&self_offset, (uintptr_t)slot - cpu_thread(), __ATOMIC_RELEASE);
}
PTHR_INLINE void *lock_self(void) {
    const uintptr_t offset = self_offset;
    if (!offset || !g_mcsm_fast_locks) return NULL;
    const uint32_t *slot = (const uint32_t *)(cpu_thread() + offset);
    return slot[1] == ~slot[0] ? (void *)(uintptr_t)slot[0] : NULL;
}
PTHR_INLINE int fast_lock(pthread_mutex_t *real) {
    PteMutex *m = *(PteMutex **)real;
    if (m->kind != PTHREAD_MUTEX_RECURSIVE) return 0;
    void *self = lock_self();
    if (!self) return 0;
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) == self) { ++m->depth; return 1; }
    int free_state = 0;
    if (!__atomic_compare_exchange_n(&m->state, &free_state, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 0;
    m->depth = 1;
    __atomic_store_n(&m->owner, self, __ATOMIC_RELAXED);
    return 1;
}
PTHR_INLINE int fast_unlock(pthread_mutex_t *real) {
    PteMutex *m = *(PteMutex **)real;
    if (m->kind != PTHREAD_MUTEX_RECURSIVE) return 0;
    void *self = lock_self();
    if (!self || __atomic_load_n(&m->owner, __ATOMIC_RELAXED) != self) return 0;
    if (m->depth > 1) { --m->depth; return 1; }
    /* A waiter turns the state negative; the library then owns the release. */
    m->depth = 0;
    __atomic_store_n(&m->owner, NULL, __ATOMIC_RELAXED);
    int held = 1;
    if (__atomic_compare_exchange_n(&m->state, &held, 0, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return 1;
    m->depth = 1;
    __atomic_store_n(&m->owner, self, __ATOMIC_RELAXED);
    return 0;
}

typedef struct { void *(*start)(void *); void *param; } mcsm_thr_wrap;
static void *mcsm_thr_entry(void *arg) {
    mcsm_thr_wrap *w = (mcsm_thr_wrap *)arg;
    void *(*start)(void *) = w->start;
    void *param = w->param;
    free(w);
    /* Android workers cannot be pthread_cancelled. Disable pte polling. */
    (void)pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
    mcsm_thread_storage_reset();
    mcsm_lock_identity(1);
    mcsm_sampler_thread_started();
    mcsm_apply_thread_core_mask(NULL);
    void *result = start(param);
    mcsm_thread_storage_reset();
    mcsm_lock_identity(0);
    return result;
}

void pthread_exit_soloader(void *result) {
    mcsm_thread_storage_reset();
    mcsm_lock_identity(0);
    pthread_exit(result);
}

int pthread_create_soloader(pthread_t *thread, const pthread_attr_t_bionic *attr, void *(*start)(void *), void *param) {
    int ret;
    const size_t default_stack = 128 * 1024;
    const size_t min_stack = 64 * 1024;
    size_t requested_stack = 0;
    size_t stack_to_use = default_stack;
    pthread_attr_t local_attr;
    pthread_attr_t *real_attr = &local_attr;

    if (!thread || !start) {
        return EINVAL;
    }

    ret = pthread_attr_init(&local_attr);
    if (ret) return ret;
    if (attr) {
        ret = _attr_t_static_init((pthread_attr_t_bionic *)attr);
        if (ret) { pthread_attr_destroy(&local_attr); return ret; }
        /* These are the two attributes exposed by this loader's Android ABI.
         * Native pthread_attr_t is an opaque pointer: copying that handle would
         * still modify the caller. Build a distinct native object so stack
         * fallback/retries never mutate an attribute shared by worker creators. */
        int detachstate;
        ret = pthread_attr_getdetachstate(attr->real_ptr, &detachstate);
        if (!ret) ret = pthread_attr_setdetachstate(real_attr, detachstate);
        if (!ret) ret = pthread_attr_getstacksize(attr->real_ptr, &requested_stack);
        if (ret) { pthread_attr_destroy(&local_attr); return ret; }
    }

    /* Never shrink an explicit engine stack request. Codec/asset workers may
     * need more than the default; the old 128 KiB ceiling silently truncated
     * it, and the allocation retry could reduce it again to 64 KiB. */
    if (requested_stack) stack_to_use = requested_stack < min_stack ? min_stack : requested_stack;

    ret = pthread_attr_setstacksize(real_attr, stack_to_use);
    if (ret) { pthread_attr_destroy(&local_attr); return ret; }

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
    if (ret == EAGAIN && !requested_stack && stack_to_use > min_stack) {
        ret = pthread_attr_setstacksize(real_attr, min_stack);
        if (!ret) {
            stack_to_use = min_stack;
            ret = pthread_create(thread, real_attr, entry, entry_arg);
        }
        l_warn("pthread_create retry with %u KB stack -> ret=%d", (unsigned)(min_stack / 1024), ret);
    }

    if (ret == EAGAIN) {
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

    pthread_attr_destroy(&local_attr);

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
    pthread_mutex_t *real=__atomic_load_n(&mutex->real_ptr,__ATOMIC_ACQUIRE);
    if(!registered_live(mutex,real)) { PTHR_UNLOCK return 0; }
    int ret=pthread_mutex_destroy(real);
    /* EBUSY still belongs to the caller. A later storage reuse will be
     * recognized by registered_live, even if the owner skipped its retry. */
    if(!ret) {
        remove_object_nl(object_slot(mutex,0));
        __atomic_store_n(&mutex->real_ptr,NULL,__ATOMIC_RELEASE);
        free(real);
    }
    PTHR_UNLOCK
    return ret;
}

/* The pointer to the real mutex is published once, with a release store,
 * after pthread_mutex_init completes. Every later read goes through that
 * pointer, and on ARM a load through a just-loaded address is ordered after
 * it (the reason Linux's READ_ONCE needs no barrier here), so the acquire
 * barrier only cost time: about 2% of the game thread while loading, half of
 * the time spent in these wrappers. Fast locks off restores the barrier. */
PTHR_INLINE pthread_mutex_t *mutex_real(pthread_mutex_t_bionic *mutex) {
    if (g_mcsm_fast_locks) return __atomic_load_n(&mutex->real_ptr, __ATOMIC_RELAXED);
    return __atomic_load_n(&mutex->real_ptr, __ATOMIC_ACQUIRE);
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
    pthread_mutex_t *rp = mutex_real(mutex);
    if ((uintptr_t)rp > 0x10000u) {
        if (fast_lock(rp)) return 0;
        const int rc = pthread_mutex_lock(rp);
        return rc == EDEADLK ? EDEADLK_BIONIC : rc;
    }
    int rc = _mutex_t_static_init(mutex, NULL);
    if (rc) return rc;
    rc = pthread_mutex_lock(mutex->real_ptr);
    return rc == EDEADLK ? EDEADLK_BIONIC : rc;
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
    pthread_mutex_t *real = mutex_real(mutex);
    /* Recursive/error-check static initializers are nonzero small integers,
     * not native pthread pointers. Reject an unowned unlock without following
     * 0x4000/0x8000 into unmapped memory. */
    if ((uintptr_t)real <= 0x10000u) return EINVAL;
    if (fast_unlock(real)) return 0;
    return pthread_mutex_unlock(real);
}

int pthread_join_soloader(pthread_t thread, void **value_ptr)
{
    const int rc = pthread_join(thread, value_ptr);
    return rc == EDEADLK ? EDEADLK_BIONIC : rc;
}

int pthread_cond_init_soloader(pthread_cond_t_bionic *cond,
                               const pthread_condattr_t *attr)
{
    if (!cond) return EINVAL;

    return _cond_t_static_init(cond, attr);
}

/* pte can retain its kernel list mutex on an unsuccessful destroy.
 * Kernel ownership checks make release by a non-owner a no-op. */
extern SceUID pte_cond_list_lock __attribute__((weak));
int pthread_cond_destroy_soloader(pthread_cond_t_bionic *cond)
{
    if (!cond) return 0;
    PTHR_LOCK
    pthread_cond_t *real=__atomic_load_n(&cond->real_ptr,__ATOMIC_ACQUIRE);
    if(!registered_live(cond,real)) { PTHR_UNLOCK return 0; }
    int ret=pthread_cond_destroy(real);
    if(ret && &pte_cond_list_lock)(void)sceKernelUnlockMutex(pte_cond_list_lock,1);
    /* EBUSY still belongs to the caller. A later storage reuse will be
     * recognized by registered_live, even if the owner skipped its retry. */
    if(!ret) {
        remove_object_nl(object_slot(cond,0));
        __atomic_store_n(&cond->real_ptr,NULL,__ATOMIC_RELEASE);
        free(real);
    }
    PTHR_UNLOCK
    return ret;
}

int pthread_cond_signal_soloader(pthread_cond_t_bionic *cond)
{
    if (!cond) return EINVAL;
    pthread_cond_t *real_cond = __atomic_load_n(&cond->real_ptr, __ATOMIC_ACQUIRE);
    if ((uintptr_t)real_cond > 0x10000u) return pthread_cond_signal(real_cond);
    int rc = _cond_t_static_init(cond, NULL);
    if (rc) return rc;
    return pthread_cond_signal(cond->real_ptr);
}

int pthread_cond_timedwait_soloader(pthread_cond_t_bionic *cond, pthread_mutex_t_bionic *mutex, struct timespec *abstime)
{
    if (!cond || !mutex) return EINVAL;
    if (!((uintptr_t)__atomic_load_n(&cond->real_ptr, __ATOMIC_ACQUIRE) > 0x10000u &&
          (uintptr_t)__atomic_load_n(&mutex->real_ptr, __ATOMIC_ACQUIRE) > 0x10000u)) {
        int rc = _cond_t_static_init(cond, NULL);
        if (rc) return rc;
        rc = _mutex_t_static_init(mutex, NULL);
        if (rc) return rc;
    }
    /* pthread returns the error itself; __errno_soloader cannot translate it.
     * Newlib timeout116 must be Android timeout110 for retry/deadline logic. */
    const int rc = pthread_cond_timedwait(cond->real_ptr, mutex->real_ptr, abstime);
    return rc == ETIMEDOUT ? ETIMEDOUT_BIONIC : rc;
}


int pthread_cond_wait_soloader(pthread_cond_t_bionic *cond, pthread_mutex_t_bionic *mutex)
{
    if (!cond || !mutex) return EINVAL;
    if (!((uintptr_t)__atomic_load_n(&cond->real_ptr, __ATOMIC_ACQUIRE) > 0x10000u &&
          (uintptr_t)__atomic_load_n(&mutex->real_ptr, __ATOMIC_ACQUIRE) > 0x10000u)) {
        int rc = _cond_t_static_init(cond, NULL);
        if (rc) return rc;
        rc = _mutex_t_static_init(mutex, NULL);
        if (rc) return rc;
    }
    return pthread_cond_wait(cond->real_ptr, mutex->real_ptr);
}

int pthread_cond_broadcast_soloader(pthread_cond_t_bionic *cond)
{
    if (!cond) return EINVAL;
    pthread_cond_t *real_cond = __atomic_load_n(&cond->real_ptr, __ATOMIC_ACQUIRE);
    if ((uintptr_t)real_cond > 0x10000u) return pthread_cond_broadcast(real_cond);
    int rc = _cond_t_static_init(cond, NULL);
    if (rc) return rc;
    return pthread_cond_broadcast(cond->real_ptr);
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
    if (!attr || (state != 0 && state != 1)) return EINVAL;
    int rc = _attr_t_static_init(attr);
    if (rc) return rc;
    state = !state; // pthread-embedded has JOINABLE/DETACHED swapped compared to BIONIC...
    return pthread_attr_setdetachstate(attr->real_ptr, state);
}

int pthread_attr_setstacksize_soloader(pthread_attr_t_bionic *attr, size_t stacksize) {
    if (!attr) return EINVAL;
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
        sceKernelDelayThread(1000);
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

    return 0;
}

int sem_destroy_soloader(int * uid) {
    if (!uid || *uid < 0) { errno = EINVAL; return -1; }
    if (sceKernelDeleteSema(*uid) < 0) { errno = EINVAL; return -1; }
    *uid = -1;
    return 0;
}

int sem_getvalue_soloader (int * uid, int * sval) {
    if (!uid || !sval) {
        errno = EINVAL;
        return -1;
    }

    SceKernelSemaInfo info;
    info.size = sizeof(SceKernelSemaInfo);

    if (sceKernelGetSemaInfo(*uid, &info) < 0) { errno = EINVAL; return -1; }
    *sval = info.currentCount;
    return 0;
}

int sem_init_soloader (int * uid, int pshared, unsigned int value) {
    if (!uid || value > INT32_MAX) { errno = EINVAL; return -1; }
    if (pshared) { errno = ENOSYS; return -1; }
    int result = sceKernelCreateSema("sema", 0, (int) value, INT32_MAX, NULL);
    if (result < 0) { errno = ENOMEM; return -1; }
    *uid = result;
    return 0;
}

int sem_post_soloader (int * uid) {
    if (!uid || *uid < 0) { errno = EINVAL; return -1; }
    int result = sceKernelSignalSema(*uid, 1);
    if (result < 0) {
        errno = (unsigned)result == (unsigned)SCE_KERNEL_ERROR_SEMA_OVF ? EOVERFLOW : EINVAL;
        return -1;
    }
    return 0;
}

int sem_timedwait_soloader (int * uid, const struct timespec * abstime) {
    if (!uid) {
        errno = EINVAL;
        return -1;
    }

    /* POSIX permits an immediately available token even with an expired
     * deadline. Polling avoids the old unconditional 1 ms wait first. */
    int polled = sceKernelPollSema(*uid, 1);
    if (polled >= 0)
        return 0;
    if ((unsigned)polled != (unsigned)SCE_KERNEL_ERROR_SEMA_ZERO) {
        errno = EINVAL;
        return -1;
    }
    if (!abstime || abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000L) {
        errno = EINVAL;
        return -1;
    }

    const int64_t deadline_us = (int64_t)abstime->tv_sec * 1000000LL +
                                (abstime->tv_nsec + 999L) / 1000L;
    for (;;) {
        struct timeval now;
        if (gettimeofday(&now, NULL) < 0) return -1;
        const int64_t remaining = deadline_us -
            ((int64_t)now.tv_sec * 1000000LL + now.tv_usec);
        if (remaining <= 0) { errno = ETIMEDOUT; return -1; }
        /* Vita's relative timeout is 32-bit; a longer absolute deadline must
         * be handled in chunks rather than reported expired after one chunk. */
        unsigned timeout = remaining > UINT32_MAX ? UINT32_MAX : (unsigned)remaining;
        int rc = sceKernelWaitSema(*uid, 1, &timeout);
        if (rc >= 0) return 0;
        if ((unsigned)rc != (unsigned)SCE_KERNEL_ERROR_WAIT_TIMEOUT) {
            errno = ((unsigned)rc == (unsigned)SCE_KERNEL_ERROR_WAIT_CANCEL) ? EINTR : EINVAL;
            return -1;
        }
    }
}

int sem_trywait_soloader (int * uid) {
    if (!uid) {
        errno = EINVAL;
        return -1;
    }

    int result = sceKernelPollSema(*uid, 1);
    if (result < 0) {
        errno = (unsigned)result == (unsigned)SCE_KERNEL_ERROR_SEMA_ZERO ? EAGAIN : EINVAL;
        return -1;
    }

    return 0;
}

int sem_wait_soloader (int * uid) {
    if (!uid) {
        errno = EINVAL;
        return -1;
    }

    int result = sceKernelWaitSema(*uid, 1, NULL);
    if (result < 0) {
        errno = (unsigned)result == (unsigned)SCE_KERNEL_ERROR_WAIT_CANCEL ? EINTR : EINVAL;
        return -1;
    }

    return 0;
}
