/* Large groups of characters.
 *
 * Measured on a Vita in the episode 5 town square (about 20 characters, 45 ms a
 * frame): the game thread is 98% busy, the job workers about 5%, and running
 * the GPU at a quarter of its clock does not change the frame time at all. So
 * the cost is game-thread CPU work. This file moves or removes the parts of it
 * that do not have to be there:
 *
 *  POSE   Characters are posed one after another inside the draw loop. A
 *         SkeletonInstance remembers the frame it was last posed for and
 *         returns at once if asked again, so the independent ones are posed
 *         up front on spare cores and the native loop finds them done.
 *  TLS    Every FastBuffer/TempBuffer looks up the engine's thread storage
 *         through pthread_getspecific, which walks a list here.
 *  SLERP  Four libm calls per quaternion.
 *  CHORE  The per-frame key loop waits for memory several times per entry.
 */
#include "utils/save_pages.h"
#include "utils/crowd_perf.h"
#include "utils/late_close.h"
#include "utils/skin_fast.h"
#include "utils/light_fast.h"
#include "utils/config.h"
#include "utils/logger.h"
#include "reimpl/pthr.h"

#include <kubridge/kubridge.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <stddef.h>
#include <stdio.h>
#include <math.h>
#include <psp2/io/dirent.h>
#include <psp2/io/stat.h>

extern uintptr_t so_alloc_arena(so_module *, uintptr_t, uintptr_t, size_t);
extern void *sceKernelGetTLSAddr(int key);

#define SOFTFP __attribute__((pcs("aapcs")))
#define FIELD(p, off, type) (*(type *)((uintptr_t)(p) + (off)))

static so_module *engine;
static volatile unsigned enabled;
extern volatile int g_mcsm_fast_locks; /* reimpl/pthr.c */
extern atomic_uint mcsm_asset_reads_failed; /* reimpl/io.c */
#ifdef DEBUG_SOLOADER
extern volatile int g_mcsm_eye_mode, g_mcsm_no_outline;
static volatile int eyes_pending;
#endif
void mcsm_crowd_perf_select(unsigned flags) { enabled = flags; g_mcsm_fast_locks = (flags & CROWD_LOCKS) != 0; 
#ifdef DEBUG_SOLOADER
    /* Bit 21: a report; bits 18-20 then say which one and those parts keep running. */
    const unsigned report = flags & (1u << 21), shared = CROWD_LIGHTS | CROWD_DETAIL | CROWD_UNSEEN;
    g_mcsm_eye_mode = report ? (int)(flags >> 15) & 56 : 0;
    if (report) flags |= shared;
    enabled = flags & (shared | 32767u | CROWD_SKINFAST | CROWD_SPLIT | CROWD_NAMES | CROWD_GCPACE | CROWD_SKINLOW | CROWD_FARLINE | CROWD_SPEC | CROWD_LOCATE |
                                                                        CROWD_ACTIVE | CROWD_TRAIL | CROWD_GCONCE | CROWD_ROUTINES);
    if (report && !g_mcsm_eye_mode) eyes_pending = 1;
#endif
}

static inline uintptr_t thread_pointer(void) {
    uintptr_t v;
    __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(v));
    return v;
}

/* ---- patch helpers ------------------------------------------------------ */

static uintptr_t symbol_at(const char *name, uintptr_t offset, const uint32_t *words, unsigned count) {
    const uintptr_t p = so_symbol(engine, name);
    if (!p || p - engine->text_base != offset || !so_text_range_valid(engine, p, count * 4u) ||
        memcmp((const void *)p, words, count * 4u)) {
        _log_print(LT_WARN, "CROWD: %s does not match; native code kept", name);
        return 0;
    }
    return p;
}
static void write_code(uintptr_t at, const uint32_t *words, unsigned count) {
    kuKernelCpuUnrestrictedMemcpy((void *)at, words, count * 4u);
    kuKernelFlushCaches((void *)at, count * 4u);
}
/* Redirect one `bl target` through an 8-byte island. */
static int redirect_call(uintptr_t site, uintptr_t target, void *function) {
    const uint32_t expected = 0xeb000000u | (((uint32_t)(target - site - 8u) >> 2) & 0xffffffu);
    if (!so_text_range_valid(engine, site, 4) || *(const uint32_t *)site != expected) return 0;
    const uintptr_t island = so_alloc_arena(engine, 0, site, 8);
    const intptr_t delta = (intptr_t)island - (intptr_t)site - 8;
    if (!island || (island & 3u) || delta < -33554432 || delta > 33554428) return 0;
    const uint32_t jump[2] = { 0xe51ff004u, (uint32_t)(uintptr_t)function };
    write_code(island, jump, 2);
    const uint32_t branch = 0xeb000000u | (((uint32_t)delta >> 2) & 0xffffffu);
    write_code(site, &branch, 1);
    return 1;
}
/* Keep a callable original for a function whose first two instructions do not
 * depend on their address, then point the function at its replacement. */
static void *replace_function(uintptr_t function, void *replacement) {
    const uint32_t code[4] = { ((const uint32_t *)function)[0], ((const uint32_t *)function)[1],
                               0xe51ff004u, (uint32_t)(function + 8u) };
    const uintptr_t original = so_alloc_arena(engine, 0, function, sizeof(code));
    if (!original || (original & 3u)) return NULL;
    write_code(original, code, 4);
    (void)hook_addr(function, (uintptr_t)replacement);
    kuKernelFlushCaches((void *)function, 8);
    return (void *)original;
}

/* ---- thread storage ----------------------------------------------------- */

/* Two kernel TLS words next to each other: the pointer and a check value, so a
 * slot written by anything else is never mistaken for ours. The C library uses
 * 0x89. Whether a new thread starts with clear words is not documented, so
 * mcsm_thread_storage_reset() clears them wherever a thread starts. */
#define TLS_SLOT 0x90
#define TLS_CHECK 0x4d43534du
static uintptr_t tls_offset;
/* The engine shuts its thread system down once during startup and initialises
 * it again, which drops every thread's storage. The check word changes with it,
 * and nothing is answered from a slot while the engine is uninitialised. */
static volatile uint32_t tls_epoch = TLS_CHECK;
static const volatile uint8_t *tls_initialized;
static const void *tls_main_storage;
static pthread_key_t *tls_key;
static void *(*tls_allocate)(void);
static void (*thread_initialize)(void);

static void tls_store(void *value) {
    if (tls_offset && (uintptr_t)sceKernelGetTLSAddr(TLS_SLOT) == thread_pointer() + tls_offset) {
        uint32_t *slot = (uint32_t *)(thread_pointer() + tls_offset);
        slot[0] = (uint32_t)(uintptr_t)value;
        slot[1] = value ? (uint32_t)(uintptr_t)value ^ tls_epoch : 0;
    }
}
void mcsm_thread_storage_reset(void) { tls_store(NULL); }
int mcsm_setspecific(pthread_key_t key, const void *value) {
    const int rc = pthread_setspecific(key, value);
    if (tls_key && key == *tls_key) {
        if (value == tls_main_storage) tls_epoch += 0x10000u;
        tls_store(rc ? NULL : (void *)value);
    }
    return rc;
}
__attribute__((noinline)) static void *tls_lookup(void) {
    void *value = pthread_getspecific(*tls_key);
    if (!value) {
        value = tls_allocate();
        pthread_setspecific(*tls_key, value);
    }
    tls_store(value);
    return value;
}
static inline void *tls_get(void) {
    if (enabled & CROWD_TLS) {
        const uint32_t *slot = (const uint32_t *)(thread_pointer() + tls_offset);
        const uint32_t value = slot[0];
        if (value && slot[1] == (value ^ tls_epoch) && *tls_initialized) return (void *)(uintptr_t)value;
    }
    return tls_lookup();
}
static void *tls_platform_get(void) { return tls_get(); }
static void *tls_thread_get(void) {
    if (enabled & CROWD_TLS) {
        const uint32_t *slot = (const uint32_t *)(thread_pointer() + tls_offset);
        const uint32_t value = slot[0];
        if (value && slot[1] == (value ^ tls_epoch) && *tls_initialized) return (void *)(uintptr_t)value;
    }
    thread_initialize();
    return tls_lookup();
}
static int install_tls(void) {
    static const uint32_t platform[] = { 0xe92d4038u, 0xe59f5034u, 0xe08f5005u, 0xe5950000u };
    static const uint32_t thread[] = { 0xe92d4008u };
    const uintptr_t get = symbol_at("_ZN6Thread23PlatformGetLocalStorageEv", 0x5a0bf4u, platform, 4);
    const uintptr_t outer = symbol_at("_ZN6Thread15GetLocalStorageEv", 0xc7dc10u, thread, 1);
    const uintptr_t allocate = so_symbol(engine, "_ZN6Thread29_AllocateExternalLocalStorageEv");
    const uintptr_t initialize = so_symbol(engine, "_ZN6Thread10InitializeEv");
    static const uint32_t start[] = { 0xe92d4070u };
    if (!symbol_at("_ZN6Thread10InitializeEv", 0xc7d940u, start, 1)) return 0;
    if (!get || !outer || allocate - engine->text_base != 0xc7d768u ||
        initialize - engine->text_base != 0xc7d940u) return 0;
    tls_key = (pthread_key_t *)(get + 0x10u + *(const uint32_t *)(get + 0x40u));
    tls_allocate = (void *(*)(void))allocate;
    thread_initialize = (void (*)(void))initialize;
    tls_initialized = *(const volatile uint8_t **)(initialize + 0x10u + *(const uint32_t *)(initialize + 0x1a0u));
    tls_main_storage = (const void *)(initialize + 0x24u + *(const uint32_t *)(initialize + 0x1a4u));
    tls_offset = (uintptr_t)sceKernelGetTLSAddr(TLS_SLOT) - thread_pointer();
    if ((uintptr_t)sceKernelGetTLSAddr(TLS_SLOT + 1) != thread_pointer() + tls_offset + 4u) return 0;
    (void)hook_addr(get, (uintptr_t)tls_platform_get);
    kuKernelFlushCaches((void *)get, 8);
    (void)hook_addr(outer, (uintptr_t)tls_thread_get);
    kuKernelFlushCaches((void *)outer, 8);
    return 1;
}

/* ---- slerp -------------------------------------------------------------- */

/* The native routine with acosf and three sinf calls replaced by polynomials
 * good to about 4e-7 over the range it uses them in (0 <= dot < 0.9995). */
static inline float fast_acos(float x) {
    float p = 0.0022531957f;
    p = p * x - 0.0110174110f; p = p * x + 0.0267544687f; p = p * x - 0.0487268008f;
    p = p * x + 0.0887378305f; p = p * x - 0.2145837396f; p = p * x + 1.5707961321f;
    return p * sqrtf(1.0f - x);
}
static inline float fast_sin(float x) {
    const float y = x * x;
    float p = 2.6051068e-06f;
    p = p * y - 1.9809021e-04f; p = p * y + 8.3330503e-03f; p = p * y - 1.6666658e-01f;
    p = p * y + 0.9999999957f;
    return p * x;
}
static SOFTFP void (*slerp_native)(float *, const float *, const float *, float);
static SOFTFP void slerp_fast(float *out, const float *a, const float *b, float t) {
    if (!(enabled & CROWD_SLERP)) { slerp_native(out, a, b, t); return; }
    const float ax = a[0], ay = a[1], az = a[2], aw = a[3];
    const float bx = b[0], by = b[1], bz = b[2], bw = b[3];
    float dot = ax * bx + ay * by + az * bz + aw * bw, sign = 1.0f;
    if (dot < 0.0f) { dot = -dot; sign = -1.0f; }
    float wa = 1.0f - t, wb = t;
    if (dot < 0.9995f) {
        const float angle = fast_acos(dot);
        const float scale = 1.0f / sqrtf(1.0f - dot * dot);
        wa = fast_sin((1.0f - t) * angle) * scale;
        wb = fast_sin(t * angle) * scale;
    }
    wb *= sign;
    out[0] = ax * wa + bx * wb; out[1] = ay * wa + by * wb;
    out[2] = az * wa + bz * wb; out[3] = aw * wa + bw * wb;
}
static int install_slerp(void) {
    static const uint32_t words[] = { 0xe92d4010u, 0xe1a04000u, 0xed2d8b0cu };
    const uintptr_t p = symbol_at("_Z16Quaternion_SlerpR10QuaternionRKS_S2_f", 0xa809d8u, words, 3);
    if (!p) return 0;
    slerp_native = (SOFTFP void (*)(float *, const float *, const float *, float))replace_function(p, (void *)slerp_fast);
    return slerp_native != NULL;
}

/* ---- material specular numbers ----------------------------------------- */

/* T3EffectMaterialUtil::GetSpecularParams(out, power) writes three floats that
 * depend on `power` alone, found by iterations that call pow() up to six hundred
 * times. Every material of every mesh a scene sets up asks, with a handful of
 * distinct powers. The answer is remembered by the exact bits of `power`; the
 * engine computes each one once, so the numbers are its own. */
enum { SPEC_SLOTS = 64 };
typedef struct { volatile uint32_t key; float out[3]; } SpecSlot;
static SpecSlot spec_cache[SPEC_SLOTS];
static SOFTFP void (*spec_native)(float *, float);
static atomic_flag spec_writing = ATOMIC_FLAG_INIT;
#ifdef DEBUG_SOLOADER
static volatile unsigned spec_hits, spec_misses, spec_checked, spec_bad;
#endif
static SOFTFP void spec_params(float *out, float power) {
    uint32_t bits;
    memcpy(&bits, &power, 4);
    const uint32_t key = bits + 1u;   /* 0 = empty; the one NaN this skips is never cached */
    if (!(enabled & CROWD_SPEC) || !key) { spec_native(out, power); return; }
    SpecSlot *slot = &spec_cache[(bits * 0x9e3779b1u) >> 26];
    const uint32_t before = __atomic_load_n(&slot->key, __ATOMIC_ACQUIRE);
    if (before == key) {
        const float a = slot->out[0], b = slot->out[1], c = slot->out[2];
        __atomic_thread_fence(__ATOMIC_ACQUIRE);   /* the numbers first, then the key again */
        if (__atomic_load_n(&slot->key, __ATOMIC_ACQUIRE) == key) {
#ifdef DEBUG_SOLOADER
            __atomic_add_fetch(&spec_hits, 1u, __ATOMIC_RELAXED);
            if (__atomic_add_fetch(&spec_checked, 1u, __ATOMIC_RELAXED) <= 256u) {
                float want[3];
                spec_native(want, power);
                if (memcmp(want, (const float[3]){ a, b, c }, sizeof(want))) {
                    __atomic_add_fetch(&spec_bad, 1u, __ATOMIC_RELAXED);
                    out[0] = want[0]; out[1] = want[1]; out[2] = want[2];
                    return;
                }
            }
#endif
            out[0] = a; out[1] = b; out[2] = c;
            return;
        }
    }
    float made[3];
    spec_native(made, power);
#ifdef DEBUG_SOLOADER
    __atomic_add_fetch(&spec_misses, 1u, __ATOMIC_RELAXED);
#endif
    out[0] = made[0]; out[1] = made[1]; out[2] = made[2];
    /* Empty the slot, fill it, then name it: a reader sees either the old key,
     * no key, or the new key with its own numbers. One writer at a time: two
     * powers sharing a slot could otherwise leave one's key on the other's
     * numbers for good. A second writer just does not remember its result. */
    if (atomic_flag_test_and_set_explicit(&spec_writing, memory_order_acquire)) return;
    __atomic_store_n(&slot->key, 0u, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    slot->out[0] = made[0]; slot->out[1] = made[1]; slot->out[2] = made[2];
    __atomic_store_n(&slot->key, key, __ATOMIC_RELEASE);
    atomic_flag_clear_explicit(&spec_writing, memory_order_release);
}
static int install_spec(void) {
    /* push {r4-r9,sl,lr}; vmov s15,r1: neither depends on its address. */
    static const uint32_t words[] = { 0xe92d47f0u, 0xee071a90u, 0xed2d8b10u };
    const uintptr_t p = symbol_at("_ZN20T3EffectMaterialUtil17GetSpecularParamsER24T3MaterialSpecularParamsf", 0xb2cb68u, words, 3);
    if (!p) return 0;
    spec_native = (SOFTFP void (*)(float *, float))replace_function(p, (void *)spec_params);
    return spec_native != NULL;
}
#ifdef DEBUG_SOLOADER
void mcsm_spec_report(void) {
    if (spec_hits || spec_misses)
        _log_print(LT_INFO, "SPEC: material specular numbers: %u remembered, %u computed, %u of %u checked differ",
                   spec_hits, spec_misses, spec_bad, spec_checked < 256u ? spec_checked : 256u);
}
#endif

/* ---- chore keys --------------------------------------------------------- */

typedef SOFTFP void (*ComputeFn)(void *, void *, void *, float, const void *);
typedef SOFTFP void (*ControllerFn)(void *, float);
static SOFTFP void (*chore_native)(void *, float, int);
static ControllerFn chore_set[3]; /* time percent, contribution, additive mix */
static uintptr_t float_keys_compute, float_keys_thunk;
static const float *const *chore_contribution;

enum { CHORE_AHEAD = 8 };
#ifdef DEBUG_SOLOADER
/* How much of the chore work repeats last frame's answer. */
static unsigned chore_calls, chore_nodes, chore_same, chore_keyed, chore_part, chore_frame, chore_frames;
static const volatile uint32_t *frame_number;
#define CHORE_NOTE(x) (x)
#else
#define CHORE_NOTE(x) ((void)0)
#endif
/* The times around the current one for which every value of a chore gives the
 * same answer: each one sits on its only key, before its first key or at or
 * after its last. */
typedef struct { float lo, hi; int constant; } ChoreRange;
/* The values of a chore that are between two keys, as list nodes with the
 * list's number in the low bits. While the time stays inside the range, only
 * these can give a new answer: the others sit on their key. */
enum { CHORE_ACTIVE = 16, CHORE_ALL = 255 };
typedef struct { uint32_t count; uintptr_t node[CHORE_ACTIVE]; } ChoreActive;
/* What chore_list learns for it; `usable` ends when a value is of another type
 * (it may read what the value before it left behind) or there are too many. */
typedef struct { ChoreActive *to; uintptr_t controller[CHORE_ACTIVE]; unsigned n, first, usable; } ChoreLearn;
static void chore_learn(ChoreLearn *l, uintptr_t node, uintptr_t controller, unsigned kind, int fixed, int plain) {
    if (!l->usable) return;
    if (fixed) {
        /* Two values on one controller: the last one counts, so a fixed one
         * behind an active one has to be set every time. */
        for (unsigned i = l->first; i < l->n; ++i) if (l->controller[i] == controller) l->usable = 0;
        return;
    }
    if (!plain || l->n == CHORE_ACTIVE || (node & 3u)) { l->usable = 0; return; }
    l->controller[l->n] = controller;
    l->to->node[l->n++] = node | kind;
}
/* The answer of KeyframedValue<float>::ComputeValue for the simple cases: one
 * key, before the first, after the last, a step, and a straight line between
 * two keys. Returns 0 for the rest (curves, mixed or unsorted values), which
 * the engine computes. `sits`: the answer is a first, last or only key. */
enum { SITS_FIRST = 1, SITS_LAST = 2, SITS_ONLY = 3, BETWEEN = 4 };
static inline int chore_value(uintptr_t v, float time, float *out) {
    const int keys = FIELD(v, 40, int);
    if (keys <= 0 || (FIELD(v, 24, uint32_t) & 0x18000u)) return 0;
    const uintptr_t first = FIELD(v, 48, uintptr_t), last = first + (unsigned)(keys - 1) * 20u;
    if (keys == 1) { *out = FIELD(first, 16, float); return SITS_ONLY; }
    if (FIELD(first, 0, float) > time) { *out = FIELD(first, 16, float); return SITS_FIRST; }
    if (time >= FIELD(last, 0, float)) { *out = FIELD(last, 16, float); return SITS_LAST; }
    unsigned a = 0, b = (unsigned)keys - 1u;
    while (b - a > 1u) {
        const unsigned mid = (a + b) >> 1;
        if (time >= FIELD(first + mid * 20u, 0, float)) a = mid; else b = mid;
    }
    const uintptr_t from = first + a * 20u, to = first + b * 20u;
    const uint32_t leaves = FIELD(from, 12, uint32_t), arrives = FIELD(to, 12, uint32_t);
    if (leaves == 1u) { *out = FIELD(from, 16, float); return BETWEEN; }
    if (leaves != 2u || arrives - 1u > 1u) return 0;
    const float start = FIELD(from, 16, float);
    const float along = (time - FIELD(from, 0, float)) * FIELD(from, 4, float);
    *out = start + along * (FIELD(to, 16, float) - start);
    return BETWEEN;
}
/* PlaybackController::SetTimePercent, SetContribution and SetAdditiveMix for a
 * controller nothing hangs on, or whose value is already there. With children
 * or mixers to tell, or a time that wraps, the engine's own function does it. */
static inline void chore_put(uintptr_t c, unsigned kind, float value) {
    const uint32_t flags = FIELD(c, 44, uint32_t);
    if (kind == 0) {
        const float length = FIELD(c, 60, float), at = value * length;
        if (length > 0.0f && at >= 0.0f && at <= length) {
            const int own = (flags & 128u) || FIELD(c, 24, float) == at;
            if (own || !FIELD(c, 132, uintptr_t)) {
                FIELD(c, 64, float) = at;
                if (!own) FIELD(c, 24, float) = at;
                return;
            }
        }
    } else if (kind == 1) {
        if (flags & 0x200000u) { FIELD(c, 72, float) = value; return; }
        const uintptr_t parent = FIELD(c, 128, uintptr_t);
        const float all = parent ? value * FIELD(parent, 28, float) : value;
        if (FIELD(c, 28, float) == all) { FIELD(c, 72, float) = value; return; }
        if (!FIELD(c, 132, uintptr_t) && !(flags & 0x1000000u)) {
            FIELD(c, 72, float) = value; FIELD(c, 28, float) = all;
            return;
        }
    } else {
        if (FIELD(c, 76, float) == value) return;
        if (!FIELD(c, 160, uintptr_t)) { FIELD(c, 76, float) = value; return; }
    }
    chore_set[kind]((void *)c, value);
}
static void chore_list(uintptr_t node, float time, float result[4], unsigned kind, ChoreRange *range, ChoreLearn *learn) {
    learn->first = learn->n;
    const float *contribution = *chore_contribution;
    while (node) {
        uintptr_t controller[CHORE_AHEAD], value[CHORE_AHEAD], at[CHORE_AHEAD];
        unsigned n = 0;
        do {
            at[n] = node;
            controller[n] = FIELD(node, 8, uintptr_t);
            value[n] = FIELD(node, 12, uintptr_t);
            node = FIELD(node, 4, uintptr_t);
            __builtin_prefetch((const void *)value[n]);
            __builtin_prefetch((const void *)(value[n] + 48u));
            __builtin_prefetch((const void *)(controller[n] + 60u), 1);
            ++n;
        } while (node && n < CHORE_AHEAD);
        uintptr_t compute[CHORE_AHEAD], keyed[CHORE_AHEAD]; /* keyed: the plain float keys behind a value, if that is what it is */
        for (unsigned i = 0; i < n; ++i) {
            compute[i] = FIELD(FIELD(value[i], 0, uintptr_t), 36, uintptr_t);
            keyed[i] = compute[i] == float_keys_compute ? value[i] : float_keys_thunk && compute[i] == float_keys_thunk ? value[i] - 8u : 0;
            if (!keyed[i]) continue;
            const int keys = FIELD(keyed[i], 40, int);
            const uintptr_t first = FIELD(keyed[i], 48, uintptr_t);
            if (keys <= 0) continue;
            __builtin_prefetch((const void *)first);
            __builtin_prefetch((const void *)(first + (unsigned)(keys - 1) * 20u));
        }
        for (unsigned i = 0; i < n; ++i) {
            const int how = keyed[i] ? chore_value(keyed[i], time, result) : 0;
            const int fixed = how && how != BETWEEN;
            /* An engine curve is as plain as a line: same function, same inputs. */
            const int plain = how || (keyed[i] && FIELD(keyed[i], 40, int) > 0 && !(FIELD(keyed[i], 24, uint32_t) & 0x18000u));
            if (how == SITS_FIRST) { const float t = FIELD(FIELD(keyed[i], 48, uintptr_t), 0, float); if (t < range->hi) range->hi = t; }
            else if (how == SITS_LAST) {
                const float t = FIELD(FIELD(keyed[i], 48, uintptr_t) + (unsigned)(FIELD(keyed[i], 40, int) - 1) * 20u, 0, float);
                if (t > range->lo) range->lo = t;
            }
            if (how) result[2] = *contribution;
            CHORE_NOTE(++chore_nodes); CHORE_NOTE(chore_keyed += (unsigned)fixed);
            chore_learn(learn, at[i], controller[i], kind, fixed, plain);
            if (!fixed) range->constant = 0;
            if (!how) ((ComputeFn)compute[i])((void *)value[i], result, NULL, time, contribution);
            chore_put(controller[i], kind, kind == 2 ? 1.0f - result[0] : result[0]);
        }
    }
}
/* A chore that is paused or held sets every controller to the value it set
 * last frame. Its child controllers never advance on their own (Advance
 * returns for eChildController) and every setter keeps an equal value, so
 * that repeat changes nothing. The three lists are part of the key, so a new
 * instance is never mistaken for an old one: the destructor drops its entry
 * (the engine's pools hand a freed block straight back out), and all three
 * words of each list are part of the key, so a value added later counts.
 * 38% of 670 updates a frame in a busy Episode 7 scene. */
typedef struct { uintptr_t self; uint32_t lists[9]; float time; ChoreRange range; ChoreActive active; } ChoreHeld;
/* Only the values between keys. All are plain float keys, the same function the
 * full walk calls for them. */
static void chore_active(const ChoreActive *a, float time) {
    float result[4] __attribute__((aligned(16))) = { 0.0f, 0.0f, 0.0f, 1.0f };
    const float *contribution = *chore_contribution;
    uintptr_t controller[CHORE_ACTIVE], value[CHORE_ACTIVE];
    const unsigned n = a->count;
    for (unsigned i = 0; i < n; ++i) __builtin_prefetch((const void *)a->node[i]);
    for (unsigned i = 0; i < n; ++i) {
        const uintptr_t node = a->node[i] & ~(uintptr_t)3u;
        controller[i] = FIELD(node, 8, uintptr_t); value[i] = FIELD(node, 12, uintptr_t);
        __builtin_prefetch((const void *)value[i]);
        __builtin_prefetch((const void *)(value[i] + 48u));
        __builtin_prefetch((const void *)(controller[i] + 60u), 1);
    }
    for (unsigned i = 0; i < n; ++i) {
        const unsigned kind = a->node[i] & 3u;
        const uintptr_t compute = FIELD(FIELD(value[i], 0, uintptr_t), 36, uintptr_t);
        const uintptr_t keyed = compute == float_keys_compute ? value[i] : float_keys_thunk && compute == float_keys_thunk ? value[i] - 8u : 0;
        if (!keyed || !chore_value(keyed, time, result))
            ((ComputeFn)compute)((void *)value[i], result, NULL, time, contribution);
        chore_put(controller[i], kind, kind == 2 ? 1.0f - result[0] : result[0]);
    }
}
static ChoreHeld chore_held[2048];
/* While characters are posed on several cores, look-at chores come here from
 * all of them. A chore belongs to one core for that time, its entry may not:
 * two chores can share one. So then nobody is put out of an entry. A chore uses
 * its own, or an empty one, or does without. */
static volatile int posing;               /* spare cores are at work */
static ChoreHeld *chore_entry(ChoreHeld *held, uintptr_t self, ChoreHeld *without) {
    if (!posing || held->self == self) return held;
    uintptr_t empty = 0;
    if (__atomic_compare_exchange_n(&held->self, &empty, self, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return held;
    return without;
}
static void (*chore_destroy_native)(void *);
static ChoreHeld *chore_slot(const void *self) { return &chore_held[(unsigned)(((uintptr_t)self >> 3) * 0x9e3779b1u) >> 21]; }
static void chore_destroy(void *self) {
    ChoreHeld *held = chore_slot(self);
    if (held->self == (uintptr_t)self) held->self = 0;
    chore_destroy_native(self);
}
static SOFTFP void chore_set_time(void *self, float time, int unused) {
    if (!(enabled & CROWD_CHORE)) { chore_native(self, time, unused); return; }
    const uint32_t *lists = (const uint32_t *)((uintptr_t)self + 32u);
    ChoreHeld *held = chore_slot(self);
    int known = (enabled & CROWD_HOLD) && chore_destroy_native && held->self == (uintptr_t)self;
    if (known) {
        uint32_t other = 0;
        for (unsigned i = 0; i < 9; ++i) other |= held->lists[i] ^ lists[i];
        known = !other;
    }
    const int inside = known && time >= held->range.lo && time < held->range.hi;
    if (known && (held->time == time || (inside && held->range.constant))) {
#ifdef DEBUG_SOLOADER
        ++chore_calls; ++chore_same;
#endif
        return;
    }
    if (inside && (enabled & CROWD_ACTIVE) && held->active.count <= CHORE_ACTIVE) {
#ifdef DEBUG_SOLOADER
        ++chore_calls; ++chore_part;
#endif
        held->time = time;
        chore_active(&held->active, time);
        return;
    }
    ChoreHeld without;
    held = chore_entry(held, (uintptr_t)self, &without);
    held->self = (uintptr_t)self; held->time = time;
    for (unsigned i = 0; i < 9; ++i) held->lists[i] = lists[i];
    float result[4] __attribute__((aligned(16))) = { 0.0f, 0.0f, 0.0f, 1.0f };
#ifdef DEBUG_SOLOADER
    {
        const unsigned now = frame_number ? *frame_number : 0u;
        if (now != chore_frame) {
            chore_frame = now;
            if (++chore_frames == 300) {
                _log_print(LT_INFO, "CROWD: chores per frame: calls=%u held=%u part=%u values=%u values_from_one_key=%u",
                           chore_calls / 300u, chore_same / 300u, chore_part / 300u, chore_nodes / 300u, chore_keyed / 300u);
                chore_calls = chore_nodes = chore_same = chore_part = chore_keyed = chore_frames = 0;
            }
        }
        ++chore_calls;
    }
#endif
    ChoreRange range = { -__builtin_inff(), __builtin_inff(), 1 };
    ChoreLearn learn;
    learn.to = &held->active; learn.n = 0; learn.usable = 1;
    if (lists[0]) chore_list(lists[0], time, result, 0, &range, &learn);
    if (lists[3]) chore_list(lists[3], time, result, 1, &range, &learn);
    if (lists[6]) chore_list(lists[6], time, result, 2, &range, &learn);
    held->range = range;
    held->active.count = learn.usable ? learn.n : CHORE_ALL;
}
__attribute__((noinline)) static int install_chore(void) {
    static const uint32_t words[] = { 0xe92d43f0u, 0xe1a09000u, 0xed2d8b02u, 0xe1a07001u };
    static const uint32_t keys[] = { 0xe92d40f0u, 0xe1a06001u };
    const uintptr_t p = symbol_at("_ZN14ChoreAgentInst14SetCurrentTimeEfb", 0x97c1d8u, words, 4);
    const uintptr_t k = symbol_at("_ZN14KeyframedValueIfE12ComputeValueEPvP18PlaybackControllerfPKf", 0x5bb5acu, keys, 2);
    const uintptr_t a = so_symbol(engine, "_ZN18PlaybackController14SetTimePercentEf");
    const uintptr_t b = so_symbol(engine, "_ZN18PlaybackController15SetContributionEf");
    const uintptr_t c = so_symbol(engine, "_ZN18PlaybackController14SetAdditiveMixEf");
    static const uint32_t initial[4] = { 0, 0, 0, 0x3f800000u };
    if (!p || !k || a - engine->text_base != 0xcecab0u || b - engine->text_base != 0xcec9b4u ||
        c - engine->text_base != 0xcec868u || memcmp((const void *)(p + 0x138u), initial, 16)) return 0;
    /* The same GOT entry the native loop loads: the default contribution. */
    const uintptr_t got = p + 0x30u + *(const uint32_t *)(p + 0x148u);
    chore_contribution = (const float *const *)(got + *(const uint32_t *)(p + 0x14cu));
    chore_set[0] = (ControllerFn)a; chore_set[1] = (ControllerFn)b; chore_set[2] = (ControllerFn)c;
    float_keys_compute = k;
    const uintptr_t thunk = so_symbol(engine, "_ZThn8_N14KeyframedValueIfE12ComputeValueEPvP18PlaybackControllerfPKf");
    /* sub r0, r0, #8 and a jump to the function above */
    if (thunk && ((const uint32_t *)thunk)[0] == 0xe2400008u &&
        ((const uint32_t *)thunk)[1] == (0xea000000u | (((uint32_t)(k - thunk - 12u) >> 2) & 0xffffffu))) float_keys_thunk = thunk;
    chore_native = (SOFTFP void (*)(void *, float, int))replace_function(p, (void *)chore_set_time);
    /* Without the destructor hook nothing is held. */
    static const uint32_t destroy[] = { 0xe5901020u, 0xe92d41f0u, 0xe3510000u };
    const uintptr_t d = symbol_at("_ZN14ChoreAgentInstD2Ev", 0x97f6e4u, destroy, 3);
    if (chore_native && d) chore_destroy_native = (void (*)(void *))replace_function(d, (void *)chore_destroy);
    return chore_native != NULL;
}

/* ---- disk cache --------------------------------------------------------- */

/* DataStreamCacheManager::Update looks for "<DiskCache>/" every frame while it
 * has none, and that search walks every resource location under a lock. The
 * Android platform never creates one (TTPlatform::CreateDiskCacheLocation
 * returns null and nothing overrides it), so the search is asked once and
 * then every 64th frame, in case something ever does. */
static void (*disk_cache_find)(void *);
static void disk_cache_initialize(void *manager) {
    static unsigned calls;
    if (!(calls++ & 63u)) disk_cache_find(manager);
}
static int install_disk_cache(void) {
    static const uint32_t words[] = { 0xe5903000u, 0xe92d41f0u, 0xe3530000u };
    const uintptr_t update = symbol_at("_ZN22DataStreamCacheManager6UpdateEv", 0xb8c460u, words, 3);
    const uintptr_t find = so_symbol(engine, "_ZN22DataStreamCacheManager24_InitializeCacheLocationEv");
    if (!update || !find || find - engine->text_base != 0xb8bb40u) return 0;
    disk_cache_find = (void (*)(void *))find;
    return redirect_call(update + 0x1d4u, find, (void *)disk_cache_initialize);
}

/* ---- poses -------------------------------------------------------------- */

enum { POSE_MAX = 128, POSE_HELPERS = 2, CLAIMS = 2048, LIGHTS = 512 };
static void (*pose_update)(void *, int, int);
static void (*scratch_initialize)(int);
static void (*pose_mesh_update)(void *, void *, int, int);
static void *(*pose_destroy)(void *);
static void *(*agent_transform)(void *);
static void *(*agent_skeleton)(void *, const void *, int);
static const void *const *skeleton_symbol;
static const volatile uint32_t *frame_number;
static uintptr_t compute_clip, compute_mixer, compute_lookat, compute_animated, compute_node_mixer;
/* Values of a single extra node that only read their own keys. */
static uintptr_t compute_node_keys, compute_node_packed;

static void *posed[2][POSE_MAX];          /* characters drawn this frame / last frame */
static unsigned posed_count[2], posed_side;
static uint32_t posed_frame, prepared_frame;

static struct { void *skeleton; unsigned next; } tasks[POSE_MAX]; /* next: 0 ends a group */
static unsigned groups[POSE_MAX];
/* One word holds both the number of tasks and the next one, so a helper that
 * wakes late can never pair an old position with a new list. */
static atomic_uint task_next, task_done;
static SceUID task_wake = -1;
static int helpers;                       /* 0 not started, >0 running, <0 unavailable */
static atomic_int helpers_ready;
static uint32_t helper_fpscr;

static struct { uintptr_t object; unsigned owner; uint32_t frame; } claims[CLAIMS];
static void *late_lights[LIGHTS];
static atomic_uint late_light_count;
static void (*light_set_dirty)(void *, int);

#ifdef DEBUG_SOLOADER
static struct { unsigned frames, seen, parallel, groups, why[8], prepare_us, run_us, wait_us, by_helpers; } stat;
#define STAT(x) (x)
#else
#define STAT(x) ((void)0)
#endif
enum { WHY_STATE, WHY_IK, WHY_PARENT, WHY_LOOKAT, WHY_VALUE, WHY_SHARED, WHY_LOADING };

/* ---- look-at ------------------------------------------------------------
 * Nearly everybody in a crowd looks at somebody. Where to look depends on the
 * other characters, and is worked out by two calls. The game thread makes them
 * before anyone moves and the pose code picks up the answers; what is left of
 * a look-at then only concerns its own character. */
enum { LOOKS = 192 };
static struct { uintptr_t settings, instance; float value[8]; int result; } looks[LOOKS];
static unsigned look_count;
static struct { uintptr_t settings, instance; uint8_t animated; } pending[LOOKS];
static unsigned pending_count;
static atomic_uint look_missed;
static void (*look_transform)(float *, uintptr_t, uintptr_t *);
static int (*look_weights)(uintptr_t, uintptr_t *, float *, float *);
static uintptr_t (*look_instance)(uintptr_t, const void *, int);
static const void *look_symbol;
static int (*preference_bool)(const void *, const void *, uint8_t *, int);
static void *const *preferences;
static const void *idle_symbol;

static int look_find(uintptr_t settings, uintptr_t instance) {
    for (unsigned i = 0; i < look_count; ++i)
        if (looks[i].settings == settings && looks[i].instance == instance) return (int)i;
    atomic_fetch_add_explicit(&look_missed, 1, memory_order_relaxed);
    return -1;
}
static void look_transform_call(float *out, uintptr_t settings, uintptr_t *instance) {
    const int i = posing ? look_find(settings, *instance) : -1;
    if (i < 0) look_transform(out, settings, instance);
    else memcpy(out, looks[i].value, sizeof(looks[i].value));
}
static int look_weights_call(uintptr_t settings, uintptr_t *instance, float *x, float *y) {
    const int i = posing ? look_find(settings, *instance) : -1;
    if (i < 0) return look_weights(settings, instance, x, y);
    *x = looks[i].value[0]; *y = looks[i].value[1];
    return looks[i].result;
}
/* The "idle look-at" preference copies the pose into the character's own walk
 * state. Read it once per frame; the property lookup is not made to be shared. */
static uint8_t idle_look;
static int idle_look_found;
static int preference_call(const void *set, const void *symbol, uint8_t *out, int mode) {
    if (!posing) return preference_bool(set, symbol, out, mode);
    *out = idle_look;
    return idle_look_found;
}
static int look_possible(void) {
    const uintptr_t info = (uintptr_t)*preferences;
    idle_look = 0; idle_look_found = 0;
    if (!compute_lookat) return 0;
    if (!info) return 1;
    if (!FIELD(info, 28, uintptr_t)) return 0;
    idle_look_found = preference_bool((const void *)FIELD(info, 28, uintptr_t), idle_symbol, &idle_look, 1);
    return 1;
}
/* One plain look-at often serves a whole crowd, and remembers in itself which
 * bone it resolved for the last skeleton. Early posing works on a copy. */
static SOFTFP void (*look_native)(void *, void *, void *, float, const void *);
static SOFTFP void look_compute_call(void *self, void *out, void *controller, float time, const void *contribution) {
    uint32_t copy[16] __attribute__((aligned(8)));
    if (posing) { memcpy(copy, self, sizeof(copy)); self = copy; }
    look_native(self, out, controller, time, contribution);
}
static void look_compute(void) {
    for (unsigned i = 0; i < pending_count; ++i) {
        const uintptr_t settings = pending[i].settings;
        uintptr_t instance = pending[i].instance;
        unsigned known = 0;
        while (known < look_count && (looks[known].settings != settings || looks[known].instance != instance)) ++known;
        if (known < look_count) continue;
        if (pending[i].animated)
            looks[look_count].result = look_weights(settings, &instance, &looks[look_count].value[0], &looks[look_count].value[1]);
        else {
            float out[8] __attribute__((aligned(16)));
            look_transform(out, settings, &instance);
            memcpy(looks[look_count].value, out, sizeof(out));
        }
        looks[look_count].settings = settings; looks[look_count].instance = pending[i].instance;
        ++look_count;
    }
}

/* Lights are the only listeners whose reaction to a moving bone reaches shared
 * data. Remember them while the spare cores run; the game thread reports them. */
static void light_moved(void *light) {
    FIELD(light, 175, uint8_t) = 1;
    if (posing) {
        const unsigned i = atomic_fetch_add_explicit(&late_light_count, 1, memory_order_relaxed);
        if (i < LIGHTS) late_lights[i] = light;
        return;
    }
    light_set_dirty(light, 2);
}

/* Characters the draw loop wanted a full pose for. Only these are posed early
 * next frame; one that leaves the picture drops out after a single frame. */
static struct { void *skeleton; uint32_t frame; } wanted[256];
static void remember(void *skeleton) {
    const uint32_t frame = *frame_number;
    if (frame != posed_frame) {
        posed_side ^= 1u;
        posed_count[posed_side] = 0;
        posed_frame = frame;
    }
    unsigned h = (unsigned)(((uintptr_t)skeleton >> 4) * 2654435761u) >> 24;
    while (wanted[h].frame == frame) {
        if (wanted[h].skeleton == skeleton) return;
        h = (h + 1u) & 255u;
    }
    if (posed_count[posed_side] == POSE_MAX) return;
    wanted[h].skeleton = skeleton; wanted[h].frame = frame;
    posed[posed_side][posed_count[posed_side]++] = skeleton;
}
/* Scripted scenes drive many characters with one playback controller. Mixing
 * flips a flag on it around every clip, and the decoder keeps its state for a
 * clip in a list that hangs off it. Each further character gets a shadow: a
 * fresh copy of the settings every frame, with a decode list of its own that
 * lives exactly as long as the real controller. */
enum { SHADOWS = 256, SWAPS = 512, CONTROLLER_BYTES = 168 };
typedef struct { uint8_t body[CONTROLLER_BYTES]; uintptr_t controller; void *skeleton; } Shadow;
static Shadow shadows[SHADOWS] __attribute__((aligned(16)));
static unsigned shadow_count;
static struct { uintptr_t entry, real, shadow; } swaps[SWAPS];
static unsigned swap_count;
static void (*shadow_free_contexts)(void *);
static void *(*controller_destroy)(void *);

static void shadow_release(Shadow *s) {
    shadow_free_contexts(s->body);
    memset(s, 0, sizeof(*s));
    --shadow_count;
}
static void *controller_forget(void *controller) {
    for (unsigned i = 0; shadow_count && i < SHADOWS; ++i)
        if (shadows[i].controller == (uintptr_t)controller) shadow_release(&shadows[i]);
    return controller_destroy(controller);
}
static Shadow *shadow_of(uintptr_t controller, void *skeleton) {
    const unsigned h = (unsigned)(((controller >> 4) ^ ((uintptr_t)skeleton >> 2)) * 2654435761u) >> 24;
    Shadow *empty = NULL;
    for (unsigned i = 0; i < 16; ++i) {
        Shadow *s = &shadows[(h + i) & (SHADOWS - 1u)];
        if (s->controller == controller && s->skeleton == skeleton) return s;
        if (!s->controller && !empty) empty = s;
    }
    if (empty) { empty->controller = controller; empty->skeleton = skeleton; ++shadow_count; }
    return empty;
}
static void *pose_forget(void *skeleton) {
    for (unsigned i = 0; shadow_count && i < SHADOWS; ++i)
        if (shadows[i].skeleton == skeleton && shadows[i].controller) shadow_release(&shadows[i]);
    for (unsigned s = 0; s < 2; ++s)
        for (unsigned i = 0; i < posed_count[s]; ++i)
            if (posed[s][i] == skeleton) posed[s][i] = NULL;
    return pose_destroy(skeleton);
}

/* Evaluation writes to the controllers and mixers it passes through (decode
 * state, flags, sort order), and characters in a scripted scene share them.
 * Characters that touch a common one are joined into a group; a group is posed
 * by one core, in order, as the engine would. */
static uint8_t joined[POSE_MAX];
static unsigned group_of(unsigned i) {
    while (joined[i] != i) i = joined[i] = joined[joined[i]];
    return i;
}
#ifdef DEBUG_SOLOADER
static unsigned join_count[8];
#endif
enum { BY_MIXER, BY_CONTROLLER, BY_LOOK, BY_CHORE, BY_CLIP, BY_AXIS, BY_INSTANCE, BY_HOST };
static int claim(uintptr_t object, unsigned who, uint32_t frame, unsigned kind) {
    (void)kind;
    if (!object) return 0;
    unsigned h = (unsigned)((object >> 4) * 2654435761u) >> 21;
    for (unsigned tries = 0; tries < 32; ++tries, h = (h + 1u) & (CLAIMS - 1u)) {
        if (claims[h].frame != frame) {
            claims[h].frame = frame; claims[h].object = object; claims[h].owner = who;
            return 1;
        }
        if (claims[h].object == object) {
            const unsigned a = group_of(who), b = group_of(claims[h].owner);
            if (a != b) STAT(join_count[kind]++);
            if (a < b) joined[b] = (uint8_t)a; else joined[a] = (uint8_t)b;
            return 1;
        }
    }
    return 0;
}
/* A controller somebody else already uses: evaluate this entry through a shadow. */
static int claim_controller(uintptr_t entry, void *skeleton, unsigned who, uint32_t frame, int can_shadow) {
    const uintptr_t controller = FIELD(entry, 20, uintptr_t);
    if (can_shadow && shadow_free_contexts && controller) {
        unsigned h = (unsigned)((controller >> 4) * 2654435761u) >> 21;
        for (unsigned tries = 0; tries < 32 && claims[h].frame == frame; ++tries, h = (h + 1u) & (CLAIMS - 1u)) {
            if (claims[h].object != controller) continue;
            Shadow *s;
            if (group_of(claims[h].owner) == group_of(who) || swap_count == SWAPS || !(s = shadow_of(controller, skeleton))) break;
            memcpy(s->body, (const void *)controller, 4);
            memcpy(s->body + 16, (const void *)(controller + 16u), CONTROLLER_BYTES - 16);
            swaps[swap_count].entry = entry; swaps[swap_count].real = controller;
            swaps[swap_count++].shadow = (uintptr_t)s->body;
            return 1;
        }
    }
    return claim(controller, who, frame, BY_CONTROLLER);
}
static void *checking; /* character being looked at */
/* Only clip decoding and plain mixing are independent of other characters.
 * Anything else (look-at, eyes, compound or scripted poses) stays in order. */
static int entries_independent(uintptr_t e, unsigned who, uint32_t frame, unsigned depth);
#ifdef DEBUG_SOLOADER
/* What keeps characters on the game thread, once per cause. */
static void reject_note(const char *what, uintptr_t detail) {
    static uintptr_t known[24]; static unsigned n;
    for (unsigned i = 0; i < n; ++i) if (known[i] == detail) return;
    if (n == 24) return;
    known[n++] = detail;
    _log_print(LT_INFO, "CROWD: kept in order: %s %X", what, (unsigned)detail);
}
#else
#define reject_note(...) ((void)0)
#endif
static int looking; /* look-ats may be posed early this frame */
/* A look-at moves the clips of its own small chores. */
static int chore_independent(uintptr_t chore, unsigned who, uint32_t frame) {
    if (!chore) return 1;
    if (!claim(chore, who, frame, BY_CHORE)) { reject_note("look chore: shared", 10); return 0; }
    for (unsigned list = 32; list <= 56; list += 12)
        for (uintptr_t n = FIELD(chore, list, uintptr_t); n; n = FIELD(n, 4, uintptr_t)) {
            const uintptr_t value = FIELD(n, 12, uintptr_t);
            /* Unsorted keys get sorted in the shared animation on first use. */
            if (!value) { reject_note("look clip: empty", 7); return 0; }
            const uintptr_t compute = FIELD(FIELD(value, 0, uintptr_t), 36, uintptr_t);
            /* The same keys, reached through their second base eight bytes in. */
            const int second = float_keys_thunk && compute == float_keys_thunk;
            if (compute != float_keys_compute && !second) { reject_note("look clip: value type", compute - engine->text_base); return 0; }
            if (FIELD(second ? value - 8u : value, 24, uint32_t) & 0x8000u) { reject_note("look clip: unsorted", 8); return 0; }
            if (!claim(FIELD(n, 8, uintptr_t), who, frame, BY_CLIP)) { reject_note("look clip: shared", 9); return 0; }
        }
    return 1;
}
static int look_independent(uintptr_t value, uintptr_t controller, int animated, unsigned who, uint32_t frame) {
    if (!looking || !controller || pending_count == LOOKS || (animated && !claim(value, who, frame, BY_LOOK))) { reject_note("look: off", looking ? 1 : 2); return 0; }
    const uintptr_t settings = FIELD(value, animated ? 60 : 28, uintptr_t);
    const uintptr_t instance = look_instance(controller, look_symbol, 0);
    if (!settings || !instance) { reject_note("look: instance", instance ? 3 : 4); return 0; }
    if (animated) {
        const uintptr_t x = FIELD(value, 64, uintptr_t), y = FIELD(value, 68, uintptr_t);
        if (!x && !y) return 1;
        if ((x && !claim(x, who, frame, BY_AXIS)) || (y && !claim(y, who, frame, BY_AXIS)) ||
            !chore_independent(FIELD(value, 72, uintptr_t), who, frame) ||
            !chore_independent(FIELD(value, 76, uintptr_t), who, frame)) { reject_note("look: chores", 5); return 0; }
    }
    if (!claim(instance, who, frame, BY_INSTANCE)) return 0;
    if (idle_look) {
        const uintptr_t host = FIELD(instance, 12, uintptr_t);
        if (!host || !claim(FIELD(host, 0, uintptr_t), who, frame, BY_HOST)) { reject_note("look: host", 6); return 0; }
    }
    pending[pending_count].settings = settings; pending[pending_count].instance = instance;
    pending[pending_count++].animated = (uint8_t)animated;
    return 1;
}
static int independent(uintptr_t mixer, unsigned who, uint32_t frame, unsigned depth) {
    if (!claim(mixer, who, frame, BY_MIXER)) return WHY_SHARED;
    int why = entries_independent(FIELD(mixer, 36, uintptr_t), who, frame, depth);
    /* Marked for sorting: evaluation first takes in the waiting entries. */
    if (why < 0 && (FIELD(mixer, 16, uint32_t) & 0x8000u))
        why = entries_independent(FIELD(mixer, 24, uintptr_t), who, frame, depth);
    return why;
}
static int entries_independent(uintptr_t e, unsigned who, uint32_t frame, unsigned depth) {
    for (; e; e = FIELD(e, 4, uintptr_t)) {
        const uintptr_t value = FIELD(e, 24, uintptr_t), map = FIELD(e, 28, uintptr_t);
        if (!value) return WHY_STATE;
        const uintptr_t compute = FIELD(FIELD(value, 0, uintptr_t), 36, uintptr_t);
        if (map && !FIELD(map, 28, uintptr_t)) return WHY_LOADING;
        const int animated = compute == compute_animated;
        if ((animated || compute == compute_lookat) &&
            !look_independent(value, FIELD(e, 20, uintptr_t), animated, who, frame)) return WHY_LOOKAT;
        if (animated || compute == compute_mixer || compute == compute_node_mixer) {
            if (depth >= 3) return WHY_VALUE;
            const int why = independent(value, who, frame, depth + 1);
            if (why >= 0) return why;
        } else if (compute == compute_node_keys) {
            if (FIELD(value, 24, uint32_t) & 0x8000u) return WHY_VALUE;
        } else if (compute != compute_clip && compute != compute_lookat && compute != compute_node_packed) {
            reject_note("value", compute - engine->text_base);
            return WHY_VALUE;
        }
        /* Packed keys of a single node decode inside the shared clip itself. */
        if (compute == compute_node_packed && !claim(value, who, frame, BY_CLIP)) return WHY_SHARED;
        /* A look-at finds its own state through the real controller. Nested
         * mixers ignore the one they are given; only the flag is touched. */
        if (!claim_controller(e, checking, who, frame, !animated && compute != compute_lookat)) return WHY_SHARED;
    }
    return -1;
}
static int classify(void *skeleton, unsigned who, uint32_t frame) {
    const uintptr_t agent = FIELD(skeleton, 8, uintptr_t), mixer = FIELD(skeleton, 64, uintptr_t);
    checking = skeleton;
    const uintptr_t info = FIELD(skeleton, 16, uintptr_t);
    if (!agent || !mixer || !info) return WHY_STATE;
    if (FIELD(skeleton, 72, uintptr_t)) return WHY_IK;
    if (!FIELD(info, 28, uintptr_t)) return WHY_LOADING;
    const uintptr_t node = FIELD(agent, 56, uintptr_t);
    if (!node) return WHY_STATE;
    const uintptr_t parent = FIELD(node, 104, uintptr_t);
    const uintptr_t owner = parent ? FIELD(parent, 100, uintptr_t) : 0;
    if (owner && agent_skeleton((void *)FIELD(owner, 56, uintptr_t), *skeleton_symbol, 0)) return WHY_PARENT;
    /* Nodes added for heads, eyes and held items have mixers of their own. */
    for (uintptr_t extra = FIELD(skeleton, 44, uintptr_t); extra; extra = FIELD(extra, 248, uintptr_t)) {
        const uintptr_t own = FIELD(extra, 280, uintptr_t);
        if (!own) continue;
        if (FIELD(FIELD(own, 0, uintptr_t), 36, uintptr_t) != compute_node_mixer) {
            reject_note("node", FIELD(FIELD(own, 0, uintptr_t), 36, uintptr_t) - engine->text_base);
            return WHY_VALUE;
        }
        const int why = independent(own, who, frame, 0);
        if (why >= 0) return why;
    }
    return independent(mixer, who, frame, 0);
}

static unsigned run_tasks(void) {
    unsigned ran = 0;
    for (;;) {
        const unsigned word = atomic_fetch_add_explicit(&task_next, 1, memory_order_acquire);
        const unsigned i = word & 0xffffu;
        if (i >= word >> 16) return ran;
        for (unsigned t = groups[i]; t; t = tasks[t - 1u].next) {
            pose_update(tasks[t - 1u].skeleton, 0, 0);
            ++ran;
        }
        atomic_fetch_add_explicit(&task_done, 1, memory_order_release);
    }
}
static void *pose_helper(void *arg) {
    (void)arg;
    __asm__ volatile("vmsr fpscr, %0" : : "r"(helper_fpscr));
    /* Engine threads start with storage and a scratch buffer of their own; the
     * game thread's is 1 MB too. Without one every pose allocation fails. */
    void *storage = tls_thread_get();
    if (!storage) return NULL;
    scratch_initialize(0x100000);
    if (!FIELD(storage, 2088, uintptr_t)) return NULL;
    atomic_fetch_add_explicit(&helpers_ready, 1, memory_order_release);
    for (;;) {
        if (sceKernelWaitSema(task_wake, 1, NULL) < 0) return NULL;
        const unsigned ran = run_tasks();
        (void)ran;
    }
}
static void start_helpers(void) {
    helpers = -1;
    task_wake = sceKernelCreateSema("mcsm_pose", 0, 0, 0x7fff, NULL);
    if (task_wake < 0) return;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(helper_fpscr));
    int started = 0;
    for (int i = 0; i < POSE_HELPERS; ++i) {
        pthread_t thread;
        if (pthread_create_soloader(&thread, NULL, pose_helper, NULL) == 0) ++started;
    }
    if (started) helpers = started;
    _log_print(LT_INFO, "CROWD: %d pose helpers started", started);
}

#ifdef DEBUG_SOLOADER
static unsigned slept_us;
#endif
/* Meshes listed for skinning whose bones are still to be read out of a pose. The
 * helpers must not write poses then; each is posed when it is needed, in order. */
static unsigned palettes_open;
static void pose_crowd(uint32_t frame) {
    if (palettes_open) return;
    const unsigned side = posed_frame == frame ? posed_side ^ 1u : posed_side;
    const unsigned count = posed_count[side];
    if (count < 4) return;
    if (!helpers) start_helpers();
    const int ready = atomic_load_explicit(&helpers_ready, memory_order_acquire);
    if (ready <= 0) return;
    const uint64_t t0 = sceKernelGetProcessTimeWide(); (void)t0;
    unsigned n = 0, group_count = 0;
    pending_count = look_count = swap_count = 0;
    looking = look_possible();
    uint8_t list[POSE_MAX];
    for (unsigned i = 0; i < count; ++i) {
        joined[i] = (uint8_t)i;
        void *s = posed[side][i];
        if (!s || FIELD(s, 80, uint32_t) == frame) continue;
        const unsigned before = pending_count;
        const int why = classify(s, i, frame);
        STAT(stat.seen++);
        if (why >= 0) { pending_count = before; STAT(stat.why[why]++); continue; }
        list[n++] = (uint8_t)i;
    }
    if (n < 2) return;
    unsigned last[POSE_MAX];
    memset(last, 0, count * sizeof(last[0]));
    for (unsigned i = 0; i < n; ++i) {
        void *s = posed[side][list[i]];
        const unsigned g = group_of(list[i]);
        tasks[i].skeleton = s; tasks[i].next = 0;
        if (last[g]) tasks[last[g] - 1u].next = i + 1u;
        else groups[group_count++] = i + 1u;
        last[g] = i + 1u;
    }
    if (group_count < 2) return;
    look_compute();
    /* Resolve the shared part of the hierarchy here: from now on the spare
     * cores only write to their own character and what it carries. */
    for (unsigned i = 0; i < n; ++i) (void)agent_transform((void *)FIELD(tasks[i].skeleton, 8, uintptr_t));
    STAT(stat.groups += group_count);
    const uint64_t t1 = sceKernelGetProcessTimeWide(); (void)t1;
    atomic_store_explicit(&task_done, 0, memory_order_relaxed);
    atomic_store_explicit(&late_light_count, 0, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    for (unsigned i = 0; i < swap_count; ++i) FIELD(swaps[i].entry, 20, uintptr_t) = swaps[i].shadow;
    posing = 1;
    atomic_store_explicit(&task_next, group_count << 16, memory_order_release);
    const int wake = (int)group_count - 1 < ready ? (int)group_count - 1 : ready;
    (void)sceKernelSignalSema(task_wake, wake);
    const unsigned mine = run_tasks(); (void)mine;
    const uint64_t t2 = sceKernelGetProcessTimeWide(); (void)t2;
    /* Only tasks a helper has already taken can be outstanding. */
    for (unsigned spin = 0; atomic_load_explicit(&task_done, memory_order_acquire) < group_count; ++spin) {
        if (spin < 4096) __asm__ volatile("yield");
        else { sceKernelDelayThread(30); STAT(slept_us += 45u); }
    }
    posing = 0;
    for (unsigned i = swap_count; i--;) FIELD(swaps[i].entry, 20, uintptr_t) = swaps[i].real;
    unsigned lights = atomic_load_explicit(&late_light_count, memory_order_relaxed);
    if (lights > LIGHTS) lights = LIGHTS;
    for (unsigned i = 0; i < lights; ++i) {
        /* A bone can move several times while posing: once is enough for its light. */
        unsigned k = 0;
        while (late_lights[k] != late_lights[i]) ++k;
        if (k == i) light_set_dirty(late_lights[i], 2);
    }
#ifdef DEBUG_SOLOADER
    const uint64_t t3 = sceKernelGetProcessTimeWide();
    stat.parallel += n; stat.by_helpers += n - mine;
    stat.prepare_us += (unsigned)(t1 - t0); stat.run_us += (unsigned)(t2 - t1); stat.wait_us += (unsigned)(t3 - t2);
#endif
}

#ifdef DEBUG_SOLOADER
/* Compare two settings inside moving scenes: they take turns every 16 frames
 * and the game thread's own CPU time is added up for each. */
static volatile unsigned compare_a, compare_b;
static volatile int compare_on; /* a mask may have its highest bit set */
static struct { uint64_t cpu, wall; unsigned frames; } side[2];
#ifdef DEBUG_SOLOADER
/* Diagnostics: what the engine's memory manager believes. On Android the budget
 * comes from /proc/meminfo (35% of MemTotal or MemFree-128MB, whichever is
 * larger) and the usage is AndroidHeap's own count plus the estimated size of
 * every texture and buffer. Below 10% free the cache unloads anything unused
 * for 30 frames and, every 5 s, forces a full Lua collection. The count is
 * updated without a lock by AllocAligned and Free (0x5894c0, 0x589360). */
static atomic_uint unload_low, unload_idle;
static int (*unload_real)(void *);
static uint64_t (*heap_size_q)(int), (*heap_free_q)(int);
/* The cache's only unload call (_IncrementalManageMemory+0x2d0, game thread). */
static int unload_counted(void *info) {
    const uint64_t size = heap_size_q(-1), left = heap_free_q(-1);
    atomic_fetch_add_explicit(left < size * 15u / 100u ? &unload_low : &unload_idle, 1u, memory_order_relaxed);
    return unload_real(info);
}
static void install_unload_count(void) {
    const uintptr_t base = engine->text_base;
    if (so_symbol(engine, "_ZN16HandleObjectInfo6UnloadEv") - base != 0x965118u ||
        so_symbol(engine, "_ZN11ObjCacheMgr11GetHeapSizeE8HeapType") - base != 0x968ce0u ||
        so_symbol(engine, "_ZN11ObjCacheMgr11GetHeapFreeE8HeapType") - base != 0x968d50u) return;
    unload_real = (int (*)(void *))(base + 0x965118u);
    heap_size_q = (uint64_t (*)(int))(base + 0x968ce0u);
    heap_free_q = (uint64_t (*)(int))(base + 0x968d50u);
    if (!redirect_call(base + 0x96bd84u, base + 0x965118u, (void *)unload_counted)) unload_real = NULL;
}
/* Live: tune/N_budget-MB sets the engine's memory budget (diagnostics only). */
void mcsm_engine_budget_mb(int mb) {
    if (!engine || mb < 64 || mb > 220) return;
    if (so_symbol(engine, "_ZN11AndroidHeap11GetHeapSizeEv") - engine->text_base != 0x5893b0u) return;
    *(volatile uint32_t *)(engine->text_base + 0x103f068u) = (uint32_t)mb << 20;
    _log_print(LT_INFO, "ENGINEMEM: budget set to %d MB", mb);
}
void mcsm_engine_memory_report(void) {
    if (!engine) return;
    const uintptr_t base = engine->text_base;
    typedef uint64_t (*HeapQuery)(int);
    static HeapQuery allocated;
    static int checked;
    if (!checked) {
        checked = 1;
        const uintptr_t a = so_symbol(engine, "_ZN11ObjCacheMgr16GetHeapAllocatedE8HeapType");
        const uintptr_t s = so_symbol(engine, "_ZN11AndroidHeap11GetHeapSizeEv");
        const uintptr_t n = so_symbol(engine, "_ZN11AndroidHeap20GetNumAllocatedBytesEv");
        if (a - base == 0x968d04u && s - base == 0x5893b0u && n - base == 0x589390u) allocated = (HeapQuery)a;
        else l_warn("ENGINEMEM: engine layout differs, not reading");
    }
    if (!allocated) return;
    const uint64_t budget = *(const volatile uint64_t *)(base + 0x103f068u);
    const uint64_t counted = *(const volatile uint64_t *)(base + 0x103f070u);
    const uint32_t total = (uint32_t)allocated(-1);
    const uint32_t vram = total - (uint32_t)counted;
    const unsigned pct = budget ? (unsigned)((uint64_t)total * 100u / budget) : 0u;
    l_info("ENGINEMEM: budget=%uKB counted=%uKB (64-bit %08X%08X) + textures/buffers=%uKB = %u%% of budget%s",
           (unsigned)(budget / 1024u), (unsigned)((uint32_t)counted / 1024u), (unsigned)(counted >> 32), (unsigned)counted,
           vram / 1024u, pct, pct >= 90u ? " | ★ engine is in low-memory mode: unloads anything unused for 30 frames, forces Lua GC every 5 s" : "");
    l_info("ENGINEMEM: cache unloads since last report: %u because free < 15%% of budget, %u past their preload time%s",
           atomic_exchange(&unload_low, 0u), atomic_exchange(&unload_idle, 0u), unload_real ? "" : " (counter not installed)");
    mcsm_spec_report();
}
#endif

void mcsm_crowd_perf_compare(unsigned a, unsigned b) {
    compare_on = 0;
    memset(side, 0, sizeof(side));
    compare_b = b; compare_a = a; compare_on = a != ~0u; /* cmpa-4294967295: off */
}
__attribute__((noinline)) static void compare_turn(unsigned waited) {
    static uint64_t last_cpu, last_wall; static unsigned turn;
    if (!compare_on) { last_wall = 0; return; }
    SceKernelThreadInfo info; info.size = sizeof(info);
    if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) < 0) return;
    const uint64_t cpu = *(const uint64_t *)&info.runClocks, wall = sceKernelGetProcessTimeWide();
    const unsigned which = (turn >> 4) & 1u, at = turn & 15u;
    /* The first frames after a change still contain the other setting. */
    if (last_wall && at > 2 && wall - last_wall < 150000u) {
        side[which].cpu += cpu - last_cpu + waited; side[which].wall += wall - last_wall; ++side[which].frames;
    }
    last_cpu = cpu; last_wall = wall;
    ++turn;
    enabled = (turn >> 4) & 1u ? compare_b : compare_a;
    g_mcsm_fast_locks = (enabled & CROWD_LOCKS) != 0;
    if (!(turn % 320u) && side[0].frames && side[1].frames)
        _log_print(LT_INFO, "COMPARE: flags %u: cpu=%uus frame=%uus (%u) | flags %u: cpu=%uus frame=%uus (%u)",
            compare_a, (unsigned)(side[0].cpu / side[0].frames), (unsigned)(side[0].wall / side[0].frames), side[0].frames,
            compare_b, (unsigned)(side[1].cpu / side[1].frames), (unsigned)(side[1].wall / side[1].frames), side[1].frames);
}
#endif
/* The first character the draw loop reaches each frame: simulation is over and
 * the camera is set, so every pose is now final. */
#ifdef DEBUG_SOLOADER
/* tune "crowd-<parts + 2097152>": where the eyes of everybody in the picture are,
 * next to where the artists put them. */
static void eyes_report(void) {
    static const struct { uint64_t id; const char *name; } joints[] = {
        { 0x65d5ebe568bb61abull, "head" }, { 0x421c9fdeb783c8fcull, "eye_l" }, { 0x7a958e3966711554ull, "eye_r" }, { 0xbac69b30b7c577b6ull, "brow_l" } };
    for (unsigned i = 0; i < 256; ++i) {
        const uintptr_t s = *frame_number - wanted[i].frame < 3u ? (uintptr_t)wanted[i].skeleton : 0, agent = s ? FIELD(s, 8, uintptr_t) : 0;
        if (!agent || !FIELD(agent, 40, uintptr_t)) continue;
        _log_print(LT_INFO, "EYES: %s", (const char *)FIELD(agent, 40, uintptr_t));
        for (unsigned k = 0; k < FIELD(s, 28, uint32_t); ++k) {
            const uintptr_t n = FIELD(s, 36, uintptr_t) + k * 256u;
            for (unsigned j = 0; j < 4; ++j) {
                if (FIELD(n, 128, uint64_t) != joints[j].id) continue;
                const float *f = (const float *)n;
                _log_print(LT_INFO, "EYES:   %s rest %.4f %.4f %.4f now %.4f %.4f %.4f turn %.3f %.3f %.3f %.3f scale %.3f %.3f %.3f | %.3f %.3f %.3f flags %X", joints[j].name,
                    f[4], f[5], f[6], f[40], f[41], f[42], f[36], f[37], f[38], f[39], f[16], f[17], f[18], f[20], f[21], f[22], FIELD(n, 96, unsigned));
            }
        }
    }
}
#endif
static void pose_mesh(void *mesh, void *skeleton, int root_only, int force) {
    const uint32_t frame = *frame_number;
    if (frame != prepared_frame) {
        prepared_frame = frame;
#ifdef DEBUG_SOLOADER
        compare_turn(slept_us);
        slept_us = 0;
        if (eyes_pending) { extern volatile int g_mcsm_eye_draws; eyes_pending = 0; eyes_report(); g_mcsm_eye_draws = 90; extern volatile int g_mcsm_logo_draws; g_mcsm_logo_draws = 60; }
#endif
        if (enabled & CROWD_POSE) pose_crowd(frame);
#ifdef DEBUG_SOLOADER
        if (++stat.frames >= 300) {
            _log_print(LT_INFO, "CROWD: per frame x10: seen=%u parallel=%u groups=%u helpers=%u | state=%u ik=%u parent=%u lookat=%u value=%u shared=%u loading=%u looks=%u missed=%u swaps=%u shadows=%u | prepare=%uus run=%uus wait=%uus flags=%u",
                stat.seen / 30u, stat.parallel / 30u, stat.groups / 30u, stat.by_helpers / 30u, stat.why[0] / 30u, stat.why[1] / 30u,
                stat.why[2] / 30u, stat.why[3] / 30u, stat.why[4] / 30u, stat.why[5] / 30u, stat.why[6] / 30u,
                look_count, atomic_load(&look_missed), swap_count, shadow_count,
                stat.prepare_us / 300u, stat.run_us / 300u, stat.wait_us / 300u, enabled);
            _log_print(LT_INFO, "CROWD: joined x10: mixer=%u controller=%u look=%u chore=%u clip=%u axis=%u instance=%u host=%u", join_count[0] / 30u, join_count[1] / 30u,
                join_count[2] / 30u, join_count[3] / 30u, join_count[4] / 30u, join_count[5] / 30u, join_count[6] / 30u, join_count[7] / 30u);
            memset(join_count, 0, sizeof(join_count));
            memset(&stat, 0, sizeof(stat));
        }
#endif
    }
    if (!root_only && skeleton) remember(skeleton);
    pose_mesh_update(mesh, skeleton, root_only, force);
}

static int install_pose(void) {
    static const uint32_t outer[] = { 0xe92d4038u, 0xe1a05000u, 0xe59f4050u, 0xe5903050u };
    static const uint32_t inner[] = { 0xe92d4ff0u, 0xe3a01001u, 0xed2d8b08u, 0xe1a06000u };
    static const uint32_t gone[] = { 0xe92d40f8u, 0xe1a05000u };
    static const uint32_t light[] = { 0xe3a03001u, 0xe3a01002u, 0xe5c030afu };
    const uintptr_t base = engine->text_base;
    const uintptr_t up = symbol_at("_ZN16SkeletonInstance15UpdateAnimationEbb", 0x8da14cu, outer, 4);
    const uintptr_t in = symbol_at("_ZN16SkeletonInstance16_UpdateAnimationEv", 0x8d9cbcu, inner, 4);
    const uintptr_t de = symbol_at("_ZN16SkeletonInstanceD1Ev", 0x8d90d4u, gone, 2);
    const uintptr_t li = symbol_at("_ZN13LightInstance18OnTransformChangedEv", 0x8953e8u, light, 3);
    const uintptr_t mesh = so_symbol(engine, "_ZN17RenderObject_Mesh23UpdateSkeletonAnimationEP16SkeletonInstancebb");
    static const uint32_t scratch[] = { 0xe92d4030u, 0xe24dd00cu, 0xe1a05000u };
    const uintptr_t sc = symbol_at("_ZN6Memory20InitializeTempBufferEi", 0xc7cb04u, scratch, 3);
    const uintptr_t dirty = so_symbol(engine, "_ZN13LightInstance8SetDirtyE14LightDirtyType");
    const uintptr_t world = so_symbol(engine, "_ZNK5Agent17GetWorldTransformEv");
    static const uint32_t control[] = { 0xe92d41f0u, 0xe1a04000u };
    const uintptr_t owned = so_symbol(engine, "_ZN8ObjOwner16FreeOwnedObjectsEv");
    const uintptr_t ended = symbol_at("_ZN18PlaybackControllerD1Ev", 0xcedff4u, control, 2);
    const uintptr_t frame = so_symbol(engine, "_ZN7Metrics9mFrameNumE");
    const uintptr_t clip = so_symbol(engine, "_ZN26CompressedSkeletonPoseKeys12ComputeValueEPvP18PlaybackControllerfPKf");
    const uintptr_t mix = so_symbol(engine, "_ZN14AnimationMixerI12SkeletonPoseE12ComputeValueEPvP18PlaybackControllerfPKf");
    if (!up || !in || !de || !li || !sc || mesh - base != 0xabddd8u || dirty - base != 0x895370u ||
        world - base != 0xb97e04u || frame - base != 0x1099350u || clip - base != 0x917910u ||
        mix - base != 0x90e400u) return 0;
    pose_update = (void (*)(void *, int, int))up;
    scratch_initialize = (void (*)(int))sc;
    pose_mesh_update = (void (*)(void *, void *, int, int))mesh;
    agent_transform = (void *(*)(void *))world;
    /* Both as the native parent check at +0x50 uses them. */
    agent_skeleton = (void *(*)(void *, const void *, int))(base + 0x8794b8u);
    skeleton_symbol = (const void *const *)(in + 0x64u + *(const uint32_t *)(in + 0x488u));
    light_set_dirty = (void (*)(void *, int))dirty;
    frame_number = (const volatile uint32_t *)frame;
    compute_clip = clip; compute_mixer = mix;
    compute_node_mixer = so_symbol(engine, "_ZN14AnimationMixerI9TransformE12ComputeValueEPvP18PlaybackControllerfPKf");
    compute_node_keys = so_symbol(engine, "_ZN14KeyframedValueI9TransformE12ComputeValueEPvP18PlaybackControllerfPKf");
    compute_node_packed = so_symbol(engine, "_ZN23CompressedTransformKeys12ComputeValueEPvP18PlaybackControllerfPKf");
    if (compute_node_mixer - base != 0x5c56ecu || compute_node_keys - base != 0x60b990u ||
        compute_node_packed - base != 0x9197a4u) return 0;
    static const uint32_t plain[] = { 0xe92d4ff0u, 0xe28db020u, 0xe59f6254u, 0xe24dd014u };
    static const uint32_t moving[] = { 0xe92d4ff0u, 0xe1a04000u, 0xe59f5258u, 0xe1a00002u };
    const uintptr_t la = symbol_at("_ZN23Procedural_LookAt_Value12ComputeValueEPvP18PlaybackControllerfPKf", 0x909d14u, plain, 4);
    const uintptr_t an = symbol_at("_ZN31Procedural_AnimatedLookAt_Value12ComputeValueEPvP18PlaybackControllerfPKf", 0x909924u, moving, 4);
    look_transform = (void (*)(float *, uintptr_t, uintptr_t *))(base + 0x909b98u);
    look_weights = (int (*)(uintptr_t, uintptr_t *, float *, float *))(base + 0x9098f4u);
    look_instance = (uintptr_t (*)(uintptr_t, const void *, int))(base + 0x905240u);
    preference_bool = (int (*)(const void *, const void *, uint8_t *, int))(base + 0x573c78u);
    if (la && an) {
        preferences = ((void *const *(*)(void))(base + 0xcad170u))();
        look_symbol = *(const void *const *)(la + 0x24u + *(const uint32_t *)(la + 0x264u));
        idle_symbol = *(const void *const *)(la + 0x164u + *(const uint32_t *)(la + 0x26cu));
        /* All four or none: a half-redirected look-at is not posed early. */
        if (redirect_call(la + 0x54u, base + 0x909b98u, (void *)look_transform_call) &&
            redirect_call(la + 0x160u, base + 0x573c78u, (void *)preference_call) &&
            redirect_call(an + 0x58u, base + 0x9098f4u, (void *)look_weights_call) &&
            redirect_call(an + 0x14cu, base + 0x573c78u, (void *)preference_call)) {
            look_native = (SOFTFP void (*)(void *, void *, void *, float, const void *))replace_function(la, (void *)look_compute_call);
            if (look_native) { compute_lookat = la; compute_animated = an; }
        }
    }
    if (!compute_lookat) _log_print(LT_WARN, "CROWD: look-at stays on the game thread");
    /* The destructor hook comes first: nothing may be remembered without it. */
    pose_destroy = (void *(*)(void *))replace_function(de, (void *)pose_forget);
    if (!pose_destroy) return 0;
    (void)hook_addr(li, (uintptr_t)light_moved);
    kuKernelFlushCaches((void *)li, 8);
    if (ended && owned - base == 0x874df0u &&
        (controller_destroy = (void *(*)(void *))replace_function(ended, (void *)controller_forget)))
        shadow_free_contexts = (void (*)(void *))owned;
    return redirect_call(base + 0xac30dcu, mesh, (void *)pose_mesh);
}

/* ---- repeated images ---------------------------------------------------- */

/* When no new frame has arrived 50 ms after the last one, the render thread
 * draws and shows the previous frame again. In a crowd that is nearly always:
 * the repeat holds the display for two refreshes and the finished frame waits
 * behind it, so 20 new frames a second become 12. Repeats remain for real
 * pauses, where they keep loading overlays moving. */
#define REPEAT_AFTER_US 250000u
static SOFTFP int keep_waiting(float since_last, int arrived) {
    static uint64_t last_new;
    const uint64_t now = sceKernelGetProcessTimeWide();
    if (arrived || !last_new) last_new = now;
    if (arrived) return 0;
    if (since_last < 0.05f) return 1;
    return (enabled & CROWD_REPEAT) && now - last_new < REPEAT_AFTER_US;
}
static int install_repeat(void) {
    static const uint32_t native[] = { 0xeeb48acau, 0xeef1fa10u, 0x43a03001u, 0x53a03000u, 0xe1530007u };
    const uintptr_t base = engine->text_base, site = base + 0xade044u;
    if (so_symbol(engine, "_ZN19RenderThreadContext14ThreadFunctionEPv") != base + 0xaddb38u ||
        !so_text_range_valid(engine, site, sizeof(native)) || memcmp((const void *)site, native, sizeof(native))) return 0;
    const uintptr_t island = so_alloc_arena(engine, 0, site, 8);
    const intptr_t delta = (intptr_t)island - (intptr_t)site - 16;
    if (!island || (island & 3u) || delta < -33554432 || delta > 33554428) return 0;
    const uint32_t jump[2] = { 0xe51ff004u, (uint32_t)(uintptr_t)keep_waiting };
    const uint32_t code[4] = { 0xee180a10u /* vmov r0, s16 */, 0xe1a01007u /* mov r1, r7 */,
                               0xeb000000u | (((uint32_t)delta >> 2) & 0xffffffu), 0xe1a03000u /* mov r3, r0 */ };
    write_code(island, jump, 2);
    write_code(site, code, 4);
    return 1;
}

/* ---- uploads while a scene loads ----------------------------------------- */

/* A load stops the game thread in RenderThread::FinishFrame until the textures
 * of the last frame are up. The render thread handles finished texture reads
 * once per picture it shows, so holding those pictures to the frame-rate cap
 * only makes the load longer. */
static const uintptr_t *render_context;
int mcsm_load_trims(void) { return !!(enabled & CROWD_LOAD); }
int mcsm_load_waiting(void) {
    if (!render_context || !(enabled & CROWD_LOAD)) return 0;
    const uintptr_t context = __atomic_load_n(render_context, __ATOMIC_ACQUIRE);
    return context && *(const volatile unsigned char *)(context + 0x22eu);
}
/* Two waits of the render thread that hold the game thread up during a load:
 * - A picture whose textures are still loading is looked at again every 4 ms,
 *   and each look only starts the next step of every texture. Look every 1 ms.
 * - A load ends with the game thread asking for the graphics device. The render
 *   thread gives it back when its wait for a new picture (20 ms) runs out; until
 *   then both sleep. Wake it, and let that wait end as if its time were up.
 * A wake-up is one more post of the "new picture" semaphore. The engine queues a
 * picture before it posts it, so a post taken while none is queued is a wake-up;
 * nothing has to be counted beside the engine's own list, which also holds when
 * the engine makes a new render thread. */
static void (*engine_sleep)(int), (*semaphore_wait)(void *), (*semaphore_post)(void *, int);
static int (*semaphore_timed_wait)(void *, unsigned);
static void pending_nap(int ms) {
    engine_sleep(enabled & CROWD_LOAD && ms > 1 ? 1 : ms);
}
static int pending_wait(void *pictures, unsigned ms) {
    /* context + 532: this semaphore, + 500: how many pictures are queued */
    return semaphore_timed_wait(pictures, ms) && __atomic_load_n((const int *)((const char *)pictures - 32), __ATOMIC_ACQUIRE) > 0;
}
static void device_wait(void *device) {
    if (enabled & CROWD_LOAD) semaphore_post((char *)device - 8, 1); /* context + 532: new pictures, + 540: the device */
    semaphore_wait(device);
}
__attribute__((noinline)) static int install_handover(void) {
    static const uint32_t pictures[] = { 0xe2860f85u /* add r0, r6, #532 */, 0xe3a01014u /* mov r1, #20 */ };
    static const uint32_t device[] = { 0xe2840f87u /* add r0, r4, #540 */ };
    static const uint32_t nap[] = { 0xe3a00004u /* mov r0, #4 */ };
    static const uint32_t queued[] = { 0xe58631f4u /* str r3, [r6, #500] */ }, taken[] = { 0xe59631f4u /* ldr r3, [r6, #500] */ };
    const uintptr_t base = engine->text_base, wait = base + 0x585338u, timed = base + 0x58536cu, post = base + 0x58544cu, sleep = base + 0x5a0b18u;
    if (so_symbol(engine, "_ZN17PlatformSemaphore4WaitEv") != wait || so_symbol(engine, "_ZN17PlatformSemaphore9TimedWaitEj") != timed ||
        so_symbol(engine, "_ZN17PlatformSemaphore4PostEi") != post || so_symbol(engine, "_ZN6Thread13PlatformSleepEi") != sleep ||
        memcmp((const void *)(base + 0xaddfecu), pictures, sizeof(pictures)) || memcmp((const void *)(base + 0xadfdccu), device, sizeof(device)) ||
        memcmp((const void *)(base + 0xaddbb4u), nap, sizeof(nap)) || memcmp((const void *)(base + 0xadfbb4u), queued, sizeof(queued)) ||
        memcmp((const void *)(base + 0xade670u), taken, sizeof(taken))) return 0;
    engine_sleep = (void (*)(int))sleep; semaphore_wait = (void (*)(void *))wait; semaphore_post = (void (*)(void *, int))post;
    semaphore_timed_wait = (int (*)(void *, unsigned))timed;
    /* The side that takes the extra post goes in before the side that makes it. */
    return redirect_call(base + 0xaddff4u, timed, pending_wait) && redirect_call(base + 0xadfdd0u, wait, device_wait) &&
           redirect_call(base + 0xaddbb8u, sleep, pending_nap);
}
/* The cloud part checks each save file with 1 KB reads, every one a job of its
 * own that the game thread waits for: 224 ms for a save of 240 KB. The buffer is
 * the last thing in the function's frame, so a larger frame makes room for 8 KB. */
__attribute__((noinline)) static int install_checksum(void) {
    enum { SUB_1216 = 0xe24ddd13, SUB_4 = 0xe24dd004, ADD_1216 = 0xe28ddd13, ADD_4 = 0xe28dd004, BUFFER = 0xe28d70c0 /* add r7, sp, #192 */,
           SUB_8192 = 0xe24dda02, SUB_196 = 0xe24dd0c4, ADD_8192 = 0xe28dda02, ADD_196 = 0xe28dd0c4, READ_1K = 0xe3a01b01, READ_8K = 0xe3a01a02 };
    static const struct { uint32_t at, was, now; } words[] = {
        { 0x04, SUB_1216, SUB_8192 }, { 0x0c, SUB_4, SUB_196 }, { 0xf4, READ_1K, READ_8K },
        { 0x1a4, ADD_1216, ADD_8192 }, { 0x1a8, ADD_4, ADD_196 }, { 0x1c8, ADD_1216, ADD_8192 }, { 0x1cc, ADD_4, ADD_196 } };
    const uintptr_t f = engine->text_base + 0xcd4328u;
    if (so_symbol(engine, "_ZN27NetworkCloudSyncFileManager13CalculateHashERK6String3PtrI24ResourceConcreteLocationE") != f ||
        *(const uint32_t *)(f + 0x10) != BUFFER) return 0;
    for (unsigned i = 0; i < sizeof(words) / sizeof(*words); ++i) if (*(const uint32_t *)(f + words[i].at) != words[i].was) return 0;
    for (unsigned i = 0; i < sizeof(words) / sizeof(*words); ++i) write_code(f + words[i].at, &words[i].now, 1);
    return 1;
}
static int install_load(void) {
    static const uint32_t native[] = { 0xe5943000u, 0xe3530000u, 0x08bd83f8u };
    static const uint32_t raise[] = { 0xe5943000u, 0xe3a02001u, 0xe5c3222eu };
    const uintptr_t base = engine->text_base, finish = base + 0xadfc30u;
    if (so_symbol(engine, "_ZN12RenderThread11FinishFrameEv") != finish || !so_text_range_valid(engine, finish, 0x224) ||
        memcmp((const void *)(finish + 12), native, sizeof(native)) || memcmp((const void *)(finish + 0x44), raise, sizeof(raise))) return 0;
    render_context = (const uintptr_t *)(finish + 16 + *(const uint32_t *)(finish + 0x20cu));
    mcsm_late_close_start();
    if (!install_checksum()) _log_print(LT_WARN, "CROWD: checksums of cloud saves left as they are");
    if (!install_handover()) _log_print(LT_WARN, "CROWD: waits during loads left as they are");
    return 1;
}

/* ---- camera focus scripts ------------------------------------------------ */

/* Depth blur is off on this renderer, but AutoFocuser.lua still compares every
 * character with every other by name each frame to place the blur distances.
 * Answer "no auto focus" unless the scene uses the painted-brush effect, which
 * shares those distances. The wrapper lives in the script VM; check regularly,
 * because a chapter change builds a new VM or loads the original again. */
static const char focus_script[] =
    "local now = rawget(_G, 'LensKit_IsAutoFocusEnabled')\n"
    "if type(now) ~= 'function' or now == rawget(_G, '__mcsm_focus') then return end\n"
    "__mcsm_focus = function(camera)\n"
    "  if not __mcsm_focus_off then return now(camera) end\n"
    "  if not now(camera) then return false end\n"
    "  local scene = SceneGetSceneAgent(AgentGetScene(camera))\n"
    "  return scene ~= nil and AgentIsParentProperty(scene, 'module_scene_brush.prop') and\n"
    "         AgentGetProperty(scene, 'FX AF Brush Enabled') or false\n"
    "end\n"
    "LensKit_IsAutoFocusEnabled = __mcsm_focus\n"
    "__mcsm_focus_ready = true\n";
/* Two things the game's scripts redo every frame for nothing.
 * - "Is this an Apple TV / iPhone / iPad" looks up resource sets and parses the
 *   device name each time. The engine is the Android one: the answer is no.
 * - Eight button prompts that float in the world are attached to their anchors
 *   again every frame, also while all of them are hidden. The update starts by
 *   asking for one of them by name; nothing else asks for that name. While none
 *   is visible it is told "not there" and returns. */
static const char script_trims[] =
    "if rawget(_G, 'IsPlatformIOS') and rawget(_G, 'IsEngineIPhone') and not IsEngineIPhone() and IsPlatformIOS ~= rawget(_G, '__mcsm_ios') then\n"
    "  local ios, tv, pad = IsPlatformIOS, rawget(_G, 'IsPlatformAppleTV'), rawget(_G, 'IsPlatformIPad')\n"
    "  if not ios() then\n"
    "    __mcsm_ios = function() if __mcsm_trim_off then return ios() end return false end\n"
    "    IsPlatformIOS = __mcsm_ios\n"
    "    if tv then IsPlatformAppleTV = function() if __mcsm_trim_off then return tv() end return false end end\n"
    "    if pad then IsPlatformIPad = function() if __mcsm_trim_off then return pad() end return false end end\n"
    "  end\n"
    "end\n"
    "local exists, hidden = rawget(_G, 'AgentExists'), rawget(_G, 'AgentIsHidden')\n"
    "if exists and hidden and exists ~= rawget(_G, '__mcsm_exists') then\n"
    "  local names = {}\n"
    "  for _, n in ipairs({'up_arrow', 'down_arrow', 'left_arrow', 'right_arrow', 'a_icon', 'b_icon', 'x_icon', 'y_icon'}) do names[#names + 1] = 'ui_actionInWorld_' .. n end\n"
    "  __mcsm_exists = function(agent)\n"
    "    if agent ~= 'ui_actionInWorld_up_arrow' or __mcsm_trim_off then return exists(agent) end\n"
    "    if not exists(agent) then return false end\n"
    "    for i = 1, 8 do if exists(names[i]) and not hidden(names[i]) then return true end end\n"
    "    return false\n"
    "  end\n"
    "  AgentExists = __mcsm_exists\n"
    "end\n"
    "__mcsm_trims = true\n";
/* ---- files for the next dialog lines --------------------------------------
 * When a line starts, the game asks for every file of the lines that may follow
 * it, all in one frame: some fifty requests at half a millisecond each, mostly
 * spent on finding out which archive a file is in. The request already says in
 * how many seconds a file is needed. Those with time to spare wait here and are
 * made a few per frame, in the same order. */
enum { LATER = 1024, LATER_US = 2500 };
#define LATER_SOON 0.3f
typedef struct { void *from, *to, *room; int32_t *timer; uint32_t start; } LoadBatch;
typedef struct {
    void *manager; const void *type; int32_t *timer; uint32_t start;
    uint32_t address[5]; int priority, extra, flag; float first, last; uint64_t due, asked;
} LaterLoad;
typedef SOFTFP void (*LoadAsync)(void *, LoadBatch *, const void *, const void *, int, float, float, int, int, int);
static LaterLoad later[LATER];
static unsigned later_from, later_to;          /* game thread only */
static LoadAsync load_async;
static void (*batch_destroy)(void *), (*weak_slot_delete)(void *);
static const uintptr_t *sound_types[2];
#ifdef DEBUG_SOLOADER
static unsigned later_kept, later_direct, later_frames, later_most, later_burst;
#endif

static void later_make(const LaterLoad *l) {
    LoadBatch batch = { 0, 0, 0, l->timer, l->start };
    load_async(l->manager, &batch, l->address, l->type, l->priority, l->first, l->last, l->extra, l->flag, 0);
    batch_destroy(&batch);
    if (l->timer && --l->timer[1] == 0 && !l->timer[0]) weak_slot_delete(l->timer);
}
static SOFTFP void later_ask(void *manager, LoadBatch *batch, const uint32_t *address, const void *type, int priority,
                             float first, float last, int extra, int flag, int wait) {
    const unsigned held = later_to - later_from;
    /* Sounds start by the clock and are cheap to ask for. */
    const int sound = (uintptr_t)type == *sound_types[0] || (uintptr_t)type == *sound_types[1];
    if (!(enabled & CROWD_LATER) || wait || sound || !(first > LATER_SOON) || held == LATER) {
        STAT(later_direct++);
        load_async(manager, batch, address, type, priority, first, last, extra, flag, wait);
        return;
    }
    LaterLoad *l = &later[later_to++ & (LATER - 1u)];
    l->manager = manager; l->type = type; l->timer = batch->timer; l->start = batch->start;
    memcpy(l->address, address, sizeof(l->address));
    l->priority = priority; l->extra = extra; l->flag = flag; l->first = first; l->last = last;
    l->asked = sceKernelGetProcessTimeWide();
    l->due = l->asked + (uint64_t)((first < 60.0f ? first - LATER_SOON : 60.0f) * 1000000.0f);
    if (l->timer) ++l->timer[1];
    STAT(later_kept++);
}
/* Once per frame. At least one; more while there is time, or when one is due. */
static void later_run(void) {
    if (later_from == later_to) return;
    const uint64_t start = sceKernelGetProcessTimeWide();
    STAT(later_burst = 0);
    do {
        const LaterLoad l = later[later_from++ & (LATER - 1u)];
        later_make(&l);
        STAT(later_burst++);
        const uint64_t now = sceKernelGetProcessTimeWide();
        if (later_from == later_to) break;
        const LaterLoad *next = &later[later_from & (LATER - 1u)];
        if (now - start > LATER_US && next->due > now && now - next->asked < 2000000u) break;
    } while (1);
    STAT(later_frames++); STAT(later_most = later_burst > later_most ? later_burst : later_most);
#ifdef DEBUG_SOLOADER
    static unsigned told;
    if (later_from == later_to && later_kept - told >= 200) {
        told = later_kept;
        _log_print(LT_INFO, "CROWD: files ahead of dialog: %u spread over %u frames (at most %u at once), %u at once", later_kept, later_frames, later_most, later_direct);
    }
#endif
}
static int install_later(void) {
    const uintptr_t base = engine->text_base;
    load_async = (LoadAsync)so_symbol(engine, "_ZN16AsyncLoadManager9LoadAsyncERNS_5BatchERK15ResourceAddressPK20MetaClassDescription18DataStreamPriorityffibb");
    batch_destroy = (void (*)(void *))so_symbol(engine, "_ZNSt6vectorI10HandleBase12StdAllocatorIS0_EED1Ev");
    weak_slot_delete = (void (*)(void *))so_symbol(engine, "_ZN15WeakPointerSlotdlEPv");
    if ((uintptr_t)load_async - base != 0x961094u || !batch_destroy || !weak_slot_delete) return 0;
    sound_types[0] = (const uintptr_t *)(base + 0x101d008u);
    sound_types[1] = (const uintptr_t *)(base + 0x101f858u);
    return redirect_call(base + 0x96eb44u, (uintptr_t)load_async, (void *)later_ask);
}

static void *(*lua_state)(void);
static void (*post_update)(void), (*lua_getglobal_)(void *, const char *), (*lua_settop_)(void *, int);
static int (*lua_gettop_)(void *), (*lua_type_)(void *, int), (*lua_pcallk_)(void *, int, int, int, int, void *);
static const char *(*lua_pushstring_)(void *, const char *);
static int run_script(void *lua, const char *text) {
    const int top = lua_gettop_(lua); int rc = -1;
    lua_getglobal_(lua, "DoString");
    if (lua_type_(lua, -1) == 6) { lua_pushstring_(lua, text); rc = lua_pcallk_(lua, 1, 0, 0, 0, NULL); }
    lua_settop_(lua, top);
    return rc;
}
/* Lua collector pacing. The engine sets pause 100 / step multiplier 400 on every
 * platform (ScriptManager::Initialize): the collector never rests and does four
 * times Lua's own default work per allocation, all of it inside script calls on
 * the game thread. CROWD_GCPACE uses Lua's defaults (200/200) instead. Set on
 * the game thread only; takes effect from the next collector step. */
static int (*lua_gc_)(void *, int, int);
static void gc_pace(void *lua) {
    static void *done_for; static unsigned shown = 2;
    const unsigned want = (enabled & CROWD_GCPACE) != 0;
    if (!lua_gc_ || (want == shown && lua == done_for)) return;
    lua_gc_(lua, 6 /* LUA_GCSETPAUSE */, want ? 200 : 100);
    lua_gc_(lua, 7 /* LUA_GCSETSTEPMUL */, want ? 200 : 400);
    shown = want; done_for = lua;
}
#ifdef DEBUG_SOLOADER
/* Every 300 frames: Lua's live memory, the private heap's use, the spill into
 * the main heap, and how many times the engine's pressure collection ran. */
static uintptr_t lua_heap_obj, lua_gc_stamp; static const int *lua_spill;
static void lua_memory_report(void *lua) {
    static unsigned frame, runs; static uint64_t stamp;
    if (!lua_gc_ || !lua_heap_obj) return;
    const uint64_t now = *(const volatile uint64_t *)lua_gc_stamp;
    if (now != stamp) { stamp = now; ++runs; }
    if (++frame % 300u) return;
    unsigned (*in_use)(uintptr_t) = (unsigned (*)(uintptr_t))(engine->text_base + 0xc7c20cu);
    const unsigned used = in_use(lua_heap_obj), size = *(const uint32_t *)(lua_heap_obj + 8);
    _log_print(LT_INFO, "LUAMEM: live=%uKB heap=%u/%uKB (%u%%) spill=%uKB pressure_runs=%u/300f pace=%s",
               (unsigned)lua_gc_(lua, 3 /* LUA_GCCOUNT */, 0), used >> 10, size >> 10, size ? used / (size / 100u) : 0u,
               (unsigned)(*lua_spill) >> 10, runs, (enabled & CROWD_GCPACE) ? "200/200" : "100/400");
    runs = 0;
}
#endif
static void focus_post_update(void) {
    later_run();
    static unsigned frame, shown = 2;
    static void *last;
    void *lua = lua_state();
    if (lua) {
        gc_pace(lua);
#ifdef DEBUG_SOLOADER
        lua_memory_report(lua);
#endif
        const unsigned off = (enabled & CROWD_FOCUS) != 0;
        static unsigned trims = 2;
        const unsigned trim = (enabled & CROWD_SCRIPT) != 0;
        if (lua != last || !(frame++ & 63u)) {
            last = lua; shown = trims = 2;
            run_script(lua, focus_script);
            const int rc = run_script(lua, script_trims);
            static int told; if (!told) { told = 1; _log_print(LT_INFO, "CROWD: script trims rc=%d", rc); }
        }
        if (off != shown) { shown = off; run_script(lua, off ? "__mcsm_focus_off = true" : "__mcsm_focus_off = false"); }
        if (trim != trims) { trims = trim; run_script(lua, trim ? "__mcsm_trim_off = false" : "__mcsm_trim_off = true"); }
    }
    post_update();
}
static int install_focus(void) {
    lua_state = (void *(*)(void))so_symbol(engine, "_ZN13ScriptManager8GetStateEv");
    lua_getglobal_ = (void (*)(void *, const char *))so_symbol(engine, "lua_getglobal");
    lua_settop_ = (void (*)(void *, int))so_symbol(engine, "lua_settop");
    lua_gettop_ = (int (*)(void *))so_symbol(engine, "lua_gettop");
    lua_type_ = (int (*)(void *, int))so_symbol(engine, "lua_type");
    lua_pcallk_ = (int (*)(void *, int, int, int, int, void *))so_symbol(engine, "lua_pcallk");
    lua_pushstring_ = (const char *(*)(void *, const char *))so_symbol(engine, "lua_pushstring");
    const uintptr_t target = so_symbol(engine, "_ZN10GameEngine22DoPostUpdateScriptCallEv");
    if (!lua_state || !lua_getglobal_ || !lua_settop_ || !lua_gettop_ || !lua_type_ || !lua_pcallk_ || !lua_pushstring_ ||
        target - engine->text_base != 0xcb2bbcu) return 0;
    post_update = (void (*)(void))target;
    lua_gc_ = (int (*)(void *, int, int))so_symbol(engine, "lua_gc");
    if (lua_gc_ && (uintptr_t)lua_gc_ - engine->text_base != 0xd126a0u) lua_gc_ = NULL;
#ifdef DEBUG_SOLOADER
    {
        /* Addresses come from GarbageCollect's own pc-relative loads: the heap
         * object at +0x1d4 (add r0, pc, r0; then +4) and the pressure time stamp
         * at +0x19c (add r3, pc, r3). Checked against the instruction words. */
        const uintptr_t gc = so_symbol(engine, "_ZN13ScriptManager14GarbageCollectEi");
        const uint32_t *g = (const uint32_t *)gc;
        lua_spill = (const int *)so_symbol(engine, "_ZN13ScriptManager14sLuaInMainHeapE");
        if (gc && gc - engine->text_base == 0xbc6318u && g[0x1d4/4] == 0xe08f0000u && g[0x1d8/4] == 0xe2800004u &&
            g[0x19c/4] == 0xe08f3003u && g[0x1a0/4] == 0xe1c300f0u && lua_spill) {
            lua_heap_obj = gc + 0x1d4u + 8u + g[0x2b0/4] + 4u;
            lua_gc_stamp = gc + 0x19cu + 8u + g[0x2a8/4];
        }
    }
#endif
    return redirect_call(engine->text_base + 0xcb3010u, target, (void *)focus_post_update);
}

/* Diagnostics: folder tune/lazy_<parts> leaves parts out from the start
 * (1 notes of use, 2 boxes, 4 bone tables). */
static int left_out_of_r349(unsigned part) {
#ifdef DEBUG_SOLOADER
    for (unsigned parts = part; parts < 8u; ++parts) {
        char path[] = "ux0:data/mcsm/tune/lazy_0";
        SceIoStat st;
        if (!(parts & part)) continue;
        path[sizeof(path) - 2] = (char)('0' + parts);
        if (sceIoGetstat(path, &st) >= 0) return 1;
    }
#endif
    (void)part;
    return 0;
}

/* ---- per-mesh bookkeeping ------------------------------------------------ */

/* What the notes below are for: a buffer or texture that is given up is only
 * destroyed after the last frame that used it. Nothing else reads them. So the
 * frame can be noted once, when the thing is given up, instead of in thousands
 * of places in every frame: the newest frame in which anything was used is
 * never older than the last use of this one. It is also never newer than the
 * last drawn frame, so nothing is held for longer than what was just drawn. */
static int marks_late;
static uint32_t newest_use;
static inline void something_used(uint32_t frame) {
    uint32_t seen = __atomic_load_n(&newest_use, __ATOMIC_RELAXED);
    while (frame > seen && !__atomic_compare_exchange_n(&newest_use, &seen, frame, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}
/* T3RenderResource::_QueueForDestruction: every way out for a used resource. */
static void resource_given_up(void *resource) {
    const uint32_t frame = __atomic_load_n(&newest_use, __ATOMIC_RELAXED);
    uint32_t *note = &FIELD(resource, 12, uint32_t), seen = __atomic_load_n(note, __ATOMIC_RELAXED);
    while (frame > seen && !__atomic_compare_exchange_n(note, &seen, frame, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    FIELD(resource, 28, uint32_t) |= 1u;
    ((void (*)(void *))FIELD(FIELD(resource, 0, uintptr_t), 8, uintptr_t))(resource);
}

/* "This resource was used in frame N." Several thousand calls a frame, each
 * with two full barriers; the note only ever grows and guards nothing. */
static void used_on_frame(void *resource, uint32_t frame) {
    if (marks_late && (enabled & CROWD_MESH)) { something_used(frame); return; }
    if (!resource) return;
    uint32_t *note = (uint32_t *)((char *)resource + 12);
    uint32_t seen = __atomic_load_n(note, __ATOMIC_RELAXED);
    if (!(enabled & CROWD_MESH)) __atomic_thread_fence(__ATOMIC_SEQ_CST);
    while (frame > seen && !__atomic_compare_exchange_n(note, &seen, frame, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    if (!(enabled & CROWD_MESH)) __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

/* The box around a posed character only decides what its shadow covers. It is
 * rebuilt from every bone of every part each frame. Two frames out of three,
 * report "no change" and the mesh keeps its box, unless the body moved: a cut
 * or a jump must never leave a character outside its own box. An animation can
 * carry the body away while the root bone stays, so a few bones are compared. */
typedef struct { const void *mesh, *skeleton; uint32_t frame; float at[4][3]; } BoxNote;
static float box_moved(const float *matrices, unsigned bones, float (*at)[3], int keep) {
    float most = 0.0f;
    for (unsigned i = 0; i < 4; ++i) {
        const float *m = matrices + 16u * (bones * i / 4u) + 12;
        const float moved = fabsf(m[0] - at[i][0]) + fabsf(m[1] - at[i][1]) + fabsf(m[2] - at[i][2]);
        if (moved > most || moved != moved) most = moved; /* not a number stays one */
        if (keep) memcpy(at[i], m, 12);
    }
    return most;
}
static BoxNote box_notes[512];
static inline BoxNote *box_note(const void *mesh) { return &box_notes[((uintptr_t)mesh >> 5 ^ (uintptr_t)mesh >> 14) & 511u]; }
/* Only the shadow code ever asks for the box. While it has not asked for a
 * while, no box is worked out at all. When it asks again, each box is made on
 * the spot: UpdateSkeletonAnimation is made to run in full for this model. */
enum { BOX_IDLE = 120 };
static int boxes_asked_for;                /* the shadow code's call is ours */
static uint32_t box_asked, box_since;
static void (*box_skeleton)(void *, void *, int, int);
static inline int boxes_idle(uint32_t now) { return boxes_asked_for && now - box_asked > BOX_IDLE; }
static void box_for_shadow(void *mesh, void *skeleton, int root_only, int force) {
    const uint32_t now = *frame_number;
    if (enabled & CROWD_MESH) {
        if (boxes_idle(now)) box_since = now;
        box_asked = now;
        const BoxNote *note = box_note(mesh);
        if (note->mesh != mesh || note->skeleton != skeleton || (int32_t)(note->frame - box_since) < 0) {
            FIELD(mesh, 1156, uint32_t) = now - 1u; /* "updated in this frame" */
            root_only = 0;
        }
    }
    box_skeleton(mesh, skeleton, root_only, force);
}
static int (*bounds_native)(void *, void *, void *, void *);
static int bounds_update(void *mesh, void *instance, void *skeleton, void *box) {
    const uintptr_t handle = FIELD(instance, 44, uintptr_t);
    const float *matrices = (const float *)FIELD(skeleton, 20, uintptr_t);
    const unsigned bones_held = FIELD(skeleton, 28, uint32_t);
    if (!handle || !matrices || !bones_held || bones_held > 4096u || !(enabled & CROWD_MESH)) return bounds_native(mesh, instance, skeleton, box);
    const uint32_t now = *frame_number;
    if (boxes_idle(now)) { FIELD(handle, 40, uint32_t) = now; return 0; }
    BoxNote *note = box_note(mesh);
    if (note->mesh == mesh && note->skeleton == skeleton) {
        const uint32_t age = now - note->frame;
        if (age && age < 3u && box_moved(matrices, bones_held, note->at, 0) < 0.25f) {
            FIELD(handle, 40, uint32_t) = now; /* the data is still in use */
            return 0;
        }
    }
    const int bones = bounds_native(mesh, instance, skeleton, box);
    if (bones > 0) {
        note->mesh = mesh; note->skeleton = skeleton; note->frame = now;
        (void)box_moved(matrices, bones_held, note->at, 1);
    }
    return bones;
}
__attribute__((noinline)) static int install_mesh(void) {
    static const uint32_t bounds[] = { 0xe92d41f0u, 0xe591802cu, 0xed2d8b04u, 0xe3580000u }, used[] = { 0xe3500000u, 0x012fff1eu, 0xe590200cu };
    const uintptr_t box = symbol_at("_ZN17RenderObject_Mesh29_UpdateAnimatedBoundsInstanceERNS_12MeshInstanceEP16SkeletonInstanceR11BoundingBox", 0xab7940u, bounds, 4);
    const uintptr_t use = symbol_at("_ZN16T3RenderResource14SetUsedOnFrameEPS_j", 0xb08abcu, used, 3);
    const uintptr_t frame = so_symbol(engine, "_ZN7Metrics9mFrameNumE");
    if (!box || !use || frame - engine->text_base != 0x1099350u) return 0;
    frame_number = (const volatile uint32_t *)frame;
    bounds_native = (int (*)(void *, void *, void *, void *))replace_function(box, (void *)bounds_update);
    if (!bounds_native) return 0;
    (void)hook_addr(use, (uintptr_t)used_on_frame);
    kuKernelFlushCaches((void *)use, 8);
    static const uint32_t give_up[] = { 0xe5901000u, 0xe590201cu, 0xe5911008u, 0xe3822001u, 0xe580201cu, 0xe12fff11u };
    const uintptr_t gone = left_out_of_r349(1) ? 0 : symbol_at("_ZN16T3RenderResource20_QueueForDestructionEv", 0xb08c04u, give_up, 6);
    if (gone) {
        (void)hook_addr(gone, (uintptr_t)resource_given_up);
        kuKernelFlushCaches((void *)gone, 8);
        marks_late = 1;
    }
    /* The one call in GetWorldBoundingBoxCorners. */
    const uintptr_t pose = so_symbol(engine, "_ZN17RenderObject_Mesh23UpdateSkeletonAnimationEP16SkeletonInstancebb");
    box_skeleton = (void (*)(void *, void *, int, int))pose;
    boxes_asked_for = !left_out_of_r349(2) && pose - engine->text_base == 0xabddd8u && redirect_call(engine->text_base + 0xac2088u, pose, (void *)box_for_shadow);
    _log_print(LT_INFO, "CROWD: use noted when given up=%d, boxes for shadows only=%d", marks_late, boxes_asked_for);
    return 1;
}

/* ---- skinning jobs ------------------------------------------------------- */

/* Every mesh of every character used to be a job of its own: an allocation,
 * two locks and a kernel wake-up each, about 0.1 ms on the game thread. Meshes
 * now go into a list which at most three queued jobs empty together, and the
 * game thread takes what is left when it has to wait for them anyway. The
 * frame's own job counter still says when every mesh is done. */
enum { SKIN_RING = 2048, SKIN_DRAINS = 3 };
typedef struct { uint32_t word[4]; } __attribute__((aligned(8))) JobKey;
typedef void (*JobCall)(void *, void *);
typedef void (*JobAsync)(void **, void *, JobCall, void *, int, JobKey, int);
static struct { JobCall call; void *data; } skin_list[SKIN_RING];
static atomic_uint skin_put, skin_taken, skin_drains;
static atomic_uint skin_finished;           /* listed meshes whose skinning has returned */
static atomic_int skin_waiting;             /* the game thread sleeps until skin_finished catches up */
static unsigned skin_frame;               /* meshes listed since the last wait */
static JobAsync job_async;
static void (*job_manager_end)(void *);
#ifdef DEBUG_SOLOADER
static unsigned skin_meshes, skin_jobs, skin_mine, skin_frames, skin_end_us;
static atomic_uint skin_late_us, skin_busy_us, skin_helped;
static volatile uint32_t skin_posted;      /* when the newest helper job was asked for */
#endif
/* Through the engine's job queue a helper started 3-9.5 ms after it was asked
 * for in the Episode 4 storm (the workers were busy loading), then skinned its
 * meshes in about 1 ms. By then the game thread had skinned most of the frame
 * itself in RenderJobManager::End. Two threads of our own, woken directly and
 * running just below the game thread, take the list instead. _DoSkinningJob
 * never reads its JobThread argument; the game thread already passes NULL. */
enum { SKIN_PRIORITY = 160, SKIN_HELPERS = 2 };
static SceUID skin_wake = -1, skin_idle = -1;
static int skin_helpers;                   /* 0 not started, >0 running, <0 unavailable */
static atomic_int skin_helpers_ready;
static uint32_t skin_fpscr;

/* One mesh of a frame can be larger than all others together (the Episode 4
 * storm): one helper worked on it while the game thread and the other helper
 * waited, 2-10 ms a frame. The thread that picks up such a mesh offers it in
 * parts; whoever runs out of meshes takes one, the waiting game thread too.
 * Vertices do not depend on each other, so any cut will do. */
enum { SKIN_SHARES = 4, SKIN_PART = 512, SKIN_PARTS = 128 };
typedef struct {                           /* the engine's job */
    void *context; const SkinCall *function; void *mesh, *source; const float *bones; uint32_t first;
    const char *in; char *out; uint32_t in_stride, out_stride;
} SkinJob;
static struct SkinShare {
    /* serial << 16 | parts << 8 | next part. Taking a part is one exchange of
     * this word: it fails if the mesh changed, and it keeps the mesh in place,
     * because the last part to finish is what lets go of it. */
    atomic_uint ticket;
    atomic_uint left;
    atomic_int used;
    const SkinJob *job;
    unsigned vertices, size;
} skin_shares[SKIN_SHARES];
static uintptr_t skin_job_native;          /* _DoSkinningJob: the only job that can be cut */
static void (*skin_job_done)(void *, int); /* JobContext::Consume */
#ifdef DEBUG_SOLOADER
static atomic_uint skin_cut;
#endif

/* The last mesh of the list done while the game thread waits for it. */
static void skin_count_done(void) {
    const unsigned done = atomic_fetch_add_explicit(&skin_finished, 1u, memory_order_acq_rel) + 1u;
    if (done == atomic_load_explicit(&skin_put, memory_order_acquire) &&
        atomic_exchange_explicit(&skin_waiting, 0, memory_order_acq_rel) && skin_idle >= 0)
        (void)sceKernelSignalSema(skin_idle, 1);
}
static void skin_vertices(const SkinJob *job, unsigned from, unsigned to) {
    const uint32_t count = FIELD(job->source, 456, uint32_t);
    const SkinRun *run = FIELD(job->source, 464, const SkinRun *) + job->first;
    for (uint32_t i = job->first, at = 0; i < count && at < to; at += run->count, ++run, ++i) {
        const uint32_t end = at + run->count, a = at > from ? at : from, b = end < to ? end : to;
        if (a >= b) continue;
        job->function[run->function](job->mesh, job->out + a * job->out_stride, job->in + a * job->in_stride,
                                     job->in_stride, job->out_stride, job->bones, b - a, run);
    }
}
/* The bones a mesh is skinned with: copied together from the character's pose
 * before the job was listed, 64 bytes for each bone of each mesh, on the game
 * thread. Whoever runs the job does it now. What it needs waits in the first
 * bytes of the table itself, and the job's entry in the list says so (bit 1 of
 * the function's address). A pose that is read this way must not be written
 * again before: see palettes_settle. */
enum { PALETTE_WAITS = 2, PALETTE_POSES = 128 };
typedef struct { const char *pose, *entries, *materials; const int *bones, *material; uint32_t count, materials_held; } PaletteWork;
typedef SOFTFP void (*ScalingCall)(float *, float, float, float);
static ScalingCall matrix_scaling;
static void (*matrix_product)(float *, const float *, const float *);
static float *palette_waits;               /* the table prepared last, not listed yet */
static struct { const char *pose; unsigned stamp; } palette_pose[PALETTE_POSES];
static unsigned palette_stamp = 1, palettes_open;
static void palette_build(float *table) {
    PaletteWork w;
    memcpy(&w, table, sizeof(w));
    for (uint32_t i = 0; i < w.count; ++i, table += 16) {
        const float *bone = (const float *)(w.pose + ((uint32_t)w.bones[i] << 6));
        const uint32_t part = FIELD(w.entries + i * 16u, 8, uint32_t);
        if (part < w.materials_held) {
            const char *material = w.materials + ((uint32_t)w.material[part] << 8);
            if (FIELD(material, 36, uint8_t)) { memset(table, 0, 64); table[0] = table[5] = table[10] = 1.0f; }
            else {
                float size[16] __attribute__((aligned(16)));
                matrix_scaling(size, FIELD(material, 92, float), FIELD(material, 96, float), FIELD(material, 100, float));
                matrix_product(table, size, bone);
            }
        } else memcpy(table, bone, 64);
        table[3] = table[7] = table[11] = 0.0f; table[15] = 1.0f;
    }
}
/* One part of any mesh on offer. 0: there is none. */
static int skin_help(void) {
    for (unsigned i = 0; i < SKIN_SHARES; ++i) {
        struct SkinShare *s = &skin_shares[i];
        unsigned t = atomic_load(&s->ticket);
        while ((t & 255u) < ((t >> 8) & 255u)) {
            if (!atomic_compare_exchange_weak(&s->ticket, &t, t + 1u)) continue;
            const unsigned from = (t & 255u) * s->size, to = from + s->size;
            skin_vertices(s->job, from, to < s->vertices ? to : s->vertices);
            if (atomic_fetch_sub_explicit(&s->left, 1u, memory_order_acq_rel) == 1u) {
                void *context = s->job->context;
                atomic_store_explicit(&s->used, 0, memory_order_release);
                skin_job_done(context, 1);
                skin_count_done();
            }
            return 1;
        }
    }
    return 0;
}
/* Offer a mesh in parts. 0: too small or no place left, run it whole. */
static int skin_offer(const SkinJob *job) {
    const uint32_t count = FIELD(job->source, 456, uint32_t);
    const SkinRun *run = FIELD(job->source, 464, const SkinRun *);
    unsigned vertices = 0;
    for (uint32_t i = job->first; i < count; ++i) vertices += run[i].count;
    if (vertices < 2u * SKIN_PART || vertices > 1000000u) return 0;
    for (unsigned i = 0; i < SKIN_SHARES; ++i) {
        struct SkinShare *s = &skin_shares[i];
        int unused = 0;
        if (!atomic_compare_exchange_strong(&s->used, &unused, 1)) continue;
        unsigned size = SKIN_PART;
        while (vertices > size * SKIN_PARTS) size *= 2u;
        const unsigned parts = (vertices + size - 1u) / size;
        s->job = job; s->vertices = vertices; s->size = size;
        atomic_store(&s->left, parts);
        atomic_store(&s->ticket, ((atomic_load(&s->ticket) >> 16) + 1u) << 16 | parts << 8);
        STAT(atomic_fetch_add_explicit(&skin_cut, 1u, memory_order_relaxed));
        /* Wake whoever could help: the game thread if it waits, a helper if one sleeps. */
        if (atomic_exchange(&skin_waiting, 0) && skin_idle >= 0) (void)sceKernelSignalSema(skin_idle, 1);
        if (skin_helpers > 0 && (int)atomic_load(&skin_drains) < atomic_load_explicit(&skin_helpers_ready, memory_order_acquire)) {
            atomic_fetch_add_explicit(&skin_drains, 1, memory_order_relaxed);
            if (sceKernelSignalSema(skin_wake, 1) < 0) atomic_fetch_sub_explicit(&skin_drains, 1, memory_order_relaxed);
        }
        return 1;
    }
    return 0;
}

static unsigned skin_run(void *thread) {
    unsigned ran = 0, at = atomic_load_explicit(&skin_taken, memory_order_relaxed);
    while (at != atomic_load_explicit(&skin_put, memory_order_acquire)) {
        const uintptr_t listed = (uintptr_t)skin_list[at % SKIN_RING].call;
        void *data = skin_list[at % SKIN_RING].data;
        const JobCall call = (JobCall)(listed & ~(uintptr_t)PALETTE_WAITS);
        if (!atomic_compare_exchange_weak_explicit(&skin_taken, &at, at + 1u, memory_order_acq_rel, memory_order_relaxed)) continue;
        ++ran;
        if (listed & PALETTE_WAITS) palette_build((float *)(uintptr_t)((const SkinJob *)data)->bones);
        if ((uintptr_t)call == skin_job_native && (enabled & CROWD_SPLIT) && skin_offer((const SkinJob *)data)) {
            while (skin_help()) { }
        } else {
            call(data, thread);
            skin_count_done();
        }
        at = atomic_load_explicit(&skin_taken, memory_order_relaxed);
    }
    while (skin_help()) { }
    return ran;
}
static void skin_drain(void *unused, void *thread) {
    (void)unused;
#ifdef DEBUG_SOLOADER
    const uint32_t start = (uint32_t)sceKernelGetSystemTimeWide();
    atomic_fetch_add_explicit(&skin_late_us, start - skin_posted, memory_order_relaxed);
    unsigned ran = skin_run(thread);
#else
    (void)skin_run(thread);
#endif
    atomic_fetch_sub_explicit(&skin_drains, 1, memory_order_release);
    /* A mesh listed after the last look and before the line above. */
#ifdef DEBUG_SOLOADER
    ran += skin_run(thread);
    atomic_fetch_add_explicit(&skin_busy_us, (uint32_t)sceKernelGetSystemTimeWide() - start, memory_order_relaxed);
    atomic_fetch_add_explicit(&skin_helped, ran, memory_order_relaxed);
#else
    (void)skin_run(thread);
#endif
}
static void *skin_helper(void *arg) {
    (void)arg;
    __asm__ volatile("vmsr fpscr, %0" : : "r"(skin_fpscr));
    /* The same start as an engine thread: storage of its own. */
    if (!tls_thread_get()) return NULL;
    (void)sceKernelChangeThreadPriority(0, SKIN_PRIORITY);
    atomic_fetch_add_explicit(&skin_helpers_ready, 1, memory_order_release);
    for (;;) {
        if (sceKernelWaitSema(skin_wake, 1, NULL) < 0) return NULL;
        skin_drain(NULL, NULL);
    }
}
static void skin_start_helpers(void) {
    skin_helpers = -1;
    if (!(enabled & CROWD_TLS)) return;
    skin_idle = sceKernelCreateSema("mcsm_skin_idle", 0, 0, 1, NULL);
    if (skin_idle < 0) return;
    skin_wake = sceKernelCreateSema("mcsm_skin", 0, 0, 0x7fff, NULL);
    if (skin_wake < 0) return;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(skin_fpscr));
    int started = 0;
    for (int i = 0; i < SKIN_HELPERS; ++i) {
        pthread_t thread;
        if (pthread_create_soloader(&thread, NULL, skin_helper, NULL) == 0) ++started;
    }
    if (started) skin_helpers = started;
    _log_print(LT_INFO, "CROWD: %d skinning helpers started", started);
}
static void skin_async(void **handle, void *scheduler, JobCall call, void *data, int type, JobKey key, int flags) {
    uintptr_t listed = (uintptr_t)call;
    float *const table = palette_waits;
    palette_waits = NULL;
    if (table) {
        if ((enabled & CROWD_SKIN) && skin_frame < SKIN_RING - 8 && listed == skin_job_native && ((const SkinJob *)data)->bones == table) { listed |= PALETTE_WAITS; ++palettes_open; }
        else palette_build(table);
    }
    if (!(enabled & CROWD_SKIN) || skin_frame >= SKIN_RING - 8) {
        job_async(handle, scheduler, call, data, type, key, flags);
        return;
    }
    ++skin_frame; STAT(skin_meshes++);
    const unsigned at = atomic_load_explicit(&skin_put, memory_order_relaxed);
    skin_list[at % SKIN_RING].call = (JobCall)listed; skin_list[at % SKIN_RING].data = data;
    atomic_store_explicit(&skin_put, at + 1u, memory_order_release);
    const unsigned running = atomic_load_explicit(&skin_drains, memory_order_acquire);
    const unsigned waiting = at + 1u - atomic_load_explicit(&skin_taken, memory_order_relaxed);
    /* Skinning outruns the game thread: waking a helper for every few meshes
     * means fifty wake-ups a frame. Let a batch collect first. */
    const unsigned batch = enabled & CROWD_MESH ? 12u + 20u * running : running ? 4u * running + 1u : 1u;
    const int own = !(enabled & CROWD_SKINLOW);
    if (own && !skin_helpers) skin_start_helpers();
    const int ready = own && skin_helpers > 0 ? atomic_load_explicit(&skin_helpers_ready, memory_order_acquire) : 0;
    if (ready > 0 && waiting >= batch) {
        *handle = NULL;
        if (running < (unsigned)ready) {
            atomic_fetch_add_explicit(&skin_drains, 1, memory_order_relaxed);
            STAT(skin_jobs++);
#ifdef DEBUG_SOLOADER
            skin_posted = (uint32_t)sceKernelGetSystemTimeWide();
#endif
            if (sceKernelSignalSema(skin_wake, 1) < 0) atomic_fetch_sub_explicit(&skin_drains, 1, memory_order_relaxed);
        }
    } else if (ready > 0) {
        *handle = NULL;
    } else if (running < SKIN_DRAINS && waiting >= batch) {
        atomic_fetch_add_explicit(&skin_drains, 1, memory_order_relaxed);
        STAT(skin_jobs++);
#ifdef DEBUG_SOLOADER
        skin_posted = (uint32_t)sceKernelGetSystemTimeWide();
#endif
        job_async(handle, scheduler, skin_drain, NULL, type, key, flags);
        /* No job, no drain; the meshes are still run before the wait. */
        if (!*handle) atomic_fetch_sub_explicit(&skin_drains, 1, memory_order_relaxed);
    } else *handle = NULL;
}
/* A helper of our own is no engine job, so RenderJobManager::End does not wait
 * for it: the frame must not go on while a mesh is still being written. The
 * game thread has taken every mesh nobody started; what is left is at most one
 * mesh per helper, already running, and parts of that if it is a large one. */
static void skin_wait_done(void) {
    for (;;) {
        const unsigned put = atomic_load_explicit(&skin_put, memory_order_acquire);
        if (atomic_load_explicit(&skin_finished, memory_order_acquire) == put) return;
        if (skin_help()) continue;
        if (skin_idle < 0) { sceKernelDelayThread(50); continue; }
        atomic_store(&skin_waiting, 1);
        if (skin_help()) continue; /* offered just before the line above */
        if (atomic_load_explicit(&skin_finished, memory_order_acquire) == put) {
            atomic_store_explicit(&skin_waiting, 0, memory_order_relaxed);
            return;
        }
        /* The timeout only guards against a lost wake-up; a stale count just loops. */
        SceUInt timeout = 2000;
        (void)sceKernelWaitSema(skin_idle, 1, &timeout);
    }
}
/* A character that others share its skeleton with can be posed once more while
 * the frame is being drawn (it was off screen, the other one was not). All
 * tables that still need the old pose are finished first. */
static void palettes_settle(const void *skeleton) {
    if (!palettes_open) return;
    const char *pose = FIELD(skeleton, 20, const char *);
    const unsigned i = (unsigned)((uintptr_t)pose >> 6 ^ (uintptr_t)pose >> 13) % PALETTE_POSES;
    if (palette_pose[i].pose != pose || palette_pose[i].stamp != palette_stamp) return;
    (void)skin_run(NULL);
    skin_wait_done();
    palettes_open = 0; ++palette_stamp;
}
static void (*skeleton_pose)(void *), (*skeleton_root)(void *);
static void palettes_pose(void *skeleton) { palettes_settle(skeleton); skeleton_pose(skeleton); }
static void palettes_root(void *skeleton) { palettes_settle(skeleton); skeleton_root(skeleton); }
/* DoSoftwareSkinning at the start of its loop over the bones; `frame` is its
 * frame pointer. Vertex animation uses the table at once. */
static void palette_prepare(const char *frame, const void *skeleton) {
    palette_waits = NULL;
    const int count = FIELD(frame, -148, int);
    float *const table = FIELD(frame, -192, float *);
    if (count <= 0) return;
    const uintptr_t instance = FIELD(frame, -144, uintptr_t), mesh = FIELD(frame, -152, uintptr_t), object = FIELD(frame, -180, uintptr_t);
    const PaletteWork w = { FIELD(skeleton, 20, const char *), FIELD(mesh, 480, const char *), FIELD(object, 500, const char *),
                            FIELD(instance, 348, const int *), FIELD(instance, 76, const int *), (uint32_t)count, FIELD(instance, 68, uint32_t) };
    memcpy(table, &w, sizeof(w));
    const unsigned i = (unsigned)((uintptr_t)w.pose >> 6 ^ (uintptr_t)w.pose >> 13) % PALETTE_POSES;
    if (FIELD(instance, 308, int) || !(enabled & CROWD_SKIN) || (palette_pose[i].stamp == palette_stamp && palette_pose[i].pose != w.pose)) {
        palette_build(table);
        return;
    }
    palette_pose[i].pose = w.pose; palette_pose[i].stamp = palette_stamp;
    palette_waits = table;
}
static void skin_end(void *manager) {
#ifdef DEBUG_SOLOADER
    const uint64_t t = sceKernelGetProcessTimeWide();
    skin_mine += skin_run(NULL);
    skin_wait_done();
    job_manager_end(manager);
    skin_end_us += (unsigned)(sceKernelGetProcessTimeWide() - t);
    if (++skin_frames == 300) {
        const unsigned jobs = skin_jobs ? skin_jobs : 1u;
        _log_print(LT_INFO, "CROWD: skinning per frame x10: meshes=%u jobs=%u on game thread=%u helpers=%u | end=%uus | helper start %uus, runs %uus | cut=%u | flags=0x%X", skin_meshes / 30u,
                   skin_jobs / 30u, skin_mine / 30u, atomic_load(&skin_helped) / 30u, skin_end_us / 300u,
                   atomic_load(&skin_late_us) / jobs, atomic_load(&skin_busy_us) / jobs, atomic_load(&skin_cut) / 30u, enabled);
        atomic_store(&skin_cut, 0);
        skin_meshes = skin_jobs = skin_mine = skin_frames = skin_end_us = 0;
        atomic_store(&skin_late_us, 0); atomic_store(&skin_busy_us, 0); atomic_store(&skin_helped, 0);
    }
#else
    (void)skin_run(NULL);
    skin_wait_done();
    job_manager_end(manager);
#endif
    skin_frame = 0; palettes_open = 0; ++palette_stamp;
}
#define SKIN_LOOP(N) \
    static SkinCall skin_native_##N; \
    static void skin_loop_##N(void *mesh, char *out, const char *in, uint32_t is, uint32_t os, const float *bones, uint32_t count, const SkinRun *run) { \
        if (!(enabled & CROWD_SKINFAST) || !mcsm_skin_run(N, out, in, is, os, bones, count, run)) skin_native_##N(mesh, out, in, is, os, bones, count, run); \
    }
SKIN_LOOP(1) SKIN_LOOP(2) SKIN_LOOP(3) SKIN_LOOP(4)
__attribute__((noinline)) static int install_skin_loops(void) {
    static const uint32_t one[] = { 0xe92d4010u, 0xe59dc014u, 0xe59d000cu }, two[] = { 0xe92d4030u, 0xed2d8b10u, 0xe24dd024u },
                          three[] = { 0xe92d4070u, 0xed2d8b10u, 0xe24dd070u }, four[] = { 0xe92d40f0u, 0xed2d8b10u, 0xe24dd0c4u };
#define SKIN_NAME(N) "_ZN17RenderObject_Mesh19DoSkinning" #N "_N1_NeonEPS_PcPKcjjPK7Matrix4jRKN7D3DMesh13SkinningEntryE"
    const uintptr_t a = symbol_at(SKIN_NAME(1), 0x5887f0u, one, 3), b = symbol_at(SKIN_NAME(2), 0x5888d8u, two, 3);
    const uintptr_t c = symbol_at(SKIN_NAME(3), 0x588a48u, three, 3), d = symbol_at(SKIN_NAME(4), 0x588c40u, four, 3);
    if (!a || !b || !c || !d) return 0;
    return (skin_native_1 = (SkinCall)replace_function(a, (void *)skin_loop_1)) && (skin_native_2 = (SkinCall)replace_function(b, (void *)skin_loop_2)) &&
           (skin_native_3 = (SkinCall)replace_function(c, (void *)skin_loop_3)) && (skin_native_4 = (SkinCall)replace_function(d, (void *)skin_loop_4));
}
/* Only with the list above: cut meshes are offered from there. */
__attribute__((noinline)) static int install_split(void) {
    static const uint32_t job[] = { 0xe92d4ff0u, 0xe24dd01cu, 0xe5907014u, 0xe1a06000u, 0xe590b00cu, 0xe5903020u }, done[] = { 0xe3510000u, 0x0a00000fu, 0xe2803010u };
    const uintptr_t at = symbol_at("_ZN17RenderObject_Mesh14_DoSkinningJobEPvP9JobThread", 0xac4868u, job, 6);
    skin_job_done = (void (*)(void *, int))symbol_at("_ZN10JobContext7ConsumeEb", 0x567024u, done, 3);
    if (!at || !skin_job_done) return 0;
    skin_job_native = at;
    return 1;
}
/* The loop at +0x288 (after mcsm_animation_skin_patch has taken out the pass
 * before it) up to +0x3ac: a call in its place. What follows only reads r8, sl,
 * fp and the stack. */
__attribute__((noinline)) static int install_palettes(void) {
    static const uint32_t loop[] = { 0xe51b3094u, 0xe3530000u, 0x0a000045u, 0xe24b308cu, 0xe3a07000u, 0xe50b30a4u, 0xe3a06000u, 0xe51b50c0u, 0xea000025u, 0xe51b3090u },
        then[] = { 0xe51b30a8u, 0xe3530003u, 0x0a0002d5u }, scaling[] = { 0xe3a0c000u, 0xe5801000u, 0xe52de004u }, product[] = { 0xed2d8b10u, 0xec910b10u },
        pose[] = { 0xe92d4ff0u, 0xe3a01001u };
    const uintptr_t base = engine->text_base, at = base + 0xac87f4u, on = base + 0xac8918u;
    const uintptr_t s = symbol_at("_Z13MatrixScalingP7Matrix4fff", 0xa7c3f0u, scaling, 3), m = symbol_at("_ZNK7Matrix4mlERKS_", 0xa7c034u, product, 2);
    const uintptr_t p = symbol_at("_ZN16SkeletonInstance16_UpdateAnimationEv", 0x8d9cbcu, pose, 2), r = so_symbol(engine, "_ZN16SkeletonInstance11_UpdateRootEv");
    if (left_out_of_r349(4) || !skin_job_native || !s || !m || !p || r - base != 0x8da1c0u || !so_text_range_valid(engine, at, sizeof(loop)) || memcmp((const void *)at, loop, sizeof(loop)) ||
        memcmp((const void *)on, then, sizeof(then))) return 0;
    matrix_scaling = (ScalingCall)s;
    matrix_product = (void (*)(float *, const float *, const float *))m;
    skeleton_pose = (void (*)(void *))p; skeleton_root = (void (*)(void *))r;
    const uintptr_t island = so_alloc_arena(engine, 0, at, 28);
    const intptr_t delta = (intptr_t)island - (intptr_t)at - 8;
    if (!island || (island & 3u) || delta < -33554432 || delta > 33554428) return 0;
    /* The guards first: a table is only left for later once both are in. */
    if (!redirect_call(base + 0x8da18cu, p, (void *)palettes_pose) || !redirect_call(base + 0x8da19cu, r, (void *)palettes_root)) return 0;
    const uint32_t code[7] = { 0xe1a0000bu, 0xe1a01009u, 0xe59fc004u, 0xe12fff3cu, 0xe59ff000u, (uint32_t)(uintptr_t)palette_prepare, (uint32_t)on };
    write_code(island, code, 7);
    const uint32_t branch = 0xea000000u | (((uint32_t)delta >> 2) & 0xffffffu);
    write_code(at, &branch, 1);
    return 1;
}
static int install_skin(void) {
    const uintptr_t base = engine->text_base;
    const uintptr_t async = so_symbol(engine, "_ZN12JobScheduler12AsyncExecuteEPFvPvP9JobThreadES0_NS_7JobTypeE14JobPriorityKeyi");
    const uintptr_t end = so_symbol(engine, "_ZN16RenderJobManager3EndEv");
    if (async - base != 0x56d478u || end - base != 0xad841cu) return 0;
    job_async = (JobAsync)async;
    job_manager_end = (void (*)(void *))end;
    /* The wait first: a listed mesh always has somebody to run it. */
    return redirect_call(base + 0xaa0f8cu, end, (void *)skin_end) &&
           redirect_call(base + 0xac937cu, async, (void *)skin_async);
}

/* ---- reading ahead for the drawing loop ---------------------------------- */

/* The game thread prepares several hundred meshes a frame, one after another,
 * and much of that time is spent waiting for main memory: triangle sets,
 * texture slots and "last used" notes are scattered over the whole heap. A
 * spare core walks the same list a little ahead and only reads, which brings
 * the data into the cache all cores share. Nothing is decided or written here,
 * so being late, early or wrong costs time and nothing else. Every address is
 * checked against the heap's own memory block before it is followed. */
enum { WARM_AHEAD = 20, WARM_LEAST = 24 };
static struct { uintptr_t list; unsigned count; } warm_job;
static atomic_uint warm_at, warm_round;
static uintptr_t warm_low, warm_high, warm_vtable;
static SceUID warm_wake = -1;
static int warm_started;
#ifdef DEBUG_SOLOADER
static unsigned warm_done, warm_passed, warm_us, warm_rounds, warm_objects;
#endif

static inline int warm_ok(uintptr_t p, unsigned bytes) { return !(p & 3u) && p >= warm_low && p < warm_high && warm_high - p >= bytes; }
static inline void warm_lines(uintptr_t p, unsigned bytes) {
    if (!warm_ok(p, bytes)) return;
    for (uintptr_t at = p & ~31u; at < p + bytes; at += 32) __builtin_prefetch((const void *)at);
}
static inline uintptr_t warm_word(uintptr_t p) { return warm_ok(p, 4) ? *(const volatile uintptr_t *)p : 0; }
static inline unsigned warm_count(uintptr_t p, unsigned most) { const unsigned n = (unsigned)warm_word(p); return n > most ? 0 : n; }
static void warm_resource(uintptr_t at) { const uintptr_t r = warm_word(at); if (r) warm_lines(r + 12, 4); }

static void warm_mesh(uintptr_t mesh) {
    if (!warm_ok(mesh, 1140)) return;
    warm_lines(mesh, 1140);
    if (!*(const volatile uint8_t *)(mesh + 814)) return;
    const unsigned more = warm_count(mesh + 472, 32);
    const uintptr_t array = warm_word(mesh + 480);
    warm_lines(array, more * 412u);
    const uintptr_t materials = warm_word(mesh + 724);
    warm_lines(materials, warm_count(mesh + 716, 64) * 208u);
    for (unsigned kind = 0; kind < 14; ++kind) {
        const unsigned n = warm_count(mesh + 492 + kind * 16u, 64);
        const uintptr_t slots = n ? warm_word(mesh + 500 + kind * 16u) : 0;
        if (!warm_ok(slots, n * 256u)) continue;
        if (!kind) warm_lines(slots, n * 256u);
        else for (unsigned i = 0; i < n; ++i) { warm_lines(slots + i * 256u + 36, 4); warm_lines(slots + i * 256u + 236, 12); }
        for (unsigned i = 0; i < n; ++i) { const uintptr_t handle = warm_word(slots + i * 256u + 244); if (handle) warm_lines(handle + 28, 20); }
    }
    for (unsigned i = 0; i <= more; ++i) {
        const uintptr_t instance = i ? array + (i - 1u) * 412u : mesh + 56;
        if (!warm_ok(instance, 412) || !*(const volatile uint8_t *)(instance + 410)) continue;
        warm_lines(warm_word(instance + 300), warm_count(instance + 292, 128) * 60u);
        const uintptr_t handle = warm_word(instance + 44), data = handle ? warm_word(handle + 28) : 0;
        static const uint16_t stamped[] = { 356, 360, 364, 368, 380, 384, 388, 392, 396, 400 };
        if (marks_late) warm_resource(instance + 364); /* the buffer to skin into; nobody reads the others' notes now */
        else for (unsigned k = 0; k < sizeof(stamped) / sizeof(stamped[0]); ++k) warm_resource(instance + stamped[k]);
        if (!warm_ok(data, 460)) continue;
        warm_lines(data, 200);
        if (!marks_late) for (unsigned k = 88; k <= 120; k += 4) if (k != 100) warm_resource(data + k);
        const unsigned sets = warm_count(data + 168, 128);
        const uintptr_t set = warm_word(data + 176);
        for (unsigned k = 0; k < sets; ++k) { warm_lines(set + k * 324u, 12); warm_lines(set + k * 324u + 88, 4); warm_lines(set + k * 324u + 148, 16); warm_lines(set + k * 324u + 252, 60); }
    }
}
static void *warm_helper(void *unused) {
    (void)unused;
    (void)sceKernelChangeThreadPriority(0, 170); /* after everything that has real work */
    for (;;) {
        if (sceKernelWaitSema(warm_wake, 1, NULL) < 0) return NULL;
        const unsigned round = atomic_load_explicit(&warm_round, memory_order_acquire);
        const uintptr_t list = warm_job.list;
        const unsigned count = warm_job.count;
        const uint64_t t = sceKernelGetProcessTimeWide(); (void)t;
        for (unsigned i = 1; i < count; ++i) {
            unsigned at;
            while ((at = atomic_load_explicit(&warm_at, memory_order_relaxed)) + WARM_AHEAD < i) {
                if (atomic_load_explicit(&warm_round, memory_order_relaxed) != round) break;
                sceKernelDelayThread(100);
            }
            if (atomic_load_explicit(&warm_round, memory_order_relaxed) != round) break;
            if (i <= at) { STAT(warm_passed += at + 1u - i); i = at + 1u; if (i >= count) break; }
            const uintptr_t object = warm_word(list + i * 24u);
            if (warm_word(object) != warm_vtable) continue;
            if (!warm_word(warm_word(list + i * 24u + 16u))) continue;
            warm_mesh(object - 16u);
            STAT(warm_done++);
        }
        STAT(warm_us += (unsigned)(sceKernelGetProcessTimeWide() - t));
    }
}
static int warm_start(uintptr_t inside) {
    warm_started = -1;
    SceKernelMemBlockInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (sceKernelGetMemBlockInfoByAddr((void *)inside, &info) < 0 || !info.mappedBase || info.mappedSize < 0x1000000u) {
        _log_print(LT_WARN, "CROWD: no read-ahead, the scene list is not in the main heap");
        return 0;
    }
    warm_low = (uintptr_t)info.mappedBase; warm_high = warm_low + info.mappedSize;
    warm_wake = sceKernelCreateSema("mcsm_warm", 0, 0, 1, NULL);
    pthread_t thread;
    if (warm_wake < 0 || pthread_create_soloader(&thread, NULL, warm_helper, NULL) != 0) return 0;
    _log_print(LT_INFO, "CROWD: reading ahead inside 0x%08X-0x%08X", (unsigned)warm_low, (unsigned)warm_high);
    return warm_started = 1;
}
#ifdef DEBUG_SOLOADER
/* Which models a frame's work goes to, and where they stand. */
static void heavy_report(const void *scene) {
    const int n = FIELD(scene, 32, int);
    const float *(*where)(const void *) = (const float *(*)(const void *))so_symbol(engine, "_ZNK5Agent17GetWorldTransformEv");
    _log_print(LT_INFO, "HEAVY: %d objects", n);
    for (int i = 0; i < n; ++i) {
        const uintptr_t object = FIELD(FIELD(scene, 20, uintptr_t) + (unsigned)i * 24u, 0, uintptr_t);
        if (FIELD(object, 0, uintptr_t) != warm_vtable) continue;
        const uintptr_t mesh = object - 16u, agent = FIELD(mesh, 484, uintptr_t);
        const char *name = agent ? FIELD(agent, 40, const char *) : NULL;
        if (!name || (!strstr(name, "ither") && !strstr(name, "entacle") && !strstr(name, "esse") && !strstr(name, "ebris"))) continue;
        char line[480]; int used = 0; unsigned parts = 0;
        const unsigned more = FIELD(mesh, 472, unsigned) > 32u ? 0 : FIELD(mesh, 472, unsigned);
        for (unsigned k = 0; k <= more && used < 380; ++k) {
            const uintptr_t instance = k ? FIELD(mesh, 480, uintptr_t) + (k - 1u) * 412u : mesh + 56;
            const uintptr_t handle = FIELD(instance, 44, uintptr_t);
            if (!handle || !FIELD(handle, 28, uintptr_t) || !FIELD(instance, 410, uint8_t)) continue;
            used += snprintf(line + used, sizeof(line) - (size_t)used, " %08X%08X", (unsigned)FIELD(handle, 20, uint32_t), (unsigned)FIELD(handle, 16, uint32_t)); ++parts;
        }
        const float *at = where((const void *)agent);
        if (parts) _log_print(LT_INFO, "HEAVY: %s hidden=%u draw=%u at %.1f %.1f %.1f |%s", name, FIELD(agent, 144, uint8_t), FIELD(mesh, 814, uint8_t), (double)at[4], (double)at[5], (double)at[6], line);
    }
}
#endif
/* The model that is being drawn, and whether it left early (see leave_unseen). */
static int scene_running;
static void *left_early;
static uintptr_t size_instance; /* a part whose size is known already */
static void left_restore(void);
/* GameRender::RenderScene: the same loop, and it says where it is. */
static void render_scene(void *scene, void *parameters) {
    const unsigned count = FIELD(scene, 32, unsigned);
    int warm = (enabled & CROWD_WARM) && count >= WARM_LEAST && (int)count > 0;
    if (warm && !warm_started) (void)warm_start(FIELD(scene, 20, uintptr_t));
    warm = warm && warm_started > 0;
    if (warm) {
        warm_job.list = FIELD(scene, 20, uintptr_t); warm_job.count = count;
        atomic_store_explicit(&warm_at, 0, memory_order_relaxed);
        atomic_fetch_add_explicit(&warm_round, 1, memory_order_release);
        (void)sceKernelSignalSema(warm_wake, 1);
    }
#ifdef DEBUG_SOLOADER
    if ((g_mcsm_eye_mode & 32) && FIELD(scene, 32, int) > 20) { heavy_report(scene); g_mcsm_eye_mode &= ~32; }
#endif
    scene_running = 1; left_early = NULL;
    for (int i = 0; i < FIELD(scene, 32, int); ++i) {
        const uintptr_t entry = FIELD(scene, 20, uintptr_t) + (unsigned)i * 24u;
        void *object = (void *)FIELD(entry, 0, uintptr_t);
        if (warm) atomic_store_explicit(&warm_at, (unsigned)i, memory_order_relaxed);
        size_instance = 0;
#ifdef DEBUG_SOLOADER
        if (g_mcsm_no_outline && FIELD(object, 0, uintptr_t) == warm_vtable && FIELD((uintptr_t)object - 16u, 1088, uint8_t)) {
            const uintptr_t agent = FIELD((uintptr_t)object - 16u, 484, uintptr_t);
            const char *name = agent ? FIELD(agent, 40, const char *) : NULL;
            if (name && (!strncmp(name, "adv_", 4) || !strncmp(name, "obj_", 4) || !strncmp(name, "fx_", 3))) {
                FIELD((uintptr_t)object - 16u, 1088, uint8_t) = 0;
                ((void (*)(void *, void *, void *))FIELD(FIELD(object, 0, uintptr_t), 12, uintptr_t))(object, (void *)(entry + 16u), parameters);
                FIELD((uintptr_t)object - 16u, 1088, uint8_t) = 1;
                continue;
            }
        }
#endif
        ((void (*)(void *, void *, void *))FIELD(FIELD(object, 0, uintptr_t), 12, uintptr_t))(object, (void *)(entry + 16u), parameters);
        if (left_early) left_restore();
    }
    scene_running = 0;
    if (warm) atomic_fetch_add_explicit(&warm_round, 1, memory_order_relaxed);
#ifdef DEBUG_SOLOADER
    if (warm) warm_objects += count;
    if (warm && ++warm_rounds == 300) {
        _log_print(LT_INFO, "CROWD: read-ahead per pass: objects=%u meshes=%u overtaken=%u helper=%uus", warm_objects / 300u, warm_done / 300u, warm_passed / 300u, warm_us / 300u);
        warm_rounds = warm_objects = warm_done = warm_passed = warm_us = 0;
    }
#endif
}
static int install_warm(void) {
    const uintptr_t base = engine->text_base;
    const uintptr_t native = so_symbol(engine, "_ZN10GameRender11RenderSceneER18RenderSceneContextRK16RenderParameters");
    const uintptr_t render = so_symbol(engine, "_ZThn16_N17RenderObject_Mesh6RenderERK9PagedListIP15RenderSceneViewLi4EERK16RenderParameters");
    const uintptr_t table = so_symbol(engine, "_ZTV17RenderObject_Mesh");
    if (native - base != 0xa9dd98u || render - base != 0xac42ecu || !table) return 0;
    /* The part of the table for the drawing interface: its fourth entry draws. */
    for (unsigned i = 3; i < 64 && !warm_vtable; ++i) if (((const uintptr_t *)table)[i] == render) warm_vtable = table + (i - 3u) * 4u;
    return warm_vtable && redirect_call(base + 0xaa0e24u, native, (void *)render_scene);
}

/* ---- models too small to see ---------------------------------------------- */

/* A character is about thirty small models, each with its own draw. In a wide
 * shot of a crowd (Episode 4 opens with one: 900 draws) belts, hair and eyes are
 * a pixel large and cost as much as they do in a close-up. A model is left out
 * when every one of its parts stays below SMALL_PIXELS around its centre, in
 * every view. The engine already keeps a sphere per part, and the planes of each
 * view in the object's own space: the first is the near plane, so its value is
 * the distance, and its angle to the side planes is the field of view. */
#define SMALL_PIXELS 1.25f
/* Far characters. Every part of a character (head, hair, torso, legs...) is a
 * model of its own and each one is drawn a second time for its outline. On a
 * figure a few dozen pixels tall that outline is a pixel wide, so below
 * far_outline pixels of height the parts are drawn without it. All parts of a
 * character stand on the same origin (its feet) and are about FIGURE units
 * tall together, so they all switch at the same distance. 0 = always outlined. */
#define FIGURE 2.0f
static volatile float far_outline;
void mcsm_far_outline_px(int px) { far_outline = px > 0 && px <= 200 ? (float)px : 0.0f; }
typedef struct { void *view; unsigned unused[2]; float plane[6][4]; float rest[3]; } SmallView; /* 120 bytes */
_Static_assert(sizeof(SmallView) == 120, "one view of a drawn object");
typedef void (*MeshCall)(void *, const void *, const char *, void *, const void *, const SmallView *, int, void *);
static MeshCall mesh_native;
#ifdef DEBUG_SOLOADER
static unsigned small_early, small_seen, small_left, small_sizes[6], small_frame, small_frames, far_plain, far_characters;
#endif
/* Largest radius in pixels of any part, or a huge number when that is unclear. */
static float small_size(uintptr_t mesh, uintptr_t instance, const SmallView *view, int views) {
    const uintptr_t handle = FIELD(instance, 44, uintptr_t), model = handle ? FIELD(handle, 28, uintptr_t) : 0;
    const float scale = FIELD(mesh, 864, float);
    if (!model || views <= 0 || !view || !(scale > 0.0f)) return 1e9f;
    const unsigned parts = FIELD(model, 168, unsigned);
    const uintptr_t part = FIELD(model, 176, uintptr_t);
    if (!parts || parts > 64u || !part) return 1e9f;
    const int skinned = (FIELD(model, 20, unsigned) & 0x800000u) != 0;
    float largest = 0.0f;
    for (int v = 0; v < views; ++v) {
        const float *n = view[v].plane[0], *a = view[v].plane[1], *b = view[v].plane[3];
        float up = n[0] * a[0] + n[1] * a[1] + n[2] * a[2], side = n[0] * b[0] + n[1] * b[1] + n[2] * b[2];
        up *= up; side *= side;
        if (side < up) up = side;                       /* the narrower one is the height */
        if (!(up > 0.0004f) || !(up < 0.9f)) return 1e9f; /* no perspective camera */
        const float lens = (1.0f - up) / up * (272.0f * 272.0f);
        for (unsigned i = 0; i < parts; ++i) {
            const float *c = &FIELD(part + i * 324u, 148, float);
            const float radius = c[3] * scale;
            /* Bones move a part away from where the model has it, by no more than
             * the size of a character. */
            const float off = skinned ? -2.0f : (n[0] * c[0] + n[1] * c[1] + n[2] * c[2]) * scale - radius;
            const float far = n[3] + off;
            if (!(far > 4.0f) || !(radius > 0.0f)) return 1e9f;
            if (skinned && !((c[0] * c[0] + c[1] * c[1] + c[2] * c[2]) * scale * scale < 9.0f)) return 1e9f;
            const float size = radius * radius / (far * far) * lens;
            if (size > largest) largest = size;
#ifndef DEBUG_SOLOADER
            if (largest >= SMALL_PIXELS * SMALL_PIXELS) return largest;
#endif
        }
    }
    return largest; /* squared */
}
/* Height in pixels (squared) of a whole character standing at this model's
 * origin, the largest in any view; a huge number for anything that is not a
 * part of a character-sized skinned figure, or when that is unclear. */
static float figure_size(uintptr_t mesh, uintptr_t instance, const SmallView *view, int views) {
    const uintptr_t handle = FIELD(instance, 44, uintptr_t), model = handle ? FIELD(handle, 28, uintptr_t) : 0;
    const float scale = FIELD(mesh, 864, float);
    if (!model || views <= 0 || !view || !(scale > 0.0f) || !(FIELD(model, 20, unsigned) & 0x800000u)) return 1e9f;
    const unsigned parts = FIELD(model, 168, unsigned);
    const uintptr_t part = FIELD(model, 176, uintptr_t);
    if (!parts || parts > 64u || !part) return 1e9f;
    /* Wither Storm pieces, ghasts and dragons are skinned too but far larger. */
    for (unsigned i = 0; i < parts; ++i) {
        const float *c = &FIELD(part + i * 324u, 148, float);
        if (!((c[0] * c[0] + c[1] * c[1] + c[2] * c[2]) * scale * scale < 2.25f * FIGURE * FIGURE) || !(c[3] > 0.0f) || !(c[3] * scale <= 0.75f * FIGURE)) return 1e9f;
    }
    float largest = 0.0f;
    for (int v = 0; v < views; ++v) {
        const float *n = view[v].plane[0], *a = view[v].plane[1], *b = view[v].plane[3];
        float up = n[0] * a[0] + n[1] * a[1] + n[2] * a[2], side = n[0] * b[0] + n[1] * b[1] + n[2] * b[2];
        up *= up; side *= side;
        if (side < up) up = side;
        if (!(up > 0.0004f) || !(up < 0.9f)) return 1e9f;
        const float lens = (1.0f - up) / up * (272.0f * 272.0f);
        /* The nearest the figure can come: half its height in front of its feet. */
        const float far = n[3] - 0.5f * FIGURE * scale, height = FIGURE * scale;
        if (!(far > 4.0f)) return 1e9f;
        const float size = height * height / (far * far) * lens;
        if (size > largest) largest = size;
    }
    return largest;
}
/* RenderObject_Mesh::Render works out lights, textures, shader values and more
 * before it comes to the parts, and only there a small part was left out: in the
 * crowd 4 of 10 models. The engine has a way out in front of that work for a
 * model that no camera sees, taken when the number of views is 0. It also stops
 * moving the bones, on which something larger may hang, so the flag for that is
 * put back afterwards. A model that was not in the picture before, or only its
 * shadow is, takes the long way: its bones are moved there. Every 16th frame every
 * model does, which keeps its files marked as in use. */
static float size_known;
static void left_restore(void) { FIELD(left_early, 949, uint8_t) = 1; left_early = NULL; }
static int leave_unseen(uintptr_t mesh, uintptr_t frame) {
    int *const views = &FIELD(frame, -452, int);
    size_instance = 0;
    if ((enabled & (CROWD_UNSEEN | CROWD_SMALL)) != (CROWD_UNSEEN | CROWD_SMALL) || !scene_running || *views <= 0 ||
        !FIELD(mesh, 949, uint8_t) || FIELD(frame, -472, int)) return 0;
    const SmallView *const view = FIELD(frame, -300, const SmallView *);
    const int more = FIELD(mesh, 472, int);
    for (int i = 0; i <= more; ++i) {
        const uintptr_t instance = i ? FIELD(mesh, 480, uintptr_t) + (unsigned)(i - 1) * 412u : mesh + 56u;
        if (!FIELD(instance, 410, uint8_t) || !FIELD(instance, 44, uintptr_t)) continue;
        const float size = small_size(mesh, instance, view, *views);
        if (size < SMALL_PIXELS * SMALL_PIXELS) continue;
        size_instance = instance; size_known = size; /* asked again when it is drawn */
        return 0;
    }
    if (!((*frame_number + (unsigned)(mesh >> 6)) & 15u)) return 0;
    STAT(++small_early);
    *views = 0; left_early = (void *)mesh;
    return 1;
}
static const char *no_name(void) { return ""; }

static void mesh_render(void *mesh, const void *parameters, const char *name, void *instance, const void *frame,
                        const SmallView *view, int views, void *skeleton) {
    if (FIELD(instance, 410, uint8_t)) {
        const float size = size_instance == (uintptr_t)instance ? size_known : small_size((uintptr_t)mesh, (uintptr_t)instance, view, views);
        const int out = (enabled & CROWD_SMALL) && size < SMALL_PIXELS * SMALL_PIXELS;
        const float line = far_outline;
        /* RenderObject_Mesh::mbRenderToonOutline (SetRenderToonOutline writes
         * byte 1088), read only by the drawing below, on this thread. */
        const int outlined = !out && line > 0.0f && (enabled & CROWD_FARLINE) && FIELD(mesh, 1088, uint8_t);
        const float figure = outlined ? figure_size((uintptr_t)mesh, (uintptr_t)instance, view, views) : 1e9f;
        const int plain = figure < line * line;
#ifdef DEBUG_SOLOADER
        static const float steps[6] = { 1.0f, 1.5625f, 2.25f, 4.0f, 9.0f, 16.0f };
        ++small_seen; small_left += (unsigned)out;
        for (unsigned i = 0; i < 6; ++i) small_sizes[i] += size < steps[i];
        far_plain += (unsigned)plain; far_characters += (unsigned)(figure < 1e8f);
        const unsigned now = *frame_number;
        if (now != small_frame) {
            small_frame = now;
            if (++small_frames == 100) {
                _log_print(LT_INFO, "CROWD: models per frame=%u left out=%u not prepared=%u | radius below 1px=%u 1.25=%u 1.5=%u 2=%u 3=%u 4=%u | outlined character parts=%u drawn without=%u (figures below %dpx)", (small_seen + small_early) / 100u, (small_left + small_early) / 100u, small_early / 100u,
                    small_sizes[0] / 100u, small_sizes[1] / 100u, small_sizes[2] / 100u, small_sizes[3] / 100u, small_sizes[4] / 100u, small_sizes[5] / 100u,
                    far_characters / 100u, far_plain / 100u, (int)far_outline);
                small_seen = small_early = small_left = small_frames = far_plain = far_characters = 0; memset(small_sizes, 0, sizeof(small_sizes));
            }
        }
#endif
        if (out) return;
        if (plain) {
            FIELD(mesh, 1088, uint8_t) = 0;
            mesh_native(mesh, parameters, name, instance, frame, view, views, skeleton);
            FIELD(mesh, 1088, uint8_t) = 1;
            return;
        }
    }
    mesh_native(mesh, parameters, name, instance, frame, view, views, skeleton);
}
__attribute__((noinline)) static int install_small(void) {
    static const uint32_t words[] = { 0xe92d4ff0u, 0xe24dd04cu, 0xe5d3419au, 0xe3540000u };
    const uintptr_t native = symbol_at("_ZN17RenderObject_Mesh19_RenderMeshInstanceERK16RenderParametersPKcRNS_12MeshInstanceERKNS_12FrameContextEPKNS_16SceneViewContextEiP16SkeletonInstance", 0xab7038u, words, 4);
    if (!native || !frame_number) return 0;
    mesh_native = (MeshCall)native;
    mcsm_far_outline_px(mcsm_cfg()->far_outline_px);
    return redirect_call(engine->text_base + 0xac2f60u, native, (void *)mesh_render);
}

/* ---- lights and texture detail ---------------------------------------------- */

static LightEngine light_engine;
typedef SOFTFP void (*LightsCall)(void *lights, void *group, const float *transform, float grow, int fade_out);
typedef void (*DetailCall)(void *mesh, void *list, int visible, void *camera);
static LightsCall lights_native;
static DetailCall detail_native;
SOFTFP static void lights_find(void *lights, void *group, const float *transform, float grow, int fade_out) {
    if (!(enabled & CROWD_LIGHTS) || (fade_out & 255) || !mcsm_find_lights(lights, group, transform, grow, &light_engine))
        lights_native(lights, group, transform, grow, fade_out);
}
/* Called in the middle of RenderObject_Mesh::Render with that function's frame:
 * the views are counted, nothing has been prepared yet. */
__attribute__((used)) static void detail_update(void *mesh, void *list, int visible, void *camera, uintptr_t frame) {
    if (leave_unseen((uintptr_t)mesh, frame)) return;
    if (!(enabled & CROWD_DETAIL) || !mcsm_textures_loaded(mesh, visible & 255, camera, &light_engine))
        detail_native(mesh, list, visible, camera);
}
__attribute__((naked)) static void detail_entry(void) {
    __asm__ volatile("push {r11, lr}\n\tbl detail_update\n\tpop {r11, pc}\n");
}

__attribute__((noinline)) static int install_lights(void) {
    static const uint32_t find[] = { 0xe92d4ff0u, 0xe1a0b000u, 0xed2d8b0cu, 0xe1a04002u }, inner[] = { 0xe92d4ff0u, 0xe1a05000u, 0xed2d8b0au, 0xe5b54028u },
        place[] = { 0xe5913040u, 0xe92d43f0u, 0xe1a04001u, 0xe24dd014u }, turn[] = { 0xedd24a00u, 0xedd23a01u, 0xed912a02u, 0xedd12a00u },
        update[] = { 0xe92d4ff0u, 0xe24dd00cu, 0xe1a04000u, 0xe59dc030u }, sort[] = { 0xe1500001u, 0x012fff1eu, 0xe92d47f0u };
    const uintptr_t t = engine->text_base, prefs = so_symbol(engine, "_ZN12RenderDevice12mRenderPrefsE"),
        native = symbol_at("_ZN18LightGroupInstance10FindLightsEP10LightGroupRK9Transformfb", 0xaa3f38u, find, 4),
        position = symbol_at("_ZN13LightInstance16GetWorldPositionEv", 0x89515cu, place, 4),
        rotate = symbol_at("_ZmlRK7Vector3RK10Quaternion", 0xa80b50u, turn, 4);
    if (!native || !position || !rotate || !prefs || memcmp((const void *)(t + 0xb9e5ccu), inner, sizeof(inner)) ||
        memcmp((const void *)(t + 0xaa286cu), update, sizeof(update)) || memcmp((const void *)(t + 0xaa2b84u), sort, sizeof(sort)) ||
        memcmp((const void *)(t + 0xaa3034u), sort, sizeof(sort))) return 0;
    light_engine.rotate = (void *)rotate; light_engine.light_position = (void *)position;
    light_engine.update_lights = (void *)(t + 0xaa286cu);
    light_engine.sort_by_toon = (void *)(t + 0xaa2b84u); light_engine.sort_by_name = (void *)(t + 0xaa3034u);
    light_engine.old_limits = (const uint8_t *)prefs + 1;
    lights_native = (LightsCall)native;
    return redirect_call(t + 0xab38ccu, native, (void *)lights_find) & redirect_call(t + 0xb4019cu, native, (void *)lights_find);
}
__attribute__((noinline)) static int install_detail(void) {
    static const uint32_t detail[] = { 0xe92d47f0u, 0xe2804e4bu, 0xed2d8b0eu, 0xe1a09003u }, texture[] = { 0xe92d40f0u, 0xe24dd01cu, 0xe59050f8u, 0xe59f60ccu },
        moved[] = { 0xe92d41f0u, 0xe1a04000u, 0xe590001cu, 0xe3a08000u }, streaming[] = { 0xe5903130u, 0xe3530000u, 0x0a000003u, 0xe59000dcu };
    const uintptr_t t = engine->text_base, touched = so_symbol(engine, "_ZN16HandleObjectInfo14smCurrentFrameE"), locked = so_symbol(engine, "_ZN16HandleObjectInfo18smCurrentLockFrameE"),
        native = symbol_at("_ZN17RenderObject_Mesh23_UpdateTextureStreamingER21RenderFrameUpdateListbP6Camera", 0xab3c68u, detail, 4);
    if (!native || !touched || !locked || !symbol_at("_ZNK9T3Texture11IsStreamingEv", 0xb0b0d8u, streaming, 4) ||
        memcmp((const void *)(t + 0xab1820u), texture, sizeof(texture)) || memcmp((const void *)(t + 0x887234u), moved, sizeof(moved))) return 0;
    light_engine.touched = (const uint32_t *)touched; light_engine.locked = (const uint32_t *)locked;
    light_engine.texture = (void *)(t + 0xab1820u); light_engine.camera_moved = (void *)(t + 0x887234u);
    detail_native = (DetailCall)native;
    return redirect_call(t + 0xac4174u, native, (void *)detail_entry);
}
/* Needs the call of install_detail and the loop of install_warm. */
__attribute__((noinline)) static int install_unseen(void) {
    static const uint32_t count[] = { 0xe51b31c4u, 0xe3530000u, 0x0a000132u }, /* views == 0: leave */
        leave[] = { 0xe55b31c4u, 0xe51b0228u, 0xe5c433b5u },
        name[] = { 0xe92d000eu, 0xe52de004u, 0xe24dd008u, 0xe28d2008u };
    const uintptr_t t = engine->text_base, allocate = symbol_at("_ZN11RenderFrame12AllocateNameEPKcz", 0xadb780u, name, 4);
    if (!frame_number || memcmp((const void *)(t + 0xac3d18u), count, sizeof(count)) || memcmp((const void *)(t + 0xac41f0u), leave, sizeof(leave))) return 0;
    /* The name of every model was formatted for each frame; only the engine's tools read it. */
    if (!allocate || !redirect_call(t + 0xac2f04u, allocate, (void *)no_name)) _log_print(LT_WARN, "CROWD: model names are still made");
    return 1;
}

/* ---- finding a resource --------------------------------------------------- */

/* A resource name is looked up through a tree of locations: the master holds
 * the enabled resource sets, each of those holds archives and folders. Before
 * walking a location's sets the engine copied them into a new tree, one pool
 * block for each set, and freed it again, at every level and for every name.
 * Enabling or disabling a set looks up every handle that has no file yet: in
 * the Episode 4 storm four such switches in a row took 3.4 s of nothing else.
 *
 * Here the sets are noted on the stack instead, under the same lock and in the
 * same order, and one lookup takes the archive lock once rather than for each
 * archive. The engine's counters on these objects are only counters (nothing is
 * freed when one reaches zero), so leaving them alone for the walk changes
 * nothing; the location handed back is counted as before. */
#define LOCATE_SETS 256u
typedef struct TreeNode { uint32_t colour; struct TreeNode *parent, *left, *right; uintptr_t value; } TreeNode;
typedef void **(*LocateCall)(void **out, void *location, const void *name);
static LocateCall locate_logical_native, locate_concrete_native;
static uintptr_t locate_logical_at, locate_concrete_at; /* the engine's own entries, as in its tables */
static pthread_mutex_t_bionic *locate_sets_lock, *locate_files_lock;

static void *locate_in(void *location, const void *name, int *held);
/* A location's sets in their order, under their lock. */
__attribute__((always_inline)) static inline uint32_t locate_list(void *location, void **inside, uint32_t count) {
    uint32_t n = 0;
    const TreeNode *end = &FIELD(location, 28, const TreeNode), *a = end->left;
    while (a != end && n < count) {
        inside[n++] = FIELD(a->value, 20, void *);
        if (a->right) { for (a = a->right; a->left; a = a->left) {} }
        else {
            const TreeNode *up = a->parent;
            while (a == up->right) { a = up; up = up->parent; }
            if (a->right != up) a = up;
        }
    }
    return n;
}
static void *locate_sets(void *location, const void *name, int *held) {
    /* Most archives have no sets of their own. */
    if (!FIELD(location, 44, volatile uint32_t)) return NULL;
    pthread_mutex_lock_soloader(locate_sets_lock);
    const uint32_t count = FIELD(location, 44, uint32_t);
    if (!count || count > LOCATE_SETS) {
        pthread_mutex_unlock_soloader(locate_sets_lock);
        if (!count) return NULL;
        void *found = NULL;
        locate_logical_native(&found, location, name);
        if (found) __atomic_fetch_sub(&FIELD(found, 60, int), 1, __ATOMIC_RELAXED);
        return found;
    }
    void *inside[count];
    const uint32_t n = locate_list(location, inside, count);
    pthread_mutex_unlock_soloader(locate_sets_lock);
    void *found = NULL;
    for (uint32_t i = 0; i < n && !found; ++i) found = locate_in(inside[i], name, held);
    return found;
}
static void *locate_in(void *location, const void *name, int *held) {
    const uintptr_t *table = FIELD(location, 0, const uintptr_t *);
    if (table[10] == locate_logical_at) return locate_sets(location, name, held);
    if (table[10] == locate_concrete_at) {
        if (!*held) { pthread_mutex_lock_soloader(locate_files_lock); *held = 1; }
        void *found = locate_sets(location, name, held);
        if (found) return found;
        return ((int (*)(void *, const void *))table[12])(location, name) ? location : NULL;
    }
    void *found = NULL;
    ((LocateCall)table[10])(&found, location, name);
    if (found) __atomic_fetch_sub(&FIELD(found, 60, int), 1, __ATOMIC_RELAXED);
    return found;
}
static void **locate_done(void **out, void *found, int held) {
    if (found) __atomic_fetch_add(&FIELD(found, 60, int), 1, __ATOMIC_RELAXED);
    if (held) pthread_mutex_unlock_soloader(locate_files_lock);
    *out = found;
    return out;
}
/* Switching a resource set on or off looks up every object that has no file yet,
 * tens of thousands of names, each in every archive. The engine visits the
 * objects in the order of their name hash (in a few groups), and each archive's
 * table is in that order too. So for the length of one such round the locations
 * are written down once, in the order they would be asked, and every archive
 * keeps its place: most of the time "the next name in here is a later one" is
 * all there is to check. Folders and anything else are asked as always. The
 * sets change only on this thread, before the round. */
#define SWEEP_PLACES 512u
typedef struct { void *location, *archive; uint64_t next; uintptr_t table; int at, count; int8_t kind; } SweepPlace;
enum { SWEEP_ASK, SWEEP_ARCHIVE, SWEEP_CLOSED, SWEEP_OTHER };
static SweepPlace sweep_places[SWEEP_PLACES];
static uint32_t sweep_count;
static uint64_t sweep_last;
static void *sweep_master;
static volatile uintptr_t sweep_thread;
static int sweep_state; /* 0 not written down yet, 1 in use, -1 not possible: the plain way */
static uintptr_t sweep_archive_has, sweep_folder_has, sweep_folder_archive;
static void (*refresh_native)(void *);
#ifdef DEBUG_SOLOADER
static unsigned sweep_names;
#endif

static int sweep_note(void *location) {
    const uintptr_t *table = FIELD(location, 0, const uintptr_t *);
    const int logical = table[10] == locate_logical_at, concrete = table[10] == locate_concrete_at;
    if (logical || concrete) {
        void *inside[LOCATE_SETS];
        uint32_t n;
        pthread_mutex_lock_soloader(locate_sets_lock);
        const uint32_t count = FIELD(location, 44, uint32_t);
        n = count > LOCATE_SETS ? 0 : locate_list(location, inside, count);
        pthread_mutex_unlock_soloader(locate_sets_lock);
        if (count > LOCATE_SETS) return 0;
        for (uint32_t i = 0; i < n; ++i) if (!sweep_note(inside[i])) return 0;
        if (logical) return 1;
    }
    if (sweep_count == SWEEP_PLACES) return 0;
    SweepPlace *p = &sweep_places[sweep_count++];
    *p = (SweepPlace){ .location = location, .kind = concrete ? SWEEP_ASK : SWEEP_OTHER };
    if (concrete && table[12] == sweep_archive_has) p->archive = FIELD(location, 76, void *);
    else if (concrete && table[12] == sweep_folder_has) {
        const void *folder = FIELD(location, 68, const void *);
        if (folder && FIELD(folder, 0, const uintptr_t *)[5] == sweep_folder_archive) p->archive = FIELD(folder, 44, void *);
    }
    if (p->archive) p->kind = SWEEP_CLOSED;
    return 1;
}
/* The first name from here on that is not before this one. */
static void sweep_move(SweepPlace *p, uint64_t key) {
    int low = p->at, step = 1;
    while (low + step < p->count && FIELD(p->table + (uint32_t)(low + step) * 24u, 0, uint64_t) < key) { low += step; step *= 2; }
    int high = low + step < p->count ? low + step : p->count;
    if (low < p->count && FIELD(p->table + (uint32_t)low * 24u, 0, uint64_t) >= key) high = low;
    else ++low;
    while (low < high) {
        const int mid = (low + high) >> 1;
        if (FIELD(p->table + (uint32_t)mid * 24u, 0, uint64_t) < key) low = mid + 1; else high = mid;
    }
    p->at = high;
    p->next = high < p->count ? FIELD(p->table + (uint32_t)high * 24u, 0, uint64_t) : UINT64_MAX;
}
static void sweep_open(SweepPlace *p, uint64_t key) {
    void *archive = p->archive;
    if (!FIELD(archive, 48, uint32_t) || !FIELD(archive, 52, uint32_t)) return;
    p->count = FIELD(archive, 60, int);
    p->table = FIELD(archive, 68, uintptr_t);
    if (p->count <= 0 || !p->table) return;
    p->at = 0;
    p->kind = SWEEP_ARCHIVE;
    sweep_move(p, key);
}
static void *sweep_find(const void *name, uint64_t key) {
    if (key < sweep_last) for (uint32_t i = 0; i < sweep_count; ++i) if (sweep_places[i].archive) sweep_places[i].kind = SWEEP_CLOSED;
    sweep_last = key;
    STAT(++sweep_names);
    for (SweepPlace *p = sweep_places, *end = p + sweep_count; p != end; ++p) {
        if (p->kind == SWEEP_ARCHIVE) {
            if (p->next < key) sweep_move(p, key);
            if (p->next == key && p->at < p->count) return p->location;
            continue;
        }
        if (p->kind == SWEEP_OTHER) {
            void *found = NULL;
            ((LocateCall)FIELD(p->location, 0, const uintptr_t *)[10])(&found, p->location, name);
            if (!found) continue;
            __atomic_fetch_sub(&FIELD(found, 60, int), 1, __ATOMIC_RELAXED);
            return found;
        }
        if (((int (*)(void *, const void *))FIELD(p->location, 0, const uintptr_t *)[12])(p->location, name)) return p->location;
        /* The engine has opened the archive by now. */
        if (p->kind == SWEEP_CLOSED) sweep_open(p, key);
    }
    return NULL;
}
static int sweep_locate(void *location, const void *name, void **found) {
    if (!sweep_state) {
        sweep_count = 0; sweep_last = 0; sweep_master = location;
        sweep_state = sweep_note(location) ? 1 : -1;
    }
    if (sweep_state < 0 || location != sweep_master) return 0;
    pthread_mutex_lock_soloader(locate_files_lock);
    *found = sweep_find(name, *(const uint64_t *)name);
    return 1;
}
static void sweep_refresh(void *cache) {
    if (enabled & CROWD_LOCATE) { sweep_state = 0; sweep_thread = thread_pointer(); }
    refresh_native(cache);
    STAT(sweep_thread ? (void)_log_print(LT_INFO, "CROWD: refresh: %u names, %u places, state %d", sweep_names, sweep_count, sweep_state) : (void)0);
    STAT(sweep_names = 0);
    sweep_thread = 0;
}
__attribute__((noinline)) static int install_sweep(void) { /* own symbols: arm_refresh_revision */
    static const uint32_t all[] = { 0xe59f3014u, 0xe3a02000u, 0xe59f1010u, 0xe79f3003u }, folder[] = { 0xe5900044u, 0xe3a02000u, 0xe5903000u, 0xe5933014u };
    static const uint32_t archive[] = { 0xe590004cu, 0xea008b6fu }, behind[] = { 0xe92d43f0u, 0xe1a04000u, 0xe24dd014u, 0xe590002cu };
    const uintptr_t f = symbol_at("_ZN11ObjCacheMgr16RefreshLocationsEv", 0x969998u, all, 4);
    sweep_archive_has = symbol_at("_ZN26ResourceLocation_TTArchive11HasResourceERK6Symbol", 0xb631f0u, archive, 2);
    sweep_folder_has = symbol_at("_ZN34ResourceConcreteLocation_Directory11HasResourceERK6Symbol", 0xb5d69cu, folder, 4);
    sweep_folder_archive = symbol_at("_ZN27ResourceDirectory_TTArchive11HasResourceERK6SymbolP6String", 0xb62d3cu, behind, 4);
    if (!f || !sweep_archive_has || !sweep_folder_has || !sweep_folder_archive) return 0;
    refresh_native = (void (*)(void *))f;
    return redirect_call(engine->text_base + 0xb7217cu, f, (void *)sweep_refresh) + redirect_call(engine->text_base + 0xb72bf0u, f, (void *)sweep_refresh);
}

static void **locate_logical(void **out, void *location, const void *name) {
    if (!(enabled & CROWD_LOCATE)) return locate_logical_native(out, location, name);
    int held = 0;
    void *found = NULL;
    if (sweep_thread && sweep_thread == thread_pointer() && sweep_locate(location, name, &found)) held = 1;
    else found = locate_sets(location, name, &held);
    return locate_done(out, found, held);
}
static void **locate_concrete(void **out, void *location, const void *name) {
    if (!(enabled & CROWD_LOCATE)) return locate_concrete_native(out, location, name);
    int held = 1;
    pthread_mutex_lock_soloader(locate_files_lock);
    void *found = locate_sets(location, name, &held);
    if (!found && ((int (*)(void *, const void *))FIELD(location, 0, const uintptr_t *)[12])(location, name)) found = location;
    return locate_done(out, found, held);
}

/* A save asks for each object whether the bundle already lists it, reading one
 * name out of every 48-byte entry. Same walk and answer, with the entries
 * fetched ahead of time. */
static void *bundle_find(const void *bundle, const uint64_t *name) {
    const int count = FIELD(bundle, 24, int);
    const uint64_t key = *name;
    uintptr_t entry = FIELD(bundle, 32, uintptr_t);
    for (int i = 0; i < count; ++i, entry += 48u) {
        __builtin_prefetch((const void *)(entry + 24u + 48u * 5u));
        if (FIELD(entry, 24, uint64_t) == key) return (void *)entry;
    }
    return NULL;
}
__attribute__((noinline)) static int install_locate(void) { /* own symbols: arm_locate_revision */
    static const uint32_t logical[] = { 0xe92d4ff0u, 0xe1a06000u, 0xe59f0218u, 0xe24dd024u };
    static const uint32_t concrete[] = { 0xe92d40f0u, 0xe1a04000u, 0xe59f0108u, 0xe24dd00cu };
    static const uint32_t bundle[] = { 0xe590c018u, 0xe35c0000u, 0xda000015u, 0xe5903020u };
    const uintptr_t t = engine->text_base;
    const uintptr_t l = symbol_at("_ZN23ResourceLogicalLocation14LocateResourceERK6Symbol", 0xb6dea8u, logical, 4);
    const uintptr_t c = symbol_at("_ZN24ResourceConcreteLocation14LocateResourceERK6Symbol", 0xb5cea8u, concrete, 4);
    const uintptr_t b = symbol_at("_ZN14ResourceBundle22_GetResourceInfoByNameERK6Symbol", 0xb7bb9cu, bundle, 4);
    if (!l || !c) return 0;
    /* ldr r0, [pc, #n]; add r0, pc, r0: the two locks. */
    if (*(const uint32_t *)(t + 0xb6dec0u) != 0xe08f0000u || *(const uint32_t *)(t + 0xb5cec0u) != 0xe08f0000u) return 0;
    locate_sets_lock = (pthread_mutex_t_bionic *)(*(const uint32_t *)(t + 0xb6e0d0u) + t + 0xb6dec8u);
    locate_files_lock = (pthread_mutex_t_bionic *)(*(const uint32_t *)(t + 0xb5cfc0u) + t + 0xb5cec8u);
    locate_logical_at = l; locate_concrete_at = c;
    /* Both natives must exist before either entry changes: the one calls the other. */
    if (!(locate_logical_native = (LocateCall)replace_function(l, (void *)locate_logical))) return 0;
    if (!(locate_concrete_native = (LocateCall)replace_function(c, (void *)locate_concrete))) return 0;
    if (b) { (void)hook_addr(b, (uintptr_t)bundle_find); kuKernelFlushCaches((void *)b, 8); }
    return 1;
}

/* ---- lists walked every frame --------------------------------------------- */

/* Playback controllers and movers are linked lists spread over the heap: each
 * step waits for memory, and the next address is only known after it. Their
 * order hardly changes from one frame to the next, so the addresses of last
 * frame say what comes up a few steps later. They are only ever fetched, never
 * read through: a wrong or freed one costs nothing but the fetch. */
enum { TRAIL = 2048, TRAIL_AHEAD = 6, MOVER_TRAIL = 512, MOVER_AHEAD = 3 };
static uintptr_t trail[TRAIL], mover_trail[MOVER_TRAIL][3];
static unsigned trail_at, trail_frame, mover_at, mover_frame;
static const volatile uint32_t *trail_clock;
static void (*advance_native)(void *, uint32_t, uint32_t), (*mover_native)(void *, uint32_t);
static void trail_advance(void *controller, uint32_t a, uint32_t b) {
    if (enabled & CROWD_TRAIL) {
        const unsigned now = *trail_clock;
        if (now != trail_frame) { trail_frame = now; trail_at = 0; }
        const unsigned i = trail_at;
        if (i < TRAIL - TRAIL_AHEAD) {
            const uintptr_t next = trail[i + TRAIL_AHEAD];
            __builtin_prefetch((const void *)(next + 20u));
            __builtin_prefetch((const void *)(next + 44u));
            __builtin_prefetch((const void *)(next + 60u));
            trail[i] = (uintptr_t)controller;
            trail_at = i + 1u;
        }
    }
    advance_native(controller, a, b);
}
static void trail_mover(void *mover, uint32_t a) {
    if (enabled & CROWD_TRAIL) {
        const unsigned now = *trail_clock;
        if (now != mover_frame) { mover_frame = now; mover_at = 0; }
        const unsigned i = mover_at;
        if (i < MOVER_TRAIL - MOVER_AHEAD) {
            const uintptr_t *next = mover_trail[i + MOVER_AHEAD];
            /* Paused or detached: the engine does not look at the agent either. */
            const uintptr_t agent = FIELD(mover, 8, uint32_t) & 5u ? 0 : FIELD(mover, 12, uintptr_t);
            __builtin_prefetch((const void *)(next[0] + 4u));
            __builtin_prefetch((const void *)(next[0] + 120u));
            __builtin_prefetch((const void *)(next[1] + 56u));
            __builtin_prefetch((const void *)(next[2] + 32u));
            __builtin_prefetch((const void *)(next[2] + 60u));
            mover_trail[i][0] = (uintptr_t)mover; mover_trail[i][1] = agent;
            mover_trail[i][2] = agent ? FIELD(agent, 56, uintptr_t) : 0;
            mover_at = i + 1u;
        }
    }
    mover_native(mover, a);
}
/* The same for models and animation managers. A model is 1400 bytes, read all
 * over before anything is drawn, and its position, its parts and its light groups
 * lie behind more pointers (_UpdateTriangleSetDirty waits for nothing else);
 * a manager finds its model or skeleton through its agent's list of parts. */
enum { MODEL_TRAIL = 512, KEEPER_TRAIL = 512, NEAR_AHEAD = 2 };
static struct { uintptr_t mesh, agent, node, sets, lights, part[4]; } model_trail[MODEL_TRAIL];
static struct { uintptr_t keeper, agent, owner, part[4]; } keeper_trail[KEEPER_TRAIL];
static unsigned model_at, model_frame, keeper_at, keeper_round;
static void (*prepare_native)(void *), (*keeper_native)(void *, uint32_t);
static inline void fetch(uintptr_t p) { __builtin_prefetch((const void *)p); }
static void trail_model(void *mesh) {
    if (enabled & CROWD_TRAIL) {
        const unsigned now = *trail_clock;
        if (now != model_frame) { model_frame = now; model_at = 0; }
        const unsigned i = model_at;
        if (i < MODEL_TRAIL - NEAR_AHEAD) {
            const uintptr_t next = model_trail[i + 1].mesh, later = model_trail[i + 2].mesh;
            fetch(later + 56u); fetch(later + 408u); fetch(later + 472u);
            fetch(model_trail[i + 2].agent + 56u);
            fetch(model_trail[i + 2].node + 8u); fetch(model_trail[i + 2].node + 24u); fetch(model_trail[i + 2].node + 64u); fetch(model_trail[i + 2].node + 104u);
            for (unsigned k = 0; k < 4; ++k) fetch(model_trail[i + 2].part[k] + 4u);
            fetch(model_trail[i + 1].sets + 52u); fetch(model_trail[i + 1].sets + 112u);
            fetch(model_trail[i + 1].lights + 192u); fetch(model_trail[i + 1].lights + 400u);
            fetch(next + 720u); fetch(next + 752u); fetch(next + 800u); fetch(next + 832u);
            fetch(next + 872u); fetch(next + 944u); fetch(next + 1040u); fetch(next + 1072u);
            const uintptr_t agent = FIELD(mesh, 484, uintptr_t);
            /* Render looks for the skeleton in the list behind the node right after
             * this. Noted again every 16 frames: a list hardly ever changes. */
            if (model_trail[i].mesh != (uintptr_t)mesh || model_trail[i].agent != agent || !((now + i) & 15u)) {
                const uintptr_t node = agent ? FIELD(agent, 56, uintptr_t) : 0;
                uintptr_t part = node ? FIELD(node, 8, uintptr_t) : 0;
                model_trail[i].mesh = (uintptr_t)mesh; model_trail[i].agent = agent; model_trail[i].node = node;
                for (unsigned k = 0; k < 4; ++k) { model_trail[i].part[k] = part; if (part) part = FIELD(part, 4, uintptr_t); }
            }
            model_trail[i].sets = FIELD(mesh, 356, uintptr_t); model_trail[i].lights = FIELD(mesh, 724, uintptr_t);
            model_at = i + 1u;
        }
    }
    prepare_native(mesh);
}
static void trail_keeper(void *keeper, uint32_t what) {
    unsigned i = KEEPER_TRAIL;
    if (enabled & CROWD_TRAIL) {
        /* A round for each kind of work; at present there is one a frame. */
        const unsigned round = *trail_clock << 4 | (what & 15u);
        if (round != keeper_round) { keeper_round = round; keeper_at = 0; }
        i = keeper_at;
        if (i < KEEPER_TRAIL - NEAR_AHEAD) {
            const uintptr_t *const next = &keeper_trail[i + NEAR_AHEAD].keeper;
            fetch(next[0] + 4u); fetch(next[0] + 72u); fetch(next[1] + 56u); fetch(next[1] + 140u); fetch(next[2] + 8u);
            for (unsigned k = 3; k < 7; ++k) fetch(next[k] + 4u);
            keeper_at = i + 1u;
        } else i = KEEPER_TRAIL;
    }
    keeper_native(keeper, what);
    if (i == KEEPER_TRAIL || (keeper_trail[i].keeper == (uintptr_t)keeper && ((keeper_round >> 4) + i) & 15u)) return;
    /* The engine reads the next manager out of this one after the call, so it is
     * still there, and what it just walked through is still in the cache. */
    const uintptr_t agent = FIELD(keeper, 8, uintptr_t), owner = agent ? FIELD(agent, 56, uintptr_t) : 0;
    uintptr_t part = owner ? FIELD(owner, 8, uintptr_t) : 0;
    keeper_trail[i].keeper = (uintptr_t)keeper; keeper_trail[i].agent = agent; keeper_trail[i].owner = owner;
    for (unsigned k = 0; k < 4; ++k) { keeper_trail[i].part[k] = part; if (part) part = FIELD(part, 4, uintptr_t); }
}
__attribute__((noinline)) static int install_trail(void) {
    const uintptr_t t = engine->text_base, clock = so_symbol(engine, "_ZN7Metrics9mFrameNumE");
    if (clock - t != 0x1099350u) return 0;
    trail_clock = (const volatile uint32_t *)clock;
    advance_native = (void (*)(void *, uint32_t, uint32_t))(t + 0xced990u);
    mover_native = (void (*)(void *, uint32_t))(t + 0x8aa9f0u);
    const int a = redirect_call(t + 0xcedca0u, t + 0xced990u, (void *)trail_advance);
    const int b = redirect_call(t + 0x8ab150u, t + 0x8aa9f0u, (void *)trail_mover);
    prepare_native = (void (*)(void *))(t + 0xac0e5cu);
    keeper_native = (void (*)(void *, uint32_t))(t + 0x87e6e8u);
    const int c = redirect_call(t + 0xac2bf4u, t + 0xac0e5cu, (void *)trail_model);
    const int d = redirect_call(t + 0x87e980u, t + 0x87e6e8u, (void *)trail_keeper);
    if (!(a & b & c & d)) _log_print(LT_WARN, "CROWD: look-ahead %d %d, models %d, animation %d", a, b, c, d);
    return a | b | c | d;
}

/* ---- script collection at a scene change ---------------------------------- */

/* Scene::UpdateScenes and SaveLoadManager::Update run a full collection and
 * then shut old scenes down, and Scene::Shutdown starts with a full collection
 * of its own: 27 to 36 ms. Scripts can run between the two (UpdateScenes first
 * starts the scenes it adds), so "same frame" is not enough: the second is left
 * out only while the script heap has the exact size the first one left behind,
 * and only once, because after that a scene is gone. */
static void (*collect_native)(int);
static void *(*collect_state)(void);
static int (*collect_gc)(void *, int, int);
static const volatile uint32_t *collect_clock;
static unsigned collect_fresh; /* frame of a full collection not yet used up, + 1 */
static void *collect_lua;
static uint32_t collect_size;
#ifdef DEBUG_SOLOADER
static unsigned collect_skipped, collect_changed;
#endif
static uint32_t collect_bytes(void *lua) {
    return ((uint32_t)collect_gc(lua, 3 /* LUA_GCCOUNT */, 0) << 10) + (uint32_t)collect_gc(lua, 4 /* LUA_GCCOUNTB */, 0);
}
static void collect_first(int mode) {
    collect_native(mode);
    collect_lua = collect_state();
    collect_size = collect_lua ? collect_bytes(collect_lua) : 0;
    collect_fresh = collect_lua ? *collect_clock + 1u : 0;
}
/* Every scene that closes runs a full collection of its own, about 30 ms, and a
 * scene change closes about ten in a row and deletes them from the cache later,
 * where each collects again: 0.6 s in the Episode 4 storm. The collection lets
 * go of what scripts still hold. Nothing in closing a scene asks for that (its
 * own script objects are destroyed directly, a scene it refers to only gets a
 * counter lowered), and during play such leftovers stay for any time. So a row
 * of scenes collects at its beginning and once more behind the last, which the
 * engine does not do: its last leftovers stay. */
enum { ROW_NONE, ROW_CLOSE, ROW_DELETE };
static int collect_row;
static unsigned collect_rows_first, collect_left; /* row: the first one is done; left out so far */
static void (*close_scenes_native)(void);
static void (*reclaim_native)(void *, int, int);
static void collect_row_end(void) {
    collect_row = ROW_NONE;
    if (!collect_left) return;
    collect_fresh = 0;
    collect_native(1);
#ifdef DEBUG_SOLOADER
    _log_print(LT_INFO, "CROWD: %u script collections of a row of scenes done as one", collect_left);
#endif
    collect_left = 0;
}
static void close_scenes(void) {
    if (!(enabled & CROWD_GCONCE) || collect_row) { close_scenes_native(); return; }
    collect_row = ROW_CLOSE; collect_rows_first = collect_left = 0;
    close_scenes_native();
    collect_row_end();
}
static void reclaim_old(void *cache, int age, int keep) {
    if (!(enabled & CROWD_GCONCE) || collect_row) { reclaim_native(cache, age, keep); return; }
    collect_row = ROW_DELETE; collect_left = 0; /* begins with a collection of its own */
    reclaim_native(cache, age, keep);
    collect_row_end();
}
__attribute__((used)) static void collect_shutdown(int mode, const void *scene) {
    /* Deleted from the cache: only a scene that was closed before (+44: active) has nothing left to close. */
    if (collect_row == ROW_CLOSE ? collect_rows_first++ != 0 : collect_row == ROW_DELETE && !FIELD(scene, 44, uint8_t)) {
        ++collect_left; collect_fresh = 0;
        return;
    }
    const unsigned before = collect_fresh;
    unsigned fresh = before;
    collect_fresh = 0;
    if (fresh && (collect_state() != collect_lua || collect_bytes(collect_lua) != collect_size)) fresh = 0;
#ifdef DEBUG_SOLOADER
    if (before && !fresh && !(collect_changed++ & 15u))
        _log_print(LT_INFO, "CROWD: scripts ran between the two collections of a scene change, both kept (%u)", collect_changed);
#endif
    if ((enabled & CROWD_GCONCE) && fresh == *collect_clock + 1u) {
#ifdef DEBUG_SOLOADER
        if (!(collect_skipped++ & 15u)) _log_print(LT_INFO, "CROWD: second script collection of a scene change left out (%u)", collect_skipped);
#endif
        return;
    }
    collect_native(mode);
}
/* In the middle of Scene::Shutdown, which has the scene in r4. */
__attribute__((naked)) static void collect_entry(void) { __asm__ volatile("mov r1, r4\n\tb collect_shutdown\n"); }
__attribute__((noinline)) static int install_collect(void) {
    const uintptr_t t = engine->text_base, clock = so_symbol(engine, "_ZN7Metrics9mFrameNumE");
    const uintptr_t gc = so_symbol(engine, "_ZN13ScriptManager14GarbageCollectEi");
    if (gc - t != 0xbc6318u || clock - t != 0x1099350u) return 0;
    static const uint32_t first[] = { 0xbb9df4u, 0xcf571cu };
    const uintptr_t state = so_symbol(engine, "_ZN13ScriptManager8GetStateEv"), lua = so_symbol(engine, "lua_gc");
    if (state - t != 0xbc5b7cu || lua - t != 0xd126a0u) return 0;
    collect_state = (void *(*)(void))state;
    collect_gc = (int (*)(void *, int, int))lua;
    collect_native = (void (*)(int))gc;
    collect_clock = (const volatile uint32_t *)clock;
    /* mov r0, #1 in front of each: a full collection. */
    for (unsigned i = 0; i < 2; ++i) if (*(const uint32_t *)(t + first[i] - 4u) != 0xe3a00001u) return 0;
    if (!redirect_call(t + 0xbb4eb4u, gc, (void *)collect_entry)) return 0;
    for (unsigned i = 0; i < 2; ++i) (void)redirect_call(t + first[i], gc, (void *)collect_first);
    /* A scene change, a loaded save; old files dropped after a scene change. */
    static const uint32_t close[] = { 0xe92d4010u }, reclaim[] = { 0xe92d4070u, 0xe3e00000u, 0xe24dd010u }, row[] = { 0xe5940004u, 0xe3500000u, 0x1afffffau }, active[] = { 0xe5d4302cu };
    const uintptr_t all = symbol_at("_ZN5Scene11ShutdownAllEv", 0xbb5258u, close, 1);
    const uintptr_t old = symbol_at("_ZN11ObjCacheMgr10ReclaimOldEib", 0x969448u, reclaim, 3);
    int rows = 0;
    if (all && old && !memcmp((const void *)(t + 0xbb52b8u), row, sizeof(row)) && *(const uint32_t *)(t + 0xbb4ed8u) == active[0]) {
        close_scenes_native = (void (*)(void))all;
        reclaim_native = (void (*)(void *, int, int))old;
        rows = redirect_call(t + 0xbba4c8u, all, (void *)close_scenes) + redirect_call(t + 0xcf5720u, all, (void *)close_scenes) +
               redirect_call(t + 0xbba9a0u, old, (void *)reclaim_old);
    }
    if (rows != 3) _log_print(LT_WARN, "CROWD: %d of 3 rows of scenes collect once", rows);
    return 1;
}

#ifdef DEBUG_SOLOADER
/* ---- the picture held at a camera cut -------------------------------------- */

/* A trial: only with the folder ux0:data/mcsm/tune/cut_1, and never in what
 * players get. Nobody has seen on a Vita yet whether a character is caught moving
 * into place, and the gain is an estimate (r363). */

/* With every change of the camera the game's CameraCutDetector.lua asks for
 * RenderDelay(4): four whole frames are played without a picture, so that the
 * characters of the next shot are in place when they are seen. A phone needs a
 * few milliseconds for each; here it is 15 to 25, and the old picture stands
 * still for all of them. Most of the time everything new is started in the frame
 * of the cut or the one before, and the rest is waiting for nothing.
 *   So this hold ends after the first frame in which no animation, chore, line
 * or sound has been started or has ended, at the earliest after two frames, at
 * the latest after the four. The script's own work at a cut comes in the next
 * frame, before the picture, as always.
 *   The four frames are counted here and only a 1 goes into the engine's own
 * counter. What anybody else asks for meanwhile is therefore seen in that
 * counter and kept in full. */
enum { CUT_FRAMES = 4 };
static volatile int32_t *held_frames;        /* RenderDevice::mRenderDelayFrames */
static const volatile int32_t *held_playing; /* number of PlaybackControllers */
static uint32_t (*held_number)(void *, int, int *);
static int (*held_render)(void);
static void *(*held_callbacks)(void *);
static atomic_uint held_born;
static int cut_left, cut_new;
static unsigned cut_count, cut_frames_saved, cut_frames_kept;
/* One of the first things a new PlaybackController does. */
static void *held_controller(void *callbacks) {
    atomic_fetch_add_explicit(&held_born, 1, memory_order_relaxed);
    return held_callbacks(callbacks);
}
/* luaRenderDelay reading its number; a float in r0. */
static uint32_t held_asked(void *lua, int at, int *is) {
    const uint32_t bits = held_number(lua, at, is);
    if (bits != 0x40800000u) return bits; /* 4.0f */
    cut_left = CUT_FRAMES; cut_new = 1;
    return 0x3f800000u; /* 1.0f */
}
static int held_frame(void) {
    static unsigned born_seen;
    static int32_t playing_seen;
    const unsigned born = atomic_load_explicit(&held_born, memory_order_relaxed);
    const int32_t playing = *held_playing, before = *held_frames;
    const int quiet = born == born_seen && playing == playing_seen;
    born_seen = born; playing_seen = playing;
    const int answer = held_render();
    if (cut_left > 0) {
        if (before <= 0) cut_left = 0;                /* a picture was drawn */
        else if (*held_frames == before - 1) {        /* one frame without */
            if (cut_new) { cut_new = 0; --cut_left; STAT(++cut_count); }
            else if (quiet) { STAT(cut_frames_saved += (unsigned)cut_left - 1u); cut_left = 0; }
            else { --cut_left; STAT(++cut_frames_kept); }
            if (cut_left > 0 && *held_frames < 1) *held_frames = 1;
        }
        static unsigned told;
        if (cut_count >= told + 16u) {
            told = cut_count;
            _log_print(LT_INFO, "CROWD: camera cuts: %u, %u frames without a picture left out, %u kept because something started", cut_count, cut_frames_saved, cut_frames_kept);
        }
    }
    return answer;
}
__attribute__((noinline)) static int install_cut(void) {
    static const uint32_t draw[] = { 0xe92d40f8u }, born[] = { 0xe3a02000u, 0xe5802000u, 0xe12fff1eu };
    const uintptr_t t = engine->text_base, frames = so_symbol(engine, "_ZN12RenderDevice18mRenderDelayFramesE"), list = so_symbol(engine, "_ZN18PlaybackController24msPlaybackControllerListE");
    const uintptr_t number = so_symbol(engine, "lua_tonumberx"), render = symbol_at("_ZN10GameEngine8RenderFXEv", 0xcb2c00u, draw, 1), callbacks = symbol_at("_ZN13CallbacksBaseC1Ev", 0xc6ae2cu, born, 3);
    if (frames - t != 0x1098370u || list - t != 0x1097cd8u || number - t != 0xd10314u || !render || !callbacks) return 0;
    held_frames = (volatile int32_t *)frames; held_playing = (const volatile int32_t *)list;
    held_number = (uint32_t (*)(void *, int, int *))number;
    held_render = (int (*)(void))render;
    held_callbacks = (void *(*)(void *))callbacks;
    /* The last one is what acts; without the others it must stay out. */
    return redirect_call(t + 0xcec2f0u, callbacks, (void *)held_controller) &&
           redirect_call(t + 0xc40768u, number, (void *)held_asked) &&
           redirect_call(t + 0xcb2d3cu, render, (void *)held_frame);
}
#endif

/* ---- pages of the event log that are on the card already --------------------- */

/* See save_pages.c. Here: a print of everything EventStoragePage's own
 * SerializeAsync puts into the file, taken when a page has been read and when
 * the log is saved. Only the loop of EventStorage::MetaOperation_Save leaves
 * pages out; a page that has just become full, or a copy of a save, is always
 * written.
 *   Page: +4 number of events, +8 first, +80 version, +88 session, +100 its own
 * file name, +104 disk manager (not used in this game). Event: +4 next, +12 id,
 * +16 severity, +20 number of kinds, +24 first. Kind: +4 next, +8 name, +16
 * number of values, +20 first. Value: +4 next, +8 type, +9 severity, +16 value.
 * Type 3 and up does not exist; a page with one is never left out. */
static int (*page_save_native)(void *, void *, void *, void *);
static int (*page_serial_native)(void *, void *, void *, void *);
static int (*log_save_native)(void *, void *, void *, void *);
static uint64_t (*page_name_hash)(uint64_t, const char *);
static uint32_t page_saver; /* thread that is saving the whole log */
static inline uint64_t print_of(uint64_t print, uint64_t value) {
    print = (print ^ value) * 0x9e3779b97f4a7c15ull;
    return print ^ print >> 29;
}
static uint64_t page_print(const uint8_t *page) {
    const char *const name = FIELD(page, 100, const char *);
    const int32_t events = FIELD(page, 4, int32_t);
    uint64_t print = print_of(print_of(0x6d63736d, FIELD(page, 80, uint32_t)), FIELD(page, 88, uint64_t));
    if (!name || events < 0) return 0;
    for (const char *c = name; ; ++c) { print = print_of(print, (uint8_t)*c); if (!*c) break; }
    print = print_of(print, (uint32_t)events);
    int32_t left = events;
    for (const uint8_t *e = FIELD(page, 8, const uint8_t *); e; e = FIELD(e, 4, const uint8_t *)) {
        if (--left < 0) return 0;
        int32_t kinds = FIELD(e, 20, int32_t);
        print = print_of(print, (uint64_t)FIELD(e, 12, uint32_t) << 32 | FIELD(e, 16, uint32_t));
        print = print_of(print, (uint32_t)kinds);
        for (const uint8_t *k = FIELD(e, 24, const uint8_t *); k; k = FIELD(k, 4, const uint8_t *)) {
            if (--kinds < 0) return 0;
            int32_t values = FIELD(k, 16, int32_t);
            print = print_of(print_of(print, FIELD(k, 8, uint64_t)), (uint32_t)values);
            for (const uint8_t *v = FIELD(k, 20, const uint8_t *); v; v = FIELD(v, 4, const uint8_t *)) {
                if (--values < 0 || v[8] > 2) return 0;
                print = print_of(print_of(print, FIELD(v, 8, uint16_t)), FIELD(v, 16, uint64_t));
            }
            if (values) return 0;
        }
        if (kinds) return 0;
    }
    return left ? 0 : print ? print : 1;
}
static int page_serial(void *page, void *type, void *context, void *stream) {
    const int result = page_serial_native(page, type, context, stream);
    if (FIELD(stream, 28, int32_t) != 2) mcsm_page_loaded(page, result == 1 ? page_print(page) : 0); /* 2: writing */
    return result;
}
#ifdef DEBUG_SOLOADER
static unsigned pages_left_out, pages_written;
#endif
static int page_save(void *page, void *type, void *context, void *info) {
    if (FIELD(page, 104, void *)) return page_save_native(page, type, context, info);
    const uint64_t print = page_print(page);
    if (page_saver && page_saver == thread_pointer()) {
        const char *const name = FIELD(page, 100, const char *);
        if (print && name && name[0] && page_name_hash(0, name) == FIELD(info, 8, uint64_t) && mcsm_page_on_card(page, name, print)) {
            STAT(++pages_left_out);
            return 1;
        }
    }
    STAT(++pages_written);
    mcsm_page_saving(print);
    const int result = page_save_native(page, type, context, info);
    mcsm_page_saving_done();
    return result;
}
static int log_save(void *log, void *type, void *context, void *info) {
    const uint32_t before = page_saver;
#ifdef DEBUG_SOLOADER
    const SceUInt64 start = sceKernelGetProcessTimeWide();
    pages_left_out = pages_written = 0;
#endif
    if (FIELD(log, 20, int32_t) > 0) mcsm_pages_look();
    page_saver = thread_pointer();
    const int result = log_save_native(log, type, context, info);
    page_saver = before;
#ifdef DEBUG_SOLOADER
    _log_print(LT_INFO, "CROWD: event log saved in %u ms, %u pages written, %u already on the card",
               (unsigned)((sceKernelGetProcessTimeWide() - start) / 1000u), pages_written, pages_left_out);
#endif
    return result;
}
__attribute__((noinline)) static int install_pages(void) {
    static const uint32_t push[] = { 0xe92d47f0u, 0xe1a04000u, 0xe5905068u }, serial[] = { 0xe92d4ff0u, 0xe24dd00cu, 0xe1a04003u },
                          log[] = { 0xe92d47f0u, 0xe1a05000u, 0xe5906058u }, crc[] = { 0xe5d2c000u, 0xe2822001u, 0xe35c0000u, 0x012fff1eu };
#ifdef DEBUG_SOLOADER
    SceIoStat st;
    if (sceIoGetstat("ux0:data/mcsm/tune/log_0", &st) >= 0) return 1; /* as the game has it */
#endif
    const uintptr_t save = symbol_at("_ZN16EventStoragePage18MetaOperation_SaveEPvPK20MetaClassDescriptionPK21MetaMemberDescriptionS0_", 0xc96fecu, push, 3);
    const uintptr_t read = symbol_at("_ZN16EventStoragePage28MetaOperation_SerializeAsyncEPvPK20MetaClassDescriptionPK21MetaMemberDescriptionS0_", 0xc969b0u, serial, 3);
    const uintptr_t all = symbol_at("_ZN12EventStorage18MetaOperation_SaveEPvPK20MetaClassDescriptionPK21MetaMemberDescriptionS0_", 0xc9555cu, log, 3);
    const uintptr_t hash = symbol_at("_Z21CRC64_CaseInsensitiveyPKc", 0xc6db14u, crc, 4);
    if (!save || !read || !all || !hash) return 0;
    page_name_hash = (uint64_t (*)(uint64_t, const char *))hash;
    /* The last one is what acts; without the others it must stay out. */
    page_serial_native = (int (*)(void *, void *, void *, void *))replace_function(read, (void *)page_serial);
    if (!page_serial_native) return 0;
    page_save_native = (int (*)(void *, void *, void *, void *))replace_function(save, (void *)page_save);
    if (!page_save_native) return 0;
    log_save_native = (int (*)(void *, void *, void *, void *))replace_function(all, (void *)log_save);
    return log_save_native != NULL;
}

/* ---- searching the event log --------------------------------------------------- */

/* The load menu and the choice statistics ask the log for a list of events, and
 * every save asks for its own mark three times. The engine compares each of the
 * 10000 events or more with each entry of the list, one after the other, and
 * builds and takes apart an "end" iterator for every event: 180 ms at the load
 * menu, about 10 ms for each question of a save.
 *
 * Here the loops' own "current event" goes on to the next event that can be an
 * answer, or to the last one of the page. The engine's code then looks at that
 * event as before, so answers and their order stay the same, and pages are
 * changed by the engine as before. For a list the look is through two tables of
 * bits: they may let an event through that is none, but never leave one out.
 *   Iterator: +12 event, +16 end of the page. Entry of the list: +4 above, +8 and
 * +12 below, +16 name, +24 value (as in an event; severity -1: any value). */
static void *(*log_first)(void *, void *);
static uint32_t find_names[8], find_any[8], find_values[256];
static uint8_t find_ready;
static inline unsigned name_bit(uint64_t name) { return ((uint32_t)name ^ (uint32_t)(name >> 32)) * 0x9e3779b1u >> 24; }
static inline unsigned value_bit(uint64_t name, const uint8_t *v) {
    uint64_t value = FIELD(v, 16, uint64_t);
    if (v[8] == 2 && !(value << 1)) value = 0; /* -0 equals 0 */
    return (unsigned)(print_of(print_of(name, v[8]), value) >> 40) & 8191u;
}
static inline int has_bit(const uint32_t *bits, unsigned at) { return bits[at >> 5] >> (at & 31u) & 1u; }
static inline void set_bit(uint32_t *bits, unsigned at) { bits[at >> 5] |= 1u << (at & 31u); }
/* `top`: the list's own node; its +8 is the first entry. */
static void find_what(const uint8_t *top) {
    memset(find_names, 0, sizeof(find_names)); memset(find_any, 0, sizeof(find_any)); memset(find_values, 0, sizeof(find_values));
    for (const uint8_t *n = FIELD(top, 8, const uint8_t *); n != top; ) {
        const uint64_t name = FIELD(n, 16, uint64_t);
        set_bit(find_names, name_bit(name));
        if (FIELD(n, 33, int8_t) == -1) set_bit(find_any, name_bit(name));
        else set_bit(find_values, value_bit(name, n + 24));
        if (FIELD(n, 12, const uint8_t *)) {
            n = FIELD(n, 12, const uint8_t *);
            while (FIELD(n, 8, const uint8_t *)) n = FIELD(n, 8, const uint8_t *);
        } else {
            const uint8_t *up = FIELD(n, 4, const uint8_t *);
            while (up != top && n == FIELD(up, 12, const uint8_t *)) { n = up; up = FIELD(up, 4, const uint8_t *); }
            n = up;
        }
    }
    find_ready = 1;
}
static int may_be_wanted(const uint8_t *event) {
    for (const uint8_t *k = FIELD(event, 24, const uint8_t *); k; k = FIELD(k, 4, const uint8_t *)) {
        const uint64_t name = FIELD(k, 8, uint64_t);
        const unsigned bit = name_bit(name);
        if (!has_bit(find_names, bit)) continue;
        if (has_bit(find_any, bit)) return 1;
        for (const uint8_t *v = FIELD(k, 20, const uint8_t *); v; v = FIELD(v, 4, const uint8_t *))
            if (has_bit(find_values, value_bit(name, v))) return 1;
    }
    return 0;
}
static void *find_first(void *iterator, void *log) {
    find_ready = 0; /* a new question */
    return log_first(iterator, log);
}
static const uint8_t *find_next(uint8_t *iterator) {
    const uint8_t *e = FIELD(iterator, 12, const uint8_t *), *const end = FIELD(iterator, 16, const uint8_t *), *next;
    if (!find_ready) find_what(iterator - 20); /* both on the stack of the same function */
    for (; !may_be_wanted(e) && (next = FIELD(e, 4, const uint8_t *)) != end; e = next) __builtin_prefetch(next + 256);
    FIELD(iterator, 12, const uint8_t *) = e;
    return e;
}
/* The mark of a save: one name, one value. */
static int is_mark(const uint8_t *event, uint64_t name, const uint8_t *value) {
    const uint8_t *k = FIELD(event, 24, const uint8_t *);
    while (k && FIELD(k, 8, uint64_t) != name) k = FIELD(k, 4, const uint8_t *);
    for (const uint8_t *v = k ? FIELD(k, 20, const uint8_t *) : NULL; v; v = FIELD(v, 4, const uint8_t *)) {
        if (v[8] != value[8]) continue;
        if (v[8] < 2 ? FIELD(v, 16, uint64_t) == FIELD(value, 16, uint64_t) : v[8] == 2 && FIELD(v, 16, double) == FIELD(value, 16, double)) return 1;
    }
    return 0;
}
__attribute__((used)) static const uint8_t *find_mark(uint8_t *iterator, const uint64_t *name, const uint8_t *value) {
    const uint8_t *e = FIELD(iterator, 12, const uint8_t *), *const end = FIELD(iterator, 16, const uint8_t *), *next;
    for (; !is_mark(e, *name, value) && (next = FIELD(e, 4, const uint8_t *)) != end; e = next) __builtin_prefetch(next + 256);
    FIELD(iterator, 12, const uint8_t *) = e;
    return e;
}
/* luaDeleteAllEventsAfterEvent has the name's address in r8 and the value's in r10. */
__attribute__((naked)) static void find_mark_from(void) {
    __asm__ volatile("mov r1, r8\n\tmov r2, r10\n\tb find_mark");
}
__attribute__((noinline)) static int install_find(void) {
    static const uint32_t get[] = { 0xe590000cu, 0xe12fff1eu }, first[] = { 0xe92d4038u, 0xe1a05001u, 0xe1a04000u },
        ask_a[] = { 0xe28d6060u, 0xe1a00006u }, ask_b[] = { 0xe28d30d8u, 0xe1a01006u, 0xe58d3008u },
        ask_c[] = { 0xe59d0008u }, ask_d[] = { 0xe59d60ccu, 0xe59d3024u, 0xe58d002cu, 0xe1560003u, 0x0a00008eu },
        ask_e[] = { 0xe1d632d1u, 0xe3730001u, 0x0a000004u, 0xe1a00005u, 0xe2861018u },
        mark_a[] = { 0xe1a00004u }, mark_b[] = { 0xe1a01008u }, mark_c[] = { 0xe3500000u, 0x0a000003u, 0xe1a0100au };
    static const struct { uint32_t at; const uint32_t *words; uint8_t count; } around[] = {
        { 0xcbda28u, ask_a, 2 }, { 0xcbda34u, ask_b, 3 }, { 0xcbdb34u, ask_c, 1 }, { 0xcbdb3cu, ask_d, 5 }, { 0xcbdbc4u, ask_e, 5 },
        { 0xcbcaccu, mark_a, 1 }, { 0xcbcad4u, mark_b, 1 }, { 0xcbcadcu, mark_c, 3 } };
#ifdef DEBUG_SOLOADER
    SceIoStat st;
    if (sceIoGetstat("ux0:data/mcsm/tune/find_0", &st) >= 0) return 1; /* as the game has it */
#endif
    const uintptr_t t = engine->text_base;
    const uintptr_t current = symbol_at("_ZNK12EventStorage12IteratorBase10GetCurrentEv", 0xc93700u, get, 2);
    const uintptr_t start = symbol_at("_ZN12EventStorage8GetFirstEv", 0xc94090u, first, 3);
    if (!current || !start) return 0;
    for (unsigned i = 0; i < sizeof(around) / sizeof(*around); ++i)
        if (!so_text_range_valid(engine, t + around[i].at, around[i].count * 4u) ||
            memcmp((const void *)(t + around[i].at), around[i].words, around[i].count * 4u)) return 0;
    log_first = (void *(*)(void *, void *))start;
    /* Without the first of a pair the second would use the list of an earlier question. */
    return redirect_call(t + 0xcbda30u, start, (void *)find_first) && redirect_call(t + 0xcbdb38u, current, (void *)find_next) &&
           redirect_call(t + 0xcbcad0u, current, (void *)find_mark_from);
}

/* ---- memory barriers inside list walks ------------------------------------ */

/* The compiler put a full barrier (dmb) into loops that run thousands of times
 * a frame. None of these orders anything:
 *  - ObjOwner::GetObjData<T> checks "type is registered" again for every entry
 *    of an object's list, then only compares the type's address. The path that
 *    really uses the type has a barrier of its own.
 *  - GPool::Alloc and Free follow a chain of pools; each load uses the address
 *    of the one before, which the processor keeps in order by itself.
 *  - the object cache's sort compares two handles on the game thread and reads
 *    a constant that the same thread set up.
 * Each place is checked with the instructions around it. */
__attribute__((noinline)) static unsigned install_barriers(void) {
    static const uint32_t type_loops[] = {
        0x83f76cu, 0x855d2cu, 0x876bb4u, 0x877fb8u, 0x879510u, 0x87e548u, 0x891584u, 0x8aa850u,
        0x8b99bcu, 0x8d22dcu, 0x8e3194u, 0x8e4e34u, 0x8ea0b0u, 0x905298u, 0x917760u, 0x97c5a0u,
        0x97c910u, 0x9e3060u, 0xa6fb48u, 0xa7eca8u, 0xbf1440u, 0xbf4b3cu, 0xc31330u, 0xd053c8u };
    static const uint32_t others[][3] = {
        { 0xc78444u, 0xe5940000u, 0xe3d00001u }, { 0xc78458u, 0xe5900000u, 0xe3d00001u },
        { 0xc78560u, 0xe1a05001u, 0xe3d44001u }, { 0xc78574u, 0xe5944000u, 0xe3d44001u },
        { 0x96840cu, 0xe5d73000u, 0xe3130001u } };
    static const uint32_t nothing = 0xe320f000u;
    const unsigned loops = sizeof(type_loops) / sizeof(*type_loops), rest = sizeof(others) / sizeof(*others);
    unsigned done = 0;
    for (unsigned i = 0; i < loops + rest; ++i) {
        const uintptr_t at = engine->text_base + (i < loops ? type_loops[i] : others[i - loops][0]);
        if (!so_text_range_valid(engine, at - 4u, 12)) continue;
        const uint32_t *w = (const uint32_t *)at;
        const int same = i < loops ? (w[-1] == 0xe5983010u && w[1] == 0xe2133202u) || (w[-1] == 0xe5943010u && w[1] == 0xe3130202u)
                                   : w[-1] == others[i - loops][1] && w[1] == others[i - loops][2];
        if (w[0] != 0xf57ff05fu || !same) continue;
        write_code(at, &nothing, 1);
        ++done;
    }
    if (done != loops + rest) _log_print(LT_WARN, "CROWD: %u of %u barriers left as they were", loops + rest - done, loops + rest);
    return done;
}

/* ---- small engine routines, rewritten --------------------------------------- */

/* GPool::Free: the engine's small-object pools, used for nearly every list
 * entry. A free divided the address by the entry size in software (the CPU has
 * no divide instruction). Same lists, lock, marks and counts in one function;
 * the engine's own code takes whatever is not in a pool. (Alloc has no division:
 * rewriting it the same way gained nothing.) */
typedef struct PoolBlock { uint32_t next; int free_index, size, align; uint8_t owned, pad[3]; int count, unused; uintptr_t base; } PoolBlock;
typedef struct { uint32_t links[4]; pthread_mutex_t_bionic lock; volatile uint32_t blocks; } PoolSet;
_Static_assert(sizeof(pthread_mutex_t_bionic) == 4 && offsetof(PoolSet, blocks) == 20 && offsetof(PoolBlock, base) == 28 &&
               offsetof(PoolBlock, unused) == 24, "engine layout");
static int (*pool_free_native)(PoolSet *, uintptr_t);
/* offset / size when it divides evenly: shift out the twos, then multiply by
 * the inverse of the odd part (three steps of Newton's method). */
static inline uint32_t exact_index(uint32_t offset, uint32_t size) {
    const unsigned twos = (unsigned)__builtin_ctz(size);
    const uint32_t odd = size >> twos;
    uint32_t inverse = (3u * odd) ^ 2u;          /* right in 5 bits */
    inverse *= 2u - odd * inverse;               /* 10 */
    inverse *= 2u - odd * inverse;               /* 20 */
    inverse *= 2u - odd * inverse;               /* 40 */
    return (offset >> twos) * inverse;
}
static int pool_free(PoolSet *set, uintptr_t p) {
    if (!(enabled & CROWD_ROUTINES)) return pool_free_native(set, p);
    for (PoolBlock *b = (PoolBlock *)(set->blocks & ~1u); b; b = (PoolBlock *)(b->next & ~1u)) {
        const uintptr_t base = b->base;
        const uint32_t size = (uint32_t)b->size;
        if (p < base || p >= base + size * (uint32_t)b->count) continue;
        const uint32_t offset = p - base, index = exact_index(offset, size);
        if (index * size != offset || index >= (uint32_t)b->count) break; /* not the start of an entry */
        pthread_mutex_lock_soloader(&set->lock);
        FIELD(p, 0, int) = b->free_index;
        FIELD(p, 4, uint32_t) = 0x12345678u;
        ++b->unused;
        b->free_index = (int)index;
        pthread_mutex_unlock_soloader(&set->lock);
        return 1;
    }
    return pool_free_native(set, p);
}

/* TTArchive2::_FindResource: entries sorted by a 64-bit hash of the name. Such
 * numbers are spread evenly, so the name itself says about where its entry is;
 * two corrections land within a few entries. The bounds shrink at every step
 * like the engine's binary search, so uneven tables only take longer. Two equal
 * names in one archive are left to the engine (either could be the answer). */
static uintptr_t (*archive_find_native)(void *, const uint64_t *);
static uintptr_t archive_find(void *archive, const uint64_t *name) {
    /* Not opened yet: the engine opens it first. */
    if (!(enabled & CROWD_ROUTINES) || !FIELD(archive, 48, uint32_t) || !FIELD(archive, 52, uint32_t))
        return archive_find_native(archive, name);
    const int count = FIELD(archive, 60, int);
    const uintptr_t table = FIELD(archive, 68, uintptr_t);
    const uint64_t key = *name;
    int low = 0, high = count - 1, step = 1, below = 0, above = 0;
    if (count <= 0) return 0;
    int at = (int)(((key >> 32) * (uint32_t)count) >> 32);
    for (unsigned turn = 0; low <= high; ++turn) {
        const uintptr_t entry = table + (uint32_t)at * 24u;
        const uint64_t here = FIELD(entry, 0, uint64_t);
        if (here == key) {
            if ((at > 0 && FIELD(entry - 24u, 0, uint64_t) == key) || (at + 1 < count && FIELD(entry + 24u, 0, uint64_t) == key))
                return archive_find_native(archive, name);
            return entry;
        }
        const int up = key > here;
        if (up) low = at + 1; else high = at - 1;
        if (turn < 2) {
            const uint64_t apart = up ? key - here : here - key;
            const int move = 1 + (int)(((apart >> 32) * (uint32_t)count) >> 32);
            at = up ? at + move : at - move;
        } else {
            /* Close by now: walk away in doubling steps until passed, then halve. */
            if (up) below = 1; else above = 1;
            if (below && above) at = (low + high) >> 1;
            else { at = up ? at + step : at - step; step *= 2; }
        }
        if (at < low) at = low;
        if (at > high) at = high;
    }
    return 0;
}

/* Symbol::c_str: the hash in decimal, through sprintf("%llu") and a software
 * 64-bit division for every digit. Text objects ask for it every frame. Same
 * text in the engine's same buffer. */
static char *symbol_text_at;
static const char *(*symbol_text_native)(const uint64_t *);
static inline uint64_t div_1e9(uint64_t n) {
    /* (n >> 9) * M >> 75, exact for every 64-bit n */
    const uint64_t a = n >> 9, m = 0x44B82FA09B5A53ull;
    const uint64_t al = (uint32_t)a, ah = a >> 32, ml = (uint32_t)m, mh = m >> 32;
    const uint64_t ll = al * ml, lh = al * mh, hl = ah * ml;
    const uint64_t mid = (ll >> 32) + (uint32_t)lh + (uint32_t)hl;
    return (ah * mh + (lh >> 32) + (hl >> 32) + (mid >> 32)) >> 11;
}
static const char *symbol_text(const uint64_t *symbol) {
    if (!(enabled & CROWD_ROUTINES)) return symbol_text_native(symbol);
    char text[24], *p = text + sizeof(text);
    uint64_t left = *symbol;
    *--p = 0;
    for (;;) {
        const uint64_t rest = div_1e9(left);
        uint32_t part = (uint32_t)left - (uint32_t)rest * 1000000000u;
        for (int i = 0; i < 9 && (rest || part || (!left && !i)); ++i) {
            const uint32_t tenth = (uint32_t)(((uint64_t)part * 0xCCCCCCCDu) >> 35);
            *--p = (char)('0' + (part - tenth * 10u));
            part = tenth;
        }
        if (!rest) break;
        left = rest;
    }
    memcpy(symbol_text_at, p, (size_t)(text + sizeof(text) - p));
    return symbol_text_at;
}

/* An archive's list of names is read through 64 and 128 KB buffers that were
 * cleared one byte at a time, one of them twice. */
static void clear_buffer(void *p, int value, uint32_t size) { if (p) memset(p, value, size); }
static void clear_sized(void *p, int size) { if (p && size > 0) memset(p, 0, (size_t)size); }
static uint32_t call_through(uintptr_t site, void *function) {
    const uintptr_t island = so_alloc_arena(engine, 0, site, 8);
    const intptr_t delta = (intptr_t)island - (intptr_t)site - 8;
    if (!island || (island & 3u) || delta < -33554432 || delta > 33554428) return 0;
    const uint32_t jump[2] = { 0xe51ff004u, (uint32_t)(uintptr_t)function };
    write_code(island, jump, 2);
    return 0xeb000000u | (((uint32_t)delta >> 2) & 0xffffffu);
}
static int install_clears(void) {
    enum { NOP = 0xe320f000 };
    static const uint32_t loop[] = { 0xe3530000u, 0xe2833001u, 0x15431001u, 0xe1530002u, 0x1afffffau };
    static const struct { uint32_t at, end; } places[] = { { 0xb8566cu, 0xe2832801u }, { 0xb86080u, 0xe2832802u } };
    static const uint32_t again[] = { 0xe3510000u, 0xc3a03000u, 0xc1a00003u, 0xda000004u, 0xe59d207cu, 0xe7c20003u, 0xe2833001u, 0xe1530001u, 0x1afffffau };
    const uintptr_t t = engine->text_base, second = t + 0xb85688u;
    for (unsigned i = 0; i < 2; ++i)
        if (*(const uint32_t *)(t + places[i].at) != places[i].end || memcmp((const void *)(t + places[i].at + 4u), loop, sizeof(loop))) return 0;
    if (memcmp((const void *)second, again, sizeof(again))) return 0;
    for (unsigned i = 0; i < 2; ++i) {
        const uintptr_t at = t + places[i].at;
        const uint32_t call = call_through(at + 12u, (void *)clear_buffer);
        if (!call) return 0;
        /* mov r0, r3; mov r1, #0; mov r2, #size; bl; nothing more */
        const uint32_t code[6] = { 0xe1a00003u, 0xe3a01000u, 0xe3a02000u | (places[i].end & 0xfffu), call, NOP, NOP };
        write_code(at, code, 6);
    }
    const uint32_t call = call_through(second + 4u, (void *)clear_sized);
    if (!call) return 0;
    /* ldr r0, [sp, #124] (r1 is the size); bl; b to the end of the loop */
    const uint32_t code[3] = { 0xe59d007cu, call, 0xea000005u };
    write_code(second, code, 3);
    return 1;
}
__attribute__((noinline)) static int install_routines(void) {
    const uintptr_t t = engine->text_base;
    static const uint32_t release[] = { 0xe92d40f8u, 0xe1a07000u, 0xe5904014u };
    static const uint32_t find[] = { 0xe92d40f0u, 0xe24dd00cu, 0xe28d3008u };
    const uintptr_t f = symbol_at("_ZN5GPool4FreeEPv", 0xc78550u, release, 3);
    const uintptr_t r = symbol_at("_ZN10TTArchive213_FindResourceERK6Symbol", 0xb85cd0u, find, 3);
    const uintptr_t c = so_symbol(engine, "_ZNK6Symbol5c_strEv"), o = so_symbol(engine, "_ZN11ConsoleBaselsERK6Symbol");
    unsigned done = 0;
    if (f && (pool_free_native = (int (*)(PoolSet *, uintptr_t))replace_function(f, (void *)pool_free))) ++done;
    if (r && (archive_find_native = (uintptr_t (*)(void *, const uint64_t *))replace_function(r, (void *)archive_find))) ++done;
    /* push; ldr r4, [pc, #28]: the second word depends on its address, so the original is a small copy of the whole function. */
    static const uint32_t text[] = { 0xe92d4010u, 0xe59f401cu, 0xe59f101cu, 0xe08f4004u, 0xe1c020d0u, 0xe08f1001u, 0xe1a00004u };
    if (c - t == 0xc76774u && !memcmp((const void *)c, text, sizeof(text)) &&
        !strcmp((const char *)(c + 0x1cu + *(const uint32_t *)(c + 0x2cu)), "%llu")) {
        const uintptr_t copy = so_alloc_arena(engine, 0, c, 48);
        if (copy && !(copy & 3u)) {
            uint32_t code[12];
            memcpy(code, (const void *)c, sizeof(code));
            symbol_text_at = (char *)(c + 0x14u + code[10]);
            const uintptr_t target = c + 0x1cu + 8u + (uintptr_t)(intptr_t)((int32_t)(code[7] << 8) >> 6);
            code[7] = 0xeb000000u | (((uint32_t)(target - (copy + 0x1cu) - 8u) >> 2) & 0xffffffu);
            code[10] += (uint32_t)(c - copy); code[11] += (uint32_t)(c - copy);
            write_code(copy, code, 12);
            symbol_text_native = (const char *(*)(const uint64_t *))copy;
            (void)hook_addr(c, (uintptr_t)symbol_text);
            kuKernelFlushCaches((void *)c, 8);
            ++done;
        }
    }
    /* ConsoleBase << Symbol makes that text and throws it away. bx lr: returns the console, as before. */
    static const uint32_t console[] = { 0xe92d4010u, 0xe24dd008u, 0xe1a04000u, 0xe28d0004u }, leave = 0xe12fff1eu;
    if (o - t == 0xc6d0d0u && !memcmp((const void *)o, console, sizeof(console))) { write_code(o, &leave, 1); ++done; }
    if (install_clears()) ++done;
    if (done != 5) _log_print(LT_WARN, "CROWD: %u of 5 small routines replaced", done);
    return done != 0;
}

/* ---- names in archives ------------------------------------------------------- */

/* Whenever a set of resources is switched on or off, the sound system asks every
 * open archive for its "*.soundeventbankmap" files, and for that each archive
 * reads all of its names from the card again: a freeze of two seconds in the
 * Episode 4 storm. An archive never changes, so the answer to a question that
 * was asked before is kept. The key is made from the archive's own index (its
 * size and the 64-bit hash of every name in it) and the text of
 * the question, not the address of anything, so another archive in the same
 * place is another question. The answers for the game's own archives are built
 * in: without them the first question of a session read the names of 129
 * archives, 1.4 seconds of card time in the recordings. */
#include "utils/archive_answers.h"
enum { NAMES_ANSWERS = 1024, NAMES_EACH = 256, NAMES_ALL = 4096 };
typedef struct { uint32_t type, allocator, color; uintptr_t root, first, last; uint32_t count; } StringSet; /* std::set: header at +8 */
typedef struct { uint32_t color; uintptr_t parent, left, right; const char *text; } StringNode;
_Static_assert(sizeof(StringSet) == 28 && offsetof(StringSet, root) == 12 && offsetof(StringNode, text) == 16, "engine layout");
static struct { uint64_t key; uint16_t first, count; } names_answer[NAMES_ANSWERS];
static const char *names_text[NAMES_ALL];  /* engine strings, kept for good */
static unsigned names_answers, names_used;
static atomic_flag names_busy = ATOMIC_FLAG_INIT;
static int (*names_native)(void *, void *, StringSet *, const char *const *);
static void (*string_make)(const char **, const char *);
static void *(*string_insert)(void *, void *, void *, const char *const *);
static void (*string_erase)(void *, uintptr_t);
#ifdef DEBUG_SOLOADER
static unsigned names_hits;
#endif

static uint64_t names_mix(uint64_t h, uint64_t v) { h ^= v; h *= 0x9E3779B97F4A7C15ull; return h ^ (h >> 29); }
static uint64_t names_key(void *archive, const char *mask) {
    const unsigned count = FIELD(archive, 60, uint32_t);
    const uint64_t *entry = FIELD(archive, 68, const uint64_t *);
    if (!FIELD(archive, 48, uint32_t) || !FIELD(archive, 52, uint32_t) || (int)count <= 0 || !entry) return 0;
    uint64_t h = names_mix(count, FIELD(archive, 84, uint32_t));
    for (unsigned i = 0; i < count; ++i, entry += 3) {
        __builtin_prefetch(entry + 24);
        h = names_mix(h, *entry);
    }
    for (; *mask; ++mask) h = names_mix(h, (uint8_t)*mask);
    return h ? h : 1u;
}
/* std::set::insert */
static void names_insert(StringSet *set, const char *const *text) {
    uintptr_t at = set->root, parent = (uintptr_t)&set->color;
    while (at) {
        const StringNode *n = (const StringNode *)at;
        const uint32_t a = FIELD(*text, -12, uint32_t), b = FIELD(n->text, -12, uint32_t);
        int c = memcmp(*text, n->text, a < b ? a : b);
        if (!c) c = (int)(a - b);
        if (!c) return;
        parent = at;
        at = c < 0 ? n->left : n->right;
    }
    string_insert(&set->allocator, NULL, (void *)parent, text);
}
static unsigned names_collect(uintptr_t at, const char **out, unsigned have, unsigned most) {
    for (; at && have <= most; at = ((const StringNode *)at)->right) {
        have = names_collect(((const StringNode *)at)->left, out, have, most);
        if (have < most) out[have] = ((const StringNode *)at)->text;
        ++have;
    }
    return have;
}
/* With names_busy held. */
static int names_keep(uint64_t key, const char *const *list, unsigned count) {
    if (names_answers >= NAMES_ANSWERS || names_used + count > NAMES_ALL) return 0;
    for (unsigned k = 0; k < count; ++k) string_make(&names_text[names_used + k], list[k]);
    names_answer[names_answers].first = (uint16_t)names_used;
    names_answer[names_answers].count = (uint16_t)count;
    names_answer[names_answers++].key = key;
    names_used += count;
    return 1;
}
static int names_built_in(uint64_t key) {
    unsigned low = 0, high = ARCHIVE_ANSWERS;
    while (low < high) {
        const unsigned m = (low + high) / 2u;
        if (archive_answer_keys[m] < key) low = m + 1u; else high = m;
    }
    if (low == ARCHIVE_ANSWERS || archive_answer_keys[low] != key) return 0;
    const unsigned name = archive_answer_name[low];
    return names_keep(key, name ? &archive_answer_names[name - 1u] : NULL, name != 0);
}
static int names_find(void *archive, void *symbols, StringSet *names, const char *const *mask) {
    if (!(enabled & CROWD_NAMES) || symbols || !names || !mask || !*mask) return names_native(archive, symbols, names, mask);
    uint64_t key = names_key(archive, *mask);
    if (key && !atomic_flag_test_and_set_explicit(&names_busy, memory_order_acquire)) {
        unsigned i = 0;
        while (i < names_answers && names_answer[i].key != key) ++i;
        if (i < names_answers || names_built_in(key)) {
            for (unsigned k = 0; k < names_answer[i].count; ++k) names_insert(names, &names_text[names_answer[i].first + k]);
            STAT(++names_hits);
            atomic_flag_clear_explicit(&names_busy, memory_order_release);
            return 1;
        }
        atomic_flag_clear_explicit(&names_busy, memory_order_release);
    }
    /* First time: let the engine answer into a set of our own, and copy it from there. */
    StringSet found = { 0 };
    found.first = found.last = (uintptr_t)&found.color;
    const unsigned failed = atomic_load_explicit(&mcsm_asset_reads_failed, memory_order_acquire);
    const int ok = names_native(archive, NULL, &found, mask);
    /* The engine says yes even when the card did not answer. Then ask again next time. */
    const int complete = failed == atomic_load_explicit(&mcsm_asset_reads_failed, memory_order_acquire);
    const char *list[NAMES_EACH];
    const unsigned count = names_collect(found.root, list, 0, NAMES_EACH);
    if (count > NAMES_EACH) {
        /* Too many to keep: a plain call, into the caller's set. */
        string_erase(&found.allocator, found.root);
        return names_native(archive, NULL, names, mask);
    }
    for (unsigned k = 0; k < count; ++k) names_insert(names, &list[k]);
    if (!key) key = names_key(archive, *mask); /* the engine has opened it by now */
    if (ok && complete && key && !atomic_flag_test_and_set_explicit(&names_busy, memory_order_acquire)) {
        if (names_keep(key, list, count)) {
            STAT(names_answers % 32u ? 0 : _log_print(LT_INFO, "CROWD: archive names: %u answers kept, %u names, %u reads saved", names_answers, names_used, names_hits));
        }
        atomic_flag_clear_explicit(&names_busy, memory_order_release);
    }
    string_erase(&found.allocator, found.root);
    return ok;
}
__attribute__((noinline)) static int install_names(void) {
    static const uint32_t find[] = { 0xe92d4ff0u, 0xe1a08000u, 0xed2d8b02u, 0xe24dd0dcu }, make[] = { 0xe92d43f0u, 0xe2519000u, 0xe59f7110u, 0xe24dd00cu };
    static const uint32_t insert[] = { 0xe3510000u, 0xe92d43f0u, 0xe1a05000u, 0xe24dd00cu }, erase[] = { 0xe92d4ff0u, 0xe2513000u, 0xe24dd02cu, 0xe59f87d4u };
    const uintptr_t f = symbol_at("_ZN10TTArchive213_GetResourcesEP3SetI6SymbolSt4lessIS1_EEPS0_I6StringS2_IS6_EEPK10StringMask", 0xb85ffcu, find, 4);
    string_make = (void (*)(const char **, const char *))symbol_at("_ZN6StringC1EPKc", 0x570da8u, make, 4);
    string_insert = (void *(*)(void *, void *, void *, const char *const *))symbol_at(
        "_ZNSt8_Rb_treeI6StringS0_St9_IdentityIS0_ESt4lessIS0_E12StdAllocatorIS0_EE10_M_insert_IS0_EESt17_Rb_tree_iteratorIS0_EPSt18_Rb_tree_node_baseSC_OT_", 0x59f530u, insert, 4);
    string_erase = (void (*)(void *, uintptr_t))symbol_at("_ZNSt8_Rb_treeI6StringS0_St9_IdentityIS0_ESt4lessIS0_E12StdAllocatorIS0_EE8_M_eraseEPSt13_Rb_tree_nodeIS0_E", 0x59dad4u, erase, 4);
    if (!f || !string_make || !string_insert || !string_erase) return 0;
    names_native = (int (*)(void *, void *, StringSet *, const char *const *))replace_function(f, (void *)names_find);
    return names_native != NULL;
}

/* ---- order of the object cache ------------------------------------------------ */

/* Every frame the engine puts a part of its list of cached objects in order, so
 * that what was not needed for longest is unloaded first: up to 64 entries far
 * apart and up to 64 side by side, for each of two managers. Each comparison
 * followed six pointers again. Here every object is read once, the numbers that
 * decide are kept, and the pointers are written back at the end.
 *
 * The engine's rule is not a strict order (an old and a recent object count as
 * equal, whatever a third one says), so the result depends on the steps. These
 * are the ones of the engine's std::sort. Whatever it would only do in a rare
 * case (heap sort, reading beside the part to sort) is left to it: nothing has
 * been written by then. */
enum { CACHE_RING = 1024, CACHE_MOST = 64, CACHE_AGE = 0, CACHE_LATER = 1, CACHE_LOADING = 2 };
typedef struct { uintptr_t *ring; int at; } CachePlace;
typedef struct { int kind, value, age; uintptr_t object; } CacheKey;
static const volatile uint32_t *cache_never, *cache_ready, *cache_unset, *cache_time, *cache_frame;
static uintptr_t cache_text;
static void hash_on_this_thread(void);
/* Floats as integers of the same order; the caller keeps NaN out. */
static inline int float_order(uint32_t bits) {
    if (bits == 0x80000000u) return 0;
    return (int)(bits ^ (uint32_t)((int)bits >> 31 & 0x7fffffff));
}
static inline int float_bad(uint32_t bits) { return (bits & 0x7fffffffu) > 0x7f800000u; }
static inline uint32_t float_bits(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }
static inline float bits_float(uint32_t b) { float f; memcpy(&f, &b, 4); return f; }
/* HandleObjectInfo's comparison (0x9683e8): should a stand in front of b? */
static inline int cache_before(const CacheKey *a, const CacheKey *b) {
    if (a->kind == CACHE_LOADING) return b->kind != CACHE_LOADING || a->value < b->value;
    if (b->kind == CACHE_LOADING) return 0;
    if (a->kind == CACHE_LATER) return b->kind == CACHE_LATER ? a->value > b->value : (uint32_t)b->age <= 119u;
    if (b->kind == CACHE_LATER) return (uint32_t)a->age > 119u;
    return ((uint32_t)a->age > 119u || (uint32_t)b->age <= 119u) && a->age < b->age;
}
static int cache_keys(CacheKey *key, const uintptr_t *ring, unsigned from, unsigned step, unsigned count) {
    const uint32_t never_bits = *cache_never, unset_bits = *cache_unset, soon_bits = float_bits(bits_float(*cache_time) + 0.5f);
    if (float_bad(never_bits) || float_bad(unset_bits) || float_bad(soon_bits)) return 0;
    const int never = float_order(never_bits), soon = float_order(soon_bits);
    const uint32_t frame = *cache_frame;
    for (unsigned i = 0; i < count; ++i) {
        const uintptr_t o = ring[(from + i * step) & (CACHE_RING - 1)];
        key[i].object = o;
        __builtin_prefetch((const void *)(o + 40u));
        __builtin_prefetch((const void *)(o + 60u));
    }
    for (unsigned i = 0; i < count; ++i) __builtin_prefetch(FIELD(key[i].object, 60, const void *));
    for (unsigned i = 0; i < count; ++i) {
        CacheKey *k = key + i;
        const uintptr_t o = k->object, slot = FIELD(o, 60, uintptr_t), owner = slot ? FIELD(slot, 0, uintptr_t) : 0;
        if (slot && !owner && !FIELD(slot, 4, uint32_t)) return 0; /* the engine frees such a slot here */
        const uint32_t due = owner ? FIELD(o, 56, uint32_t) : unset_bits, later = FIELD(o, 52, uint32_t);
        if (float_bad(due)) return 0;
        k->kind = CACHE_AGE;
        k->age = (int)(frame - FIELD(o, 40, uint32_t));
        if (float_order(due) != never) {
            if (!owner) return 0;
            const uint32_t apart = float_bits(bits_float(due) - FIELD(owner, 8, float));
            if (float_bad(apart)) return 0;
            const int order = float_order(apart);
            if (order < 0x40800000 /* 4 seconds */ && order >= float_order(0xff7fffffu)) { k->kind = CACHE_LOADING; k->value = order; continue; }
        }
        if (!float_bad(later) && float_order(later) != never && float_order(later) > soon) { k->kind = CACHE_LATER; k->value = float_order(later); }
    }
    return 1;
}
#define CACHE_SWAP(a, b) do { const CacheKey *const t_ = (a); (a) = (b); (b) = t_; } while (0)
/* From i down, as long as the value belongs further ahead. */
static inline int cache_insert(const CacheKey **order, int i) {
    const CacheKey *const value = order[i];
    for (; i > 0; --i) {
        if (!cache_before(value, order[i - 1])) { order[i] = value; return 1; }
        order[i] = order[i - 1];
    }
    return 0; /* the engine would go on beside the part to sort */
}
static int cache_split(const CacheKey **order, int first, int last, int count, int depth) {
    while (last - first > 16) {
        if (depth-- == 0) return 0;
        const int a = first + 1, b = first + (last - first) / 2, c = last - 1;
        int middle;
        if (cache_before(order[a], order[b])) middle = cache_before(order[b], order[c]) ? b : cache_before(order[a], order[c]) ? c : a;
        else middle = cache_before(order[a], order[c]) ? a : cache_before(order[b], order[c]) ? c : b;
        CACHE_SWAP(order[first], order[middle]);
        const CacheKey *const pivot = order[first];
        int low = first + 1, high = last;
        for (;;) {
            while (cache_before(order[low], pivot)) if (++low >= count) return 0;
            --high;
            while (cache_before(pivot, order[high])) if (--high < 0) return 0;
            if (low >= high) break;
            CACHE_SWAP(order[low], order[high]);
            if (++low >= count) return 0;
        }
        if (!cache_split(order, low, last, count, depth)) return 0;
        last = low;
    }
    return 1;
}
static int cache_sort(uintptr_t *ring, unsigned from, unsigned step, unsigned count, int depth) {
    CacheKey key[CACHE_MOST];
    const CacheKey *order[CACHE_MOST];
    if (count > CACHE_MOST || !cache_keys(key, ring, from, step, count)) return 0;
    for (unsigned i = 0; i < count; ++i) order[i] = key + i;
    if (!cache_split(order, 0, (int)count, (int)count, depth)) return 0;
    for (int i = 1; i < (int)count; ++i) {
        if (i < 16 && cache_before(order[i], order[0])) {
            const CacheKey *const value = order[i];
            memmove(order + 1, order, (size_t)i * sizeof(*order));
            order[0] = value;
        } else if (!cache_insert(order, i)) return 0;
    }
    for (unsigned i = 0; i < count; ++i)
        if (order[i] != key + i) ring[(from + i * step) & (CACHE_RING - 1)] = order[i]->object;
    return 1;
}
/* In place of the engine's two calls: returns where to go on, its own sort or
 * behind everything that belongs to it. */
__attribute__((used)) static uintptr_t cache_order(const CachePlace *first, const CachePlace *last, int depth, uintptr_t back) {
    const int far = back == cache_text + 0x96bc10u;
    hash_on_this_thread(); /* the thread that runs the cache: the game thread */
    if ((enabled & CROWD_ROUTINES) && (*cache_ready & 1u) && first->ring == last->ring && last->at >= first->at) {
        const unsigned step = far ? 16u : 1u, head = (unsigned)((first->ring[CACHE_RING] - (uintptr_t)first->ring) / 4u);
        if (cache_sort(first->ring, head + (unsigned)first->at, step, (unsigned)(last->at - first->at) / step, depth))
            return cache_text + (far ? 0x96bc78u : 0x96bf50u);
    }
    return cache_text + (far ? 0x96b0d8u : 0x96b7bcu);
}
__attribute__((naked)) static void cache_entry(void) {
    __asm__ volatile("push {r0-r4, lr}\n\tmov r3, lr\n\tbl cache_order\n\tmov r12, r0\n\tpop {r0-r4, lr}\n\tbx r12\n");
}
__attribute__((noinline)) static int install_cache_order(void) {
    const uintptr_t t = engine->text_base, compare = t + 0x9683e8u;
    static const uint32_t start[] = { 0xe92d41f0u, 0xe1a06000u, 0xed2d8b02u, 0xe1a05001u }, far[] = { 0xe59d3000u, 0xe59dc004u, 0xe3530010u },
        behind[] = { 0xe5948030u, 0xe595a010u }, near[] = { 0xe59dc000u, 0xe35c0010u }, end[] = { 0xe5953014u, 0xe2833020u, 0xe5853014u };
    if (so_symbol(engine, "_ZN11ObjCacheMgr24_IncrementalManageMemoryERNS_28IncrementalManageMemoryStateE") - t != 0x96bab4u ||
        memcmp((const void *)compare, start, sizeof(start)) || memcmp((const void *)(t + 0x96bc10u), far, sizeof(far)) ||
        memcmp((const void *)(t + 0x96bc78u), behind, sizeof(behind)) || memcmp((const void *)(t + 0x96bec8u), near, sizeof(near)) ||
        memcmp((const void *)(t + 0x96bf50u), end, sizeof(end))) return 0;
    /* The comparison's own literals say where its numbers are. */
    const uint32_t *const w = (const uint32_t *)(t + 0x968778u);
    const uintptr_t got = t + 0x96840cu + w[1];
    cache_ready = (const volatile uint32_t *)(t + 0x968408u + w[0]);
    cache_never = (const volatile uint32_t *)(t + 0x968494u + w[2]);
    cache_unset = FIELD(got + w[3], 0, const volatile uint32_t *);
    cache_time = FIELD(got + w[4], 0, const volatile uint32_t *);
    cache_frame = FIELD(got + w[5], 0, const volatile uint32_t *);
    if ((uintptr_t)cache_frame != so_symbol(engine, "_ZN16HandleObjectInfo14smCurrentFrameE") || ((uintptr_t)cache_ready & 3u) ||
        (uintptr_t)cache_time != so_symbol(engine, "_ZN7Metrics10mTotalTimeE") ||
        (uintptr_t)cache_unset != so_symbol(engine, "_ZN16HandleObjectInfo17kTimeNotAvailableE")) return 0;
    cache_text = t;
    const int a = redirect_call(t + 0x96bc0cu, t + 0x96b0d8u, (void *)cache_entry);
    const int b = redirect_call(t + 0x96bec4u, t + 0x96b7bcu, (void *)cache_entry);
    return a && b;
}

/* ---- names turned into numbers, and a clock nobody reads ------------------------ */

/* Symbol(text) hashes the text one letter at a time. Look-at, the character
 * models, sounds and scripts do it every frame with the same few texts. Keep the
 * last answers by address: a text inside the engine's own code can not change;
 * any other one is compared, four letters at a time. Game thread only. */
enum { HASH_KEPT = 256, HASH_TEXT = 48 };
typedef uint32_t __attribute__((may_alias)) TextWord;
typedef struct { uintptr_t at; uint32_t size; uint64_t hash; uint8_t text[HASH_TEXT]; } __attribute__((aligned(32))) KeptHash;
_Static_assert(sizeof(KeptHash) == 64, "two cache lines");
static KeptHash kept_hash[HASH_KEPT] __attribute__((aligned(64)));
static struct { uintptr_t code, size, thread; uint64_t (*native)(uint64_t, const char *); } hash_of;
__attribute__((noinline)) static uint64_t hash_new(KeptHash *k, const char *text, int fixed) {
    const uint64_t hash = hash_of.native(0, text);
    uint32_t size = 0;
    if (!fixed) {
        while (size < HASH_TEXT && text[size]) ++size;
        if (size == HASH_TEXT) return hash;
        ++size;
        memcpy(k->text, text, size);
    }
    k->at = (uintptr_t)text; k->size = size; k->hash = hash;
    return hash;
}
static void hash_on_this_thread(void) { hash_of.thread = thread_pointer(); }
/* Both callers start from 0. */
static uint64_t hash_text(uint64_t start, const char *text) {
    const uintptr_t p = (uintptr_t)text;
    const int fixed = p - hash_of.code < hash_of.size;
    if (thread_pointer() != hash_of.thread || (!fixed && (p & 3u)) || !(enabled & CROWD_ROUTINES)) return hash_of.native(start, text);
    KeptHash *const k = &kept_hash[(p ^ p >> 8) & (HASH_KEPT - 1)];
    if (k->at == p) {
        if (fixed) return k->hash;
        const TextWord *now = (const TextWord *)p, *was = (const TextWord *)k->text;
        uint32_t left = k->size; /* with the zero at the end */
        /* A whole aligned word never reaches into memory that is not there. */
        while (left >= 4u && *now == *was) { ++now; ++was; left -= 4u; }
        if (!left || (left < 4u && !((*now ^ *was) << (32u - 8u * left)))) return k->hash;
    }
    return hash_new(k, text, fixed);
}
__attribute__((noinline)) static int install_hashes(void) {
    static const uint32_t crc[] = { 0xe5d2c000u, 0xe2822001u, 0xe35c0000u, 0x012fff1eu };
    const uintptr_t t = engine->text_base, f = symbol_at("_Z21CRC64_CaseInsensitiveyPKc", 0xc6db14u, crc, 4);
    if (!f || !cache_text) return 0;
    hash_of.native = (uint64_t (*)(uint64_t, const char *))f;
    hash_of.code = t; hash_of.size = engine->text_size;
    const int a = redirect_call(t + 0xc7672cu, f, (void *)hash_text), b = redirect_call(t + 0xc76750u, f, (void *)hash_text);
    return a && b;
}
/* PropertySet::GetKeyInfo and ExistKey: a property is looked for in the set
 * itself, then in its parents, their parents and so on; for a character that is
 * 13 to 20 sets, and each one's tree is walked down before the answer is "not
 * here". Up to a third of a freeze when many models are set up. Sets that are
 * asked often get a filter: two bits for each key they have (a cache line for
 * every set, instead of about five). A key without both bits is not in the set.
 *
 * That can only be wrong if a key is in a set without its bits. Keys come into
 * a set at one place in the engine (CreateKeyInfo), and every new one passes
 * key_added. Keys that go away leave their bits, which costs a walk and nothing
 * else; the same is true for a new set at the address of an old one, as sets
 * start empty. Only the game thread uses the filters; other threads search the
 * same way without them. A key added by another thread takes that set's filter
 * away, after the key is in. */
enum { KEY_ROWS = 512, KEY_WAYS = 2, KEY_BITS = 192, KEY_ASKED = 4, KEY_MOST = 128, KEY_READY = 0x7fffffff };
typedef struct { uintptr_t set; uint32_t asked, bits[KEY_BITS / 32]; } __attribute__((aligned(32))) KeyFilter;
_Static_assert(sizeof(KeyFilter) == 32, "one cache line");
static KeyFilter key_filters[KEY_ROWS][KEY_WAYS] __attribute__((aligned(64)));
static const uint32_t *key_stamp;
static void (*key_load)(uintptr_t);
static void (*key_marked_native)(uintptr_t, int, const void *, uintptr_t);
static void (*key_info_native)(uintptr_t, const uint64_t *, uintptr_t *, uintptr_t *, int);
static int (*key_exists_native)(uintptr_t, const uint64_t *, int);
static inline KeyFilter *key_row(uintptr_t set) { return key_filters[((uint32_t)set * 0x9e3779b1u) >> 23]; }
static inline unsigned key_bit(uint64_t key, unsigned from) { return ((uint32_t)(key >> from) & 0xffffu) * KEY_BITS >> 16; }
static inline void key_enter(KeyFilter *f, uint64_t key) {
    const unsigned a = key_bit(key, 0), b = key_bit(key, 16);
    f->bits[a / 32u] |= 1u << a % 32u; f->bits[b / 32u] |= 1u << b % 32u;
}
/* PropertySet::MarkModified, called by CreateKeyInfo with the key in place. */
static void key_added(uintptr_t set, int what, const void *from, uintptr_t info) {
    const int mine = thread_pointer() == hash_of.thread;
    /* With the one in key_fill: either this sees the filter, or that sees the key. */
    if (!mine) __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (KeyFilter *f = key_row(set), *end = f + KEY_WAYS; f < end; ++f) {
        if (__atomic_load_n(&f->set, __ATOMIC_ACQUIRE) != set) continue;
        if (mine) key_enter(f, FIELD(info, 16, uint64_t));
        else {
            uintptr_t was = set;
            (void)__atomic_compare_exchange_n(&f->set, &was, 0u, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        }
    }
    key_marked_native(set, what, from, info);
}
/* Never writes f->set: another thread may be taking the filter away. */
__attribute__((noinline)) static void key_fill(KeyFilter *f, uintptr_t set) {
    uintptr_t waiting[48];
    unsigned n = 0, keys = 0;
    memset(f->bits, 0, sizeof(f->bits));
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uintptr_t at = FIELD(set, 48, uintptr_t) & ~1u;
    if (at) waiting[n++] = at;
    while (n) {
        at = waiting[--n];
        if (++keys > KEY_MOST || n > 45u) { memset(f->bits, 0xff, sizeof(f->bits)); break; }
        key_enter(f, FIELD(at, 16, uint64_t));
        const uintptr_t left = FIELD(at, 4, uintptr_t), right = FIELD(at, 8, uintptr_t);
        if (left) waiting[n++] = left;
        if (right) waiting[n++] = right;
    }
    f->asked = KEY_READY;
}
typedef struct { uint64_t key; uint32_t mask_a, mask_b; uint8_t word_a, word_b, mine; } KeyAsked; /* worked out once for all the sets */
static inline int key_possible(uintptr_t set, const KeyAsked *q) {
    KeyFilter *f = key_row(set);
    if (f->set != set && (++f)->set != set) {
        /* The one that is not ready yet, else by turns. */
        static unsigned turn;
        f = key_row(set);
        if (f[0].asked == KEY_READY && (f[1].asked != KEY_READY || (++turn & 1u))) ++f;
        f->asked = 1;
        __atomic_store_n(&f->set, set, __ATOMIC_RELEASE);
        return 1;
    }
    if (f->asked != KEY_READY) {
        if (++f->asked < KEY_ASKED) return 1;
        key_fill(f, set);
    }
    return (f->bits[q->word_a] & q->mask_a) && (f->bits[q->word_b] & q->mask_b);
}
static uintptr_t key_search(uintptr_t set, const KeyAsked *q, int parents, uintptr_t *owner) {
    if (!q->mine || key_possible(set, q)) {
        const uint64_t key = q->key;
        uintptr_t at = FIELD(set, 48, uintptr_t) & ~1u;
        while (at) {
            const uint64_t here = FIELD(at, 16, uint64_t);
            if (here == key) { *owner = set; return at; }
            at = here < key ? FIELD(at, 8, uintptr_t) : FIELD(at, 4, uintptr_t);
        }
    }
    if (!parents) return 0;
    for (uintptr_t link = FIELD(set, 28, uintptr_t); link != set + 28u; link = FIELD(link, 0, uintptr_t)) {
        uintptr_t handle = FIELD(link, 8, uintptr_t);
        if (!handle) continue;
        uintptr_t parent = FIELD(handle, 28, uintptr_t);
        /* When it was last used: the cache unloads by that. */
        const uint32_t now = *key_stamp;
        if (FIELD(handle, 40, uint32_t) != now) FIELD(handle, 40, uint32_t) = now;
        if (!parent) {
            if (!FIELD(handle, 16, uint64_t)) continue;
            key_load(handle);
            if (!FIELD(handle, 28, uintptr_t) || !(handle = FIELD(link, 8, uintptr_t))) continue;
            FIELD(handle, 40, uint32_t) = *key_stamp;
            if (!(parent = FIELD(handle, 28, uintptr_t))) continue;
        }
        const uintptr_t info = key_search(parent, q, 1, owner);
        if (info) return info;
    }
    return 0;
}
static uintptr_t key_ask(uintptr_t set, uint64_t key, int parents, uintptr_t *owner) {
    const unsigned a = key_bit(key, 0), b = key_bit(key, 16);
    const KeyAsked q = { key, 1u << a % 32u, 1u << b % 32u, (uint8_t)(a / 32u), (uint8_t)(b / 32u), thread_pointer() == hash_of.thread };
    return key_search(set, &q, parents, owner);
}
static void key_info(uintptr_t set, const uint64_t *key, uintptr_t *info, uintptr_t *owner, int flags) {
    enum { CREATE = 2, PARENTS = 4 };
    if (!set) { *info = *owner = 0; return; } /* as PROPERTYKEY does */
    if ((flags & CREATE) || !(enabled & CROWD_ROUTINES)) { key_info_native(set, key, info, owner, flags); return; }
    uintptr_t from = 0;
    const uintptr_t found = key_ask(set, *key, flags & PARENTS, &from);
    *info = found; *owner = from;
}
static int key_exists(uintptr_t set, const uint64_t *key, int parents) {
    if (!(enabled & CROWD_ROUTINES)) return key_exists_native(set, key, parents);
    uintptr_t from;
    return key_ask(set, *key, parents & 255, &from) != 0;
}
__attribute__((noinline)) static int install_key_filters(void) {
    const uintptr_t t = engine->text_base;
    static const uint32_t exist[] = { 0xe5903030u, 0xe92d41f0u, 0xe3d33001u },
                          mark[] = { 0xe92d4ff0u }, load[] = { 0xe5903024u };
    /* mcsm_animation_property_patch comes first and leads GetKeyInfo through a
     * guard of its own, which goes on at the second instruction. That guard is
     * the original here, so only the first instruction may be replaced. */
    static const uint32_t guard[] = { 0xe3500000u, 0x1a000003u, 0xe3a0c000u, 0xe582c000u, 0xe583c000u, 0xe12fff1eu, 0xe92d4ff0u, 0xe51ff004u };
    /* The places the layout is taken from, and the only insertion. */
    static const struct { uint32_t at, word; } known[] = {
        { 0xa96478u, 0xe594e030u }, { 0xa9648cu, 0xe1ce21d0u }, { 0xa9649cu, 0x859ee008u }, { 0xa964a0u, 0x359ee004u }, { 0xa96458u, 0xe24dd00cu }, { 0xa96598u, 0xe5b4901cu },
        { 0xa965ecu, 0xe5998008u }, { 0xa965fcu, 0xe598301cu }, { 0xa96600u, 0xe79fa00au }, { 0xa9660cu, 0xe5883028u }, { 0xa96614u, 0xe1c801d0u },
        { 0xa96250u, 0xebfffa97u }, { 0xa96300u, 0xe1a03008u } };
    const uintptr_t g = so_symbol(engine, "_ZN11PropertySet10GetKeyInfoERK6SymbolRPNS_7KeyInfoERPS_NS_15GetKeyInfoFlagsE");
    const uintptr_t x = symbol_at("_ZNK11PropertySet8ExistKeyERK6Symbolb", 0xa90d80u, exist, 3);
    const uintptr_t m = symbol_at("_ZN11PropertySet12MarkModifiedEiPKS_PNS_7KeyInfoE", 0xa95ad4u, mark, 1);
    const uintptr_t l = symbol_at("_ZN16HandleObjectInfo14EnsureIsLoadedEv", 0x964aa8u, load, 1);
    if (g - t != 0xa96454u || !x || !m || !l) return 0;
    const uint32_t first = *(const uint32_t *)g;
    if (first >> 24 != 0xeau) return 0;
    const uintptr_t guarded = g + 8u + (uintptr_t)(intptr_t)((int32_t)(first << 8) >> 6);
    if (memcmp((const void *)guarded, guard, sizeof(guard)) || ((const uint32_t *)guarded)[8] != g + 4u) return 0;
    for (unsigned i = 0; i < sizeof(known) / sizeof(*known); ++i) if (*(const uint32_t *)(t + known[i].at) != known[i].word) return 0;
    key_stamp = *(const uint32_t *const *)(t + 0xa96608u + *(const uint32_t *)(t + 0xa96680u));
    key_load = (void (*)(uintptr_t))l;
    key_marked_native = (void (*)(uintptr_t, int, const void *, uintptr_t))m;
    const uintptr_t island = so_alloc_arena(engine, 0, g, 8);
    const intptr_t delta = (intptr_t)island - (intptr_t)g - 8;
    if (!island || (island & 3u) || delta < -33554432 || delta > 33554428) return 0;
    if (!redirect_call(t + 0xa96304u, m, (void *)key_added)) return 0;
    key_exists_native = (int (*)(uintptr_t, const uint64_t *, int))replace_function(x, (void *)key_exists);
    key_info_native = (void (*)(uintptr_t, const uint64_t *, uintptr_t *, uintptr_t *, int))guarded;
    const uint32_t jump[2] = { 0xe51ff004u, (uint32_t)(uintptr_t)key_info }, branch = 0xea000000u | (((uint32_t)delta >> 2) & 0xffffffu);
    write_code(island, jump, 2);
    write_code(g, &branch, 1);
    return key_exists_native != NULL;
}
/* RenderObject_Mesh::UpdateSkeletonAnimation reads the clock before and after
 * every model, a system call each, and adds the difference to a statistic that
 * nothing in the game reads. */
__attribute__((noinline)) static int install_no_clock(void) {
    const uintptr_t t = engine->text_base, clock = t + 0x536c7cu;
    static const uint32_t nothing = 0xe320f000u, leave = 0xea000015u, end[] = { 0xe24bd028u, 0xecbd8b02u, 0xe8bd8ff0u };
#define CLOCK_CALL(at) (0xeb000000u | (((uint32_t)(clock - (at) - 8u) >> 2) & 0xffffffu))
    const uintptr_t first = t + 0xabde28u, second = t + 0xabdf70u;
    if (*(const uint32_t *)first != CLOCK_CALL(first) || *(const uint32_t *)second != CLOCK_CALL(second) ||
        memcmp((const void *)(t + 0xabdfccu), end, sizeof(end))) return 0;
#undef CLOCK_CALL
    write_code(first, &nothing, 1);
    write_code(second, &leave, 1);
    return 1;
}

/* ---- parameter groups ------------------------------------------------------------ */

/* T3EffectParameterGroup::Initialize(memory, header): for every drawn part the
 * engine asks each of 68 parameters whether the group has it. A group has one or
 * a few: look at four at a time. A negative place means "not in it". */
typedef struct { int place[68]; uint32_t base, entries, unused, size; } GroupHeader;
_Static_assert(offsetof(GroupHeader, base) == 272 && offsetof(GroupHeader, entries) == 276 && offsetof(GroupHeader, size) == 284, "engine layout");
typedef struct { uint8_t type, zero; uint16_t place; } GroupEntry;
static void (*group_native)(void *, GroupEntry *, const GroupHeader *);
static void group_initialize(void *group, GroupEntry *entry, const GroupHeader *h) {
    if (!(enabled & CROWD_ROUTINES)) { group_native(group, entry, h); return; }
    GroupEntry *to = entry;
    for (const int *p = h->place, *const end = p + 68; p != end; p += 4) {
        if (__builtin_expect((p[0] & p[1] & p[2] & p[3]) < 0, 1)) continue;
        /* Read again: otherwise the compiler works out all entries before the test. */
        const volatile int *at = p;
        for (unsigned k = 0; k < 4; ++k)
            if (at[k] >= 0) *to++ = (GroupEntry){ (uint8_t)((unsigned)(p - h->place) + k), 0, (uint16_t)((uint32_t)at[k] + h->base) };
    }
    FIELD(group, 0, const GroupEntry *) = entry;
    FIELD(group, 4, uint16_t) = (uint16_t)h->entries;
    FIELD(group, 6, uint16_t) = (uint16_t)h->size;
}
__attribute__((noinline)) static int install_groups(void) {
    static const uint32_t first[] = { 0xe92d40f0u, 0xe3a0c000u, 0xe2425004u, 0xe1a0e00cu };
    const uintptr_t f = symbol_at("_ZN22T3EffectParameterGroup10InitializeEPvRK28T3EffectParameterGroupHeader", 0xb267bcu, first, 4);
    if (f) group_native = (void (*)(void *, GroupEntry *, const GroupHeader *))replace_function(f, (void *)group_initialize);
    return group_native != NULL;
}

/* ---- handles ---------------------------------------------------------------- */

/* HandleObjectInfo::ModifyHandleCount: every copy of a handle counts up and
 * down again. Only a count that falls to one or none has anything to do; that
 * goes on in the engine's code behind its own counting. */
__attribute__((used)) static uintptr_t handle_last;
__attribute__((naked, used)) static void handle_count(void) {
    __asm__ volatile(
        "add r3, r0, #64\n"
        "1: ldrex r2, [r3]\n" "add r2, r2, r1\n" "strex ip, r2, [r3]\n" "cmp ip, #0\n" "bne 1b\n"
        "cmp r2, #1\n" "ble 2f\n" "mov r0, r2\n" "bx lr\n"
        "2: push {r3, r4, r5, lr}\n" "mov r5, r0\n" "sub r4, r2, r1\n"
        "ldr r3, =handle_last\n" "ldr pc, [r3]\n" ".ltorg\n");
}
__attribute__((noinline)) static int install_handle_count(void) {
    static const uint32_t count[] = { 0xe92d4038u, 0xe2803040u, 0xe1a05000u, 0xe1934f9fu, 0xe0842001u, 0xe183cf92u, 0xe35c0000u,
                                      0x1afffffau, 0xe0814004u, 0xe1a01fa1u, 0xe3540001u, 0x13a01000u, 0x02011001u, 0xe3510000u };
    const uintptr_t f = symbol_at("_ZN16HandleObjectInfo17ModifyHandleCountEi", 0x965fa8u, count, 14);
    if (!f) return 0;
    handle_last = f + 0x20u;
    (void)hook_addr(f, (uintptr_t)handle_count);
    kuKernelFlushCaches((void *)f, 8);
    return 1;
}

/* ---- shaders asked for again -------------------------------------------------- */

/* D3DMesh::GetEffect: which shader a part is drawn with. Every question takes
 * the shader cache's lock twice and searches a table, several hundred times a
 * frame, for at most 64 different shaders in a whole recording. An answer is kept for the frame it
 * was given in and used again only while the shader is created and nothing waits
 * for it. The first question of a frame still goes to the engine, which also
 * notes that the shader is in use; one used this frame is never unloaded. */
enum { EFFECTS = 128 };
typedef struct { uintptr_t bucket, program; uint32_t features, frame; } KeptEffect;
static KeptEffect kept_effect[EFFECTS];
static uintptr_t (*variant_native)(void *, uint32_t, const uintptr_t *, const uint32_t *, int);
static uintptr_t effect_variant(void *list, uint32_t frame, const uintptr_t *ref, const uint32_t *features, int blend) {
    if (!(enabled & CROWD_ROUTINES) || thread_pointer() != hash_of.thread) return variant_native(list, frame, ref, features, blend);
    const uintptr_t bucket = *ref;
    const uint32_t wanted = *features;
    KeptEffect *const k = &kept_effect[(bucket >> 4 ^ bucket >> 11 ^ wanted ^ wanted >> 7 ^ wanted >> 14) & (EFFECTS - 1)];
    if (bucket && k->bucket == bucket && k->features == wanted && k->frame == frame) {
        const uintptr_t p = k->program;
        if (FIELD(p, 40, const volatile int) == 6 && (FIELD(p, 60, const volatile uint32_t) & 3u) == 1u && FIELD(p, 44, const volatile uint32_t) == frame) return p;
    }
    const uintptr_t p = variant_native(list, frame, ref, features, blend);
    if (p) { k->bucket = bucket; k->program = p; k->features = wanted; k->frame = frame; }
    return p;
}
static uintptr_t effect_get(void *mesh, uintptr_t set, void *list, uint32_t frame, int pass, const uint32_t *features, int blend) {
    (void)mesh;
    return effect_variant(list, frame, (const uintptr_t *)(set + 60u + ((uint32_t)pass << 2)), features, blend);
}
__attribute__((noinline)) static int install_effects(void) {
    static const uint32_t get[] = { 0xe52de004u, 0xe24dd00cu, 0xe1a00002u, 0xe59dc010u, 0xe59de018u, 0xe081210cu, 0xe1a01003u, 0xe282203cu, 0xe58de000u, 0xe59d3014u },
        variant[] = { 0xe59fc0b4u, 0xe92d41f0u, 0xe1a08001u, 0xe79fc00cu, 0xe1a01002u, 0xe24dd008u };
    const uintptr_t f = so_symbol(engine, "_ZN7D3DMesh9GetEffectERNS_11TriangleSetER21RenderFrameUpdateListj16T3MeshEffectTypeRK6BitSetI15T3EffectFeatureLj18ELj47EE11T3BlendModeb"),
        v = symbol_at("_ZN13T3EffectCache13GetVariantRefER21RenderFrameUpdateListjRK16T3EffectCacheRefRK6BitSetI15T3EffectFeatureLj18ELj47EE11T3BlendMode", 0xb1afccu, variant, 6);
    if (!v || f != engine->text_base + 0xb02600u || memcmp((const void *)f, get, sizeof(get))) return 0;
    variant_native = (uintptr_t (*)(void *, uint32_t, const uintptr_t *, const uint32_t *, int))v;
    (void)hook_addr(f, (uintptr_t)effect_get);
    kuKernelFlushCaches((void *)f, 8);
    /* Particles ask without a mesh. */
    static const uint32_t particles[] = { 0xb41240u, 0xb415d8u, 0xb41678u };
    unsigned done = 0;
    for (unsigned i = 0; i < 3; ++i) done += (unsigned)redirect_call(engine->text_base + particles[i], v, (void *)effect_variant);
    return done == 3;
}

/* ---- marks and light resets ------------------------------------------------ */

/* "Used in this frame", for the 17 buffers of a model and for the textures and
 * buffers of a parameter group: the engine makes a call for each one, empty ones
 * too. The marks of a model's buffers are fetched together before they are read. */
static inline void mark_used(uintptr_t resource, uint32_t frame) {
    uint32_t *note = (uint32_t *)(resource + 12u), seen;
    if (!resource) return;
    seen = __atomic_load_n(note, __ATOMIC_RELAXED);
    while (frame > seen && !__atomic_compare_exchange_n(note, &seen, frame, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}
static void model_used(void *model, uint32_t frame) {
    const uintptr_t *const buffer = &FIELD(model, 88, const uintptr_t);
    if (!(enabled & CROWD_ROUTINES)) { for (unsigned i = 0; i < 17; ++i) used_on_frame((void *)buffer[i], frame); return; }
    if (marks_late) { something_used(frame); return; }
    uintptr_t there[17], *end = there;
    for (unsigned i = 0; i < 17; ++i) { const uintptr_t r = buffer[i]; *end = r; if (r) { fetch(r + 12u); ++end; } }
    while (end != there) mark_used(*--end, frame);
}
typedef struct { uint8_t unknown, kind; uint16_t at; } GroupItem;
static void group_used(void *group, uint32_t frame) {
    if (marks_late && (enabled & CROWD_ROUTINES)) { something_used(frame); return; }
    const uintptr_t values = FIELD(group, 0, uintptr_t);
    const GroupItem *item = (const GroupItem *)values;
    for (unsigned left = FIELD(group, 6, uint16_t); left; --left, ++item) {
        if (item->kind != 1 && item->kind != 3) continue; /* a buffer or a texture */
        const uintptr_t resource = FIELD(values, item->at * 4u, uintptr_t);
        if (enabled & CROWD_ROUTINES) mark_used(resource, frame);
        else used_on_frame((void *)resource, frame);
    }
}

/* A light that moved or changed resets its place in every model of its light
 * group: a chain through all of them, waiting for memory about five times in
 * each. The next model's lines are now fetched while this one is searched. */
static void (*light_place_dirty)(void *, int, void *);
static void place_reset(uintptr_t at, uintptr_t model) {
    /* At least 5.0, and 5.0 for "not a number" like the engine: by the bits, as
     * this file is built with fast maths. */
    const int32_t left = FIELD(at, 4, int32_t);
    if (left < 0x40a00000 || left > 0x7f800000) FIELD(at, 4, int32_t) = 0x40a00000;
    if (FIELD(at, 8, uint8_t)) { FIELD(at, 8, uint8_t) = 0; FIELD(model, 196, uint8_t) = 1; }
}
static void group_dirty(void *group, int kind, void *light) {
    if (kind > 2) { /* as the engine: this layer's shadows, too */
        FIELD(group, 32, uint32_t) |= 1u;
        FIELD(FIELD(group, 16, uintptr_t), 924, uint8_t) = 1;
    }
    uintptr_t model = FIELD(group, 136, uintptr_t);
    if (!light || !(enabled & CROWD_ROUTINES)) {
        for (; model; model = FIELD(model, 8, uintptr_t)) light_place_dirty((void *)model, kind, light);
        return;
    }
    const uintptr_t wanted = (uintptr_t)light;
    for (uintptr_t next; model; model = next) {
        next = FIELD(model, 8, uintptr_t);
        /* Address 0 is only asked for, never read, at the end of the chain. */
        fetch(next + 8u); fetch(next + 44u); fetch(next + 76u); fetch(next + 104u); fetch(next + 196u);
        FIELD(model, 197, uint8_t) = 1;
        uintptr_t at;
        if (FIELD(model, 28, uintptr_t) == wanted) at = model + 28u + 4u;
        else if (FIELD(model, 44, uintptr_t) == wanted) at = model + 44u + 4u;
        else if (FIELD(model, 60, uintptr_t) == wanted) at = model + 60u + 4u;
        else if (FIELD(model, 76, uintptr_t) == wanted) at = model + 76u + 4u;
        else {
            int count = FIELD(model, 96, int);
            if (count > 0) for (at = FIELD(model, 104, uintptr_t); count; --count, at += 12u) if (FIELD(at, 0, uintptr_t) == wanted) goto found;
            count = FIELD(model, 112, int);
            if (count > 0) for (at = FIELD(model, 120, uintptr_t); count; --count, at += 12u) if (FIELD(at, 0, uintptr_t) == wanted) goto found;
            continue;
        }
    found:
        place_reset(at, model);
    }
}
__attribute__((noinline)) static int install_marks(void) {
    static const uint32_t dirty[] = { 0xe3510002u, 0xe92d4070u, 0xe1a05001u, 0xe1a04000u },
        buffers[] = { 0xe92d4038u, 0xe1a04000u, 0xe1a05001u, 0xe5900058u },
        values[] = { 0xe92d40f8u, 0xe1d0e0b6u, 0xe5904000u, 0xe35e0000u };
    const uintptr_t g = symbol_at("_ZN10LightGroup8SetDirtyE14LightDirtyTypeP13LightInstance", 0xb9cf90u, dirty, 4);
    const uintptr_t m = symbol_at("_ZN7D3DMesh14SetUsedOnFrameEj", 0xb00f18u, buffers, 4);
    const uintptr_t p = symbol_at("_ZN22T3EffectParameterGroup14SetUsedOnFrameEj", 0xb26ad4u, values, 4);
    if (!g || !m || !p) return 0;
    light_place_dirty = (void (*)(void *, int, void *))(engine->text_base + 0xaa21a8u);
    (void)hook_addr(g, (uintptr_t)group_dirty); (void)hook_addr(m, (uintptr_t)model_used); (void)hook_addr(p, (uintptr_t)group_used);
    kuKernelFlushCaches((void *)g, 8); kuKernelFlushCaches((void *)m, 8); kuKernelFlushCaches((void *)p, 8);
    return 1;
}

/* ---- waiting for loads -------------------------------------------------------- */

/* AsyncLoadManager::Wait looks about a thousand times without a pause, then
 * sleeps a millisecond between looks, and SoundSystem's BlockingSend the same
 * way. Loads that need the game thread, and every load behind them, stand still
 * during that sleep. A quarter of it finds them sooner; other threads still get
 * the core. Sleep(0) stays the engine's own. */
#define LOAD_PAUSE_US 250
static void (*sleep_native)(int);
static void load_pause(int ms) {
    if (ms == 1 && (enabled & CROWD_ROUTINES)) sceKernelDelayThread(LOAD_PAUSE_US);
    else sleep_native(ms);
}
__attribute__((noinline)) static int install_load_pause(void) {
    static const uint32_t first[] = { 0xe92d4030u, 0xe3044dd3u, 0xe3414062u };
    static const uint32_t site[] = { 0x961f94u, 0x9620a0u, 0x920ea0u, 0x920ee8u };
    const uintptr_t f = symbol_at("_ZN6Thread13PlatformSleepEi", 0x5a0b18u, first, 3);
    if (!f) return 0;
    sleep_native = (void (*)(int))f;
    unsigned done = 0;
    for (unsigned i = 0; i < 4; ++i) done += (unsigned)redirect_call(engine->text_base + site[i], f, (void *)load_pause);
    return done == 4;
}

void mcsm_crowd_perf_patch(so_module *m) {
    if (!m || engine) return;
    engine = m;
    unsigned ok = 0, skip = 0;
#ifdef DEBUG_SOLOADER
    /* Folders named skip_<n>_<parts>; the highest n wins. */
    unsigned newest = 0;
    SceUID dir = sceIoDopen("ux0:data/mcsm/tune");
    if (dir >= 0) {
        SceIoDirent e;
        memset(&e, 0, sizeof(e));
        while (sceIoDread(dir, &e) > 0) {
            unsigned n, parts;
            if (sscanf(e.d_name, "skip_%u_%u", &n, &parts) == 2 && n >= newest) { newest = n; skip = parts; }
            memset(&e, 0, sizeof(e));
        }
        sceIoDclose(dir);
    }
#endif
    if (!(skip & CROWD_TLS) && install_tls()) ok |= CROWD_TLS;
    if (!(skip & CROWD_SLERP) && install_slerp()) ok |= CROWD_SLERP;
    if (!(skip & CROWD_CHORE) && install_chore()) ok |= CROWD_CHORE | (skip & CROWD_HOLD ? 0u : CROWD_HOLD) | (skip & CROWD_ACTIVE ? 0u : CROWD_ACTIVE);
    if (!(skip & CROWD_POSE) && mcsm_cfg()->pose_threads && (ok & CROWD_TLS) && install_pose()) ok |= CROWD_POSE;
    if (!(skip & CROWD_REPEAT) && install_repeat()) ok |= CROWD_REPEAT;
    if (!(skip & CROWD_SKIN) && install_skin()) ok |= CROWD_SKIN;
    if (!(skip & CROWD_SKINFAST) && install_skin_loops()) ok |= CROWD_SKINFAST;
    if (!(skip & CROWD_SPLIT) && (ok & CROWD_SKIN) && install_split()) ok |= CROWD_SPLIT;
    if ((ok & CROWD_SPLIT) && !install_palettes()) _log_print(LT_WARN, "CROWD: bone tables stay on the game thread");
    if (!(skip & CROWD_FOCUS) && install_focus()) ok |= CROWD_FOCUS;
    if (!(skip & CROWD_LOCKS)) ok |= CROWD_LOCKS;
    if (!(skip & CROWD_MESH) && install_mesh()) ok |= CROWD_MESH;
    if (!(skip & CROWD_LOAD) && install_load()) ok |= CROWD_LOAD;
    if (!(skip & CROWD_WARM) && install_warm()) ok |= CROWD_WARM;
    if (ok & CROWD_FOCUS && !(skip & CROWD_SCRIPT)) ok |= CROWD_SCRIPT;
    if (ok & CROWD_FOCUS && !(skip & CROWD_LATER) && install_later()) ok |= CROWD_LATER;
    if (!(skip & CROWD_SMALL) && install_small()) ok |= CROWD_SMALL | (skip & CROWD_FARLINE ? 0u : CROWD_FARLINE);
    if (!(skip & CROWD_SPEC) && install_spec()) ok |= CROWD_SPEC;
    if (!(skip & CROWD_LOCATE) && install_locate()) { ok |= CROWD_LOCATE; if (install_sweep() != 2) _log_print(LT_WARN, "CROWD: refresh rounds stay as they were"); }
    if (!(skip & CROWD_BARRIER) && install_barriers()) ok |= CROWD_BARRIER;
    if (!(skip & CROWD_TRAIL) && install_trail()) ok |= CROWD_TRAIL;
    if (!(skip & CROWD_GCONCE) && install_collect()) ok |= CROWD_GCONCE;
    if (!(skip & CROWD_ROUTINES) && install_routines()) {
        ok |= CROWD_ROUTINES;
        const int order = install_cache_order(), hashes = install_hashes(), clock = install_no_clock(), groups = install_groups(), handles = install_handle_count(), pause = install_load_pause(), effects = install_effects(), marks = install_marks(), keys = install_key_filters();
        if (!order || !hashes || !clock || !groups || !handles || !pause || !effects || !marks || !keys)
            _log_print(LT_WARN, "CROWD: cache order %d, kept hashes %d, no clock %d, groups %d, handles %d, load pause %d, shaders %d, marks %d, key filters %d", order, hashes, clock, groups, handles, pause, effects, marks, keys);
    }
    if (!(skip & CROWD_NAMES) && install_names()) ok |= CROWD_NAMES;
    if (!(skip & CROWD_LIGHTS) && install_lights()) ok |= CROWD_LIGHTS;
    /* The call also serves UNSEEN: put in unless both are skipped. */
    if ((~skip & (CROWD_DETAIL | CROWD_UNSEEN)) && install_detail()) {
        ok |= ~skip & CROWD_DETAIL;
        if (!(skip & CROWD_UNSEEN) && (ok & CROWD_WARM) && (ok & CROWD_SMALL) && install_unseen()) ok |= CROWD_UNSEEN;
    }
    enabled = ok;
    g_mcsm_fast_locks = (enabled & CROWD_LOCKS) != 0;
#ifdef DEBUG_SOLOADER
    SceIoStat cut;
    if (sceIoGetstat("ux0:data/mcsm/tune/cut_1", &cut) >= 0)
        _log_print(LT_INFO, "CROWD: shorter hold at camera cuts=%d", install_cut());
#endif
    if (!install_pages()) _log_print(LT_WARN, "CROWD: every page of the event log is written at each save");
    if (!install_find()) _log_print(LT_WARN, "CROWD: the event log is searched one event at a time");
    const int disk = install_disk_cache();
#ifdef DEBUG_SOLOADER
    install_unload_count();
#endif
    _log_print(LT_INFO, "CROWD: parts installed=0x%X (pose=1 storage=2 slerp=4 chore=8 repeat=16 skin=32 focus=64 locks=128 mesh=256 load=512 warm=1024 script=2048 later=4096 small=8192 hold=16384 skinfast=32768 split=65536 names=131072 lights=262144 detail=524288 unseen=1048576 farline=16777216 spec=33554432 locate=67108864 barrier=134217728 active=268435456 trail=536870912 gconce=1073741824 routines=2147483648) disk cache search=%s",
               ok, disk ? "every 64th frame" : "every frame");
}
