/* The script engine's garbage collector goes through every script object: one
 * small object after the other, spread over 5 MB, and it waits for the memory
 * at each. Here the objects it will look at next are fetched ahead.
 *
 *   mark:  compiled functions and plain tables, nearly all there is to go
 *          through, are done here, in the engine's order and with the same
 *          marks and counts; strings directly, anything else by the engine.
 *   sweep: strings hang in a table of short lists, so the lists further on are
 *          known. All other objects are one long list, where only the object
 *          before names the next. That list hardly changes between two
 *          collections: new objects come in at its front. So the order found
 *          last time is written down, and says what comes next this time.
 *          A wrong entry costs a useless fetch, nothing else. */
#include <kubridge.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <psp2/io/stat.h>
#include "script_gc.h"
#include "logger.h"

extern uintptr_t so_alloc_arena(so_module *, uintptr_t, uintptr_t, size_t);
#define AT(p, off, type) (*(type *)((uintptr_t)(p) + (off)))
#define FETCH(p) __builtin_prefetch((const void *)(p))
#define PART 16u       /* objects the sweep does in one go */
#define AHEAD 24u      /* how far in front of it the fetching is */
#define NEAR 6         /* the same inside of an object */
#define KNOWN 65536u   /* objects whose order is written down */

static void (*mark_native)(uint8_t *g);
static uintptr_t *(*sweep_native)(void *state, uintptr_t *list, unsigned count);

static void (*mark_one)(uint8_t *g, uint8_t *o);
#define WHITE 3u
#define BLACK 4u

/* One thing that is referred to. Strings, most of all there is, are done here; the rest by the engine. */
static inline unsigned mark_object(uint8_t *g, uint8_t *o) {
    const unsigned marks = o[5];
    if (!(marks & WHITE)) return 0;
    if ((o[4] & ~16u) != 4u) { mark_one(g, o); return 0; }
    o[5] = (uint8_t)((marks & ~WHITE) | BLACK);
    return AT(o, 12, unsigned) + 17u;
}
/* The entries of an array, `words` apart: a value with its type, or (typed = 0) an address that can be 0.
 * What the entry some steps on refers to is fetched, and the array itself further ahead. */
static inline __attribute__((always_inline)) unsigned mark_row(uint8_t *g, const uint32_t *at, int n, unsigned words, int typed) {
    unsigned size = 0;
#define IS(row) (typed ? ((row)[1] & 64u) != 0 : (row)[0] != 0)
#define GET(row) do { if (!typed || ((row)[1] & 64u)) FETCH((row)[0]); } while (0)
#define DO(row) do { if (IS(row)) size += mark_object(g, (uint8_t *)(uintptr_t)(row)[0]); } while (0)
    for (int i = 0; i < n && i < NEAR; ++i) GET(at + (unsigned)i * words);
    for (; n >= NEAR + 4; n -= 4, at += 4u * words) {
        const uint32_t *const then = at + NEAR * words;
        FETCH(then + 24);
        if (words > 2u) FETCH(then + 32);
        GET(then); DO(at);
        GET(then + words); DO(at + words);
        GET(then + 2u * words); DO(at + 2u * words);
        GET(then + 3u * words); DO(at + 3u * words);
    }
    for (int i = NEAR; i < n; ++i) GET(at + (unsigned)i * words);
    for (; n > 0; --n, at += words) DO(at);
#undef IS
#undef GET
#undef DO
    return size;
}
/* A function as compiled: name of its source, constants, names of outer variables, functions inside, names of variables. */
static void mark_function(uint8_t *g, uint8_t *o) {
    AT(g, 72, uint32_t) = AT(o, 72, uint32_t);
    const uint8_t *const kept = AT(o, 32, const uint8_t *);
    if (kept && (kept[5] & WHITE)) AT(o, 32, uint32_t) = 0;
    uint8_t *const source = AT(o, 36, uint8_t *);
    const int constants = AT(o, 44, int), outer = AT(o, 40, int), inside = AT(o, 56, int), names = AT(o, 60, int);
    FETCH(AT(o, 28, uintptr_t)); FETCH(AT(o, 24, uintptr_t)); FETCH(AT(o, 16, uintptr_t));
    unsigned size = source ? mark_object(g, source) : 0;
    size += mark_row(g, AT(o, 8, const uint32_t *), constants, 2, 1);
    size += mark_row(g, AT(o, 28, const uint32_t *), outer, 2, 0);
    size += mark_row(g, AT(o, 16, const uint32_t *), inside, 1, 0);
    size += mark_row(g, AT(o, 24, const uint32_t *), names, 3, 0);
    AT(g, 16, uint32_t) += size + 4u * ((unsigned)(AT(o, 48, int) + AT(o, 52, int) + 20 + 2 * (constants + outer) + inside + 3 * names));
}
/* A table that has no table of its own to say how it is to be treated. */
static void mark_table(uint8_t *g, uint8_t *o) {
    AT(g, 72, uint32_t) = AT(o, 24, uint32_t);
    const int count = AT(o, 28, int);
    const unsigned nodes = 1u << o[7];
    uint32_t *at = AT(o, 16, uint32_t *);
    FETCH(at);
    unsigned size = mark_row(g, AT(o, 12, const uint32_t *), count, 2, 1);
    for (unsigned n = nodes; n; --n, at += 5) { /* value, type, key, type of the key, next */
        if (n > 4u) {
            const uint32_t *const then = at + 20;
            FETCH(then + 24);
            if (then[3] & 64u) FETCH(then[2]);
            if (then[1] & 64u) FETCH(then[0]);
        }
        if (!at[1]) { /* nothing there any more: the key only keeps its place */
            if ((at[3] & 64u) && (((const uint8_t *)(uintptr_t)at[2])[5] & WHITE)) at[3] = 11u;
            continue;
        }
        if (at[3] & 64u) size += mark_object(g, (uint8_t *)(uintptr_t)at[2]);
        if (at[1] & 64u) size += mark_object(g, (uint8_t *)(uintptr_t)at[0]);
    }
    AT(g, 16, uint32_t) += size + (unsigned)(count + 4) * 8u + 20u * nodes;
}
static void mark(uint8_t *g) {
    uint8_t *const o = AT(g, 72, uint8_t *);
    if (o[4] == 9) { o[5] |= BLACK; mark_function(g, o); }
    else if (o[4] == 5 && !AT(o, 8, uint32_t)) { o[5] |= BLACK; mark_table(g, o); }
    else { mark_native(g); return; }
    /* The one after it: what tells where its arrays are, then their first lines. */
    const uint8_t *const next = AT(g, 72, const uint8_t *);
    if (!next) return;
    FETCH(next + 32); FETCH(next + 64);
    if (next[4] == 9 || next[4] == 5) {
        const uintptr_t first = AT(next, next[4] == 9 ? 8 : 12, uintptr_t);
        FETCH(first); FETCH(first + 32u);
    }
}

/* The long list as the last complete sweep left it, and as this one leaves it. */
static uint32_t order_room[2][KNOWN];
static unsigned order_side, order_count, order_now, order_at;
static int order_whole;
static const void *order_of;
static uintptr_t *order_stop; /* where this sweep goes on */

/* What the engine does with a list: a living object gets the marks of the next round. One that is
 * dead, or a thread, is left to the engine, one at a time. Returns where to go on, NULL at the end. */
static inline __attribute__((always_inline)) uintptr_t *walk(void *state, const uint8_t *g, uintptr_t *list, unsigned count, uint32_t *note) {
    const unsigned white = g[48], other = white ^ WHITE;
    uint8_t *o = (uint8_t *)*list;
    for (; o && count; --count) {
        const unsigned marks = o[5];
        if (((marks ^ WHITE) & other) && o[4] != 8) {
            o[5] = (uint8_t)((marks & 0xb8u) | (white & WHITE));
            list = (uintptr_t *)o;
            if (note && order_now < KNOWN) note[order_now++] = (uint32_t)(uintptr_t)o;
        } else {
            uintptr_t *const before = list, *const stop = sweep_native(state, list, 1);
            const uintptr_t *const kept = stop ? stop : (const uintptr_t *)*before;
            if (note && kept && kept != before && order_now < KNOWN) note[order_now++] = (uint32_t)(uintptr_t)kept;
            if (!stop) return NULL;
            list = stop;
        }
        o = (uint8_t *)*list;
    }
    return o ? list : NULL;
}
static __attribute__((noinline)) uintptr_t *sweep_long(void *state, uint8_t *g, uintptr_t *list, unsigned count) {
    if (list == (uintptr_t *)(g + 56)) {
        if (order_of != g) { order_of = g; order_count = 0; }
        else if (order_whole) { order_side ^= 1u; order_count = order_now; }
        order_whole = 0; order_now = order_at = 0;
    } else if (list != order_stop || order_of != g) return sweep_native(state, list, count);
    const uint32_t *const order = order_room[order_side];
    uint32_t *const now = order_room[order_side ^ 1u];
    while (count) {
        const unsigned part = count < PART ? count : PART;
        const uint32_t first = *list;
        unsigned at = order_at, last = at + 2u * PART;
        if (last > order_count) last = order_count;
        while (at < last && order[at] != first) ++at;
        if (at < last) {
            order_at = at;
            /* The first time all of the way, then only what is new. */
            for (unsigned i = at + 1u, end = at + AHEAD + PART; i < end && i < order_count; ++i) FETCH(order[i]);
        }
        list = walk(state, g, list, part, now);
        if (!list) { order_whole = 1; break; }
        count -= part;
    }
    order_stop = list;
    return list;
}

static uintptr_t *sweep(void *state, uintptr_t *list, unsigned count) {
    uint8_t *const g = AT(state, 12, uint8_t *);
    const uintptr_t place = (uintptr_t)list - AT(g, 24, uintptr_t);
    if (g[50] == 2) return sweep_native(state, list, count); /* the other kind of collector */
    if (place >= AT(g, 32, unsigned) * 4u) return sweep_long(state, g, list, count);
    if (place + 64u < AT(g, 32, unsigned) * 4u) {
        FETCH(list + 24);
        FETCH(list[12]);
    }
    return *list ? walk(state, g, list, count, NULL) : NULL;
}

static uint32_t mark_of(uintptr_t at, unsigned bytes) {
    uint32_t h = 2166136261u;
    for (unsigned i = 0; i < bytes; ++i) h = (h ^ ((const uint8_t *)at)[i]) * 16777619u;
    return h;
}

static uintptr_t behind(so_module *m, uintptr_t at) {
    /* The first two instructions of both (push; mov) can run anywhere. */
    const uintptr_t original = so_alloc_arena(m, 0, at, 16);
    if (!original || (original & 3u)) return 0;
    const uint32_t code[4] = { ((const uint32_t *)at)[0], ((const uint32_t *)at)[1], 0xe51ff004u, (uint32_t)(at + 8u) };
    kuKernelCpuUnrestrictedMemcpy((void *)original, code, sizeof(code)); kuKernelFlushCaches((void *)original, sizeof(code));
    return original;
}
void mcsm_script_gc_patch(so_module *m) {
    if (!m || mark_native) return;
#ifdef DEBUG_SOLOADER
    SceIoStat st;
    if (sceIoGetstat("ux0:data/mcsm/tune/gcahead_0", &st) >= 0) { _log_print(LT_INFO, "SCRIPTGC: as in the engine (tune/gcahead_0)"); return; }
#endif
    const uintptr_t one_at = m->text_base + 0xd17ebcu, sweep_at = m->text_base + 0xd1806cu, mark_at = m->text_base + 0xd188b4u;
    if (!so_text_range_valid(m, one_at, 0x1370u) || mark_of(one_at, 0x490u) != 0x605b78d9u || mark_of(mark_at, 0x978u) != 0x2ae30899u) {
        _log_print(LT_WARN, "SCRIPTGC: another engine; nothing changed");
        return;
    }
    const uintptr_t a = behind(m, mark_at), b = behind(m, sweep_at);
    if (!a || !b) return;
    mark_one = (void (*)(uint8_t *, uint8_t *))one_at;
    mark_native = (void (*)(uint8_t *))a;
    sweep_native = (uintptr_t *(*)(void *, uintptr_t *, unsigned))b;
    (void)hook_addr(mark_at, (uintptr_t)mark);
    (void)hook_addr(sweep_at, (uintptr_t)sweep);
    kuKernelFlushCaches((void *)mark_at, 8); kuKernelFlushCaches((void *)sweep_at, 8);
    _log_print(LT_INFO, "SCRIPTGC: next objects are fetched ahead");
}
