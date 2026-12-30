/*
 * Listener lookup for the engine's property sets.
 *
 * Every property change walks a linked list of all listeners of that set to
 * find the one for the changed key, and once per update the whole list is
 * walked again for the ones marked as changed. With the long lists of the
 * Episode 4 storm scene both walks took about 11 % of the game thread, nearly
 * all of it waiting for memory.
 *
 * Long lists now have an index: an array of the nodes in list order and a hash
 * from key to node, and a bit for each node that was looked up to be marked as
 * changed (the only place that marks). The engine keeps owning the list, its order and every
 * callback. All nodes are created at one place and destroyed at three; the
 * three drop the index of that set. Count, head and tail are compared as well.
 * A new node always goes to the end, so the index only takes in what follows
 * its last node. That lets adding a listener use it too: a scene being set up
 * adds hundreds to one list, and searched the whole list before each.
 * Anything unusual (short list, other thread, no memory) takes the plain walk.
 *
 * Taking an object off a set (RemoveAllCallbacks) asked every listener of the
 * set whose it is. A character that leaves does that once for each texture and
 * part of its models, up to 130 ms in one frame at a scene change. The second
 * such call in a row now notes which nodes belong to which object, and the ones
 * after it go straight there. Adding a listener forgets the notes, so does a
 * node destroyed by anyone else. A listener that was taken off some other way
 * only leaves a note that finds nothing.
 */
#include "property_watch.h"
#include "logger.h"
#include "crowd_perf.h"
#include <kubridge/kubridge.h>
#include <stdlib.h>
#include <string.h>

extern uintptr_t so_alloc_arena(so_module *, uintptr_t, uintptr_t, size_t);

typedef struct Node { struct Node *prev, *next; uint64_t key; uint8_t changed; } Node;
typedef struct { uint32_t words[3]; uint32_t count; Node *head, *tail; } Set;
_Static_assert(__builtin_offsetof(Node, changed) == 16 && __builtin_offsetof(Set, head) == 16, "engine layout");

#define ROWS      128u
#define WAYS      4u
#define MIN_NODES 12u
#define MAX_NODES 4096u
#define SITES     7u
typedef struct {
    const Set *set;             /* NULL: nothing valid here */
    Node *head, *tail, **nodes; /* nodes[cap], then the bits and the hash */
    uint32_t *marked;
    uint16_t *hash;             /* position + 1 */
    uint32_t count, cap, mask, last;
    const Set *asked;           /* seen once since the last change */
    uint32_t used;
} Slot;
static Slot slots[ROWS][WAYS];
static uint32_t frame_now;
static uint32_t game_thread;
uintptr_t watch_found, watch_missing, watch_add_found, watch_add_missing, watch_next_found, watch_next_none;
static void (*node_create)(Node *), (*node_destroy)(Node *);
#ifdef DEBUG_SOLOADER
static uint32_t n_find, n_indexed, n_build, n_drop, n_walked, n_longest;
#define COUNT(x, n) ((x) += (n))
#else
#define COUNT(x, n) ((void)0)
#endif

/* A listener function and the engine's ring of them in a node. */
typedef struct Func { void **vt; struct Func *next; } Func;
#define RING(node)  ((Func **)((char *)(node) + 20))
#define OWNERS      4u
#define MAX_NOTES   16384u
typedef struct { void *object; uint16_t node, next; } Note; /* both + 1 */
typedef struct {
    const Set *set, *asked;     /* asked: one plain walk since the last change */
    Node *head, *tail, **nodes; /* NULL once destroyed here */
    Note *notes;
    uint16_t *first;
    uint32_t count, room, notes_room, first_bits, used;
} Owner;
static Owner owners[OWNERS];
static uint32_t owner_clock;
static int (*ring_remove)(Func **, void *);
static void (*pool_free)(void *, void *);
static void **pool_at;

static inline uint32_t this_thread(void) {
    uint32_t t;
    __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(t));
    return t;
}
static inline Slot *row_of(const Set *s) {
    return slots[((uint32_t)(uintptr_t)s * 0x9e3779b1u) >> 25];
}
static void drop(const Set *s) {
    Slot *x = row_of(s);
    for (unsigned i = 0; i < WAYS; ++i, ++x) {
        const Set *was = s;
        if (__atomic_compare_exchange_n(&x->set, &was, NULL, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) COUNT(n_drop, 1);
    }
}
static void forget_owners(const Set *s) {
    for (Owner *o = owners; o < owners + OWNERS; ++o) {
        if (__atomic_load_n(&o->set, __ATOMIC_RELAXED) == s) __atomic_store_n(&o->set, NULL, __ATOMIC_RELEASE);
        if (__atomic_load_n(&o->asked, __ATOMIC_RELAXED) == s) __atomic_store_n(&o->asked, NULL, __ATOMIC_RELEASE);
    }
}
static inline int valid(const Slot *x, const Set *s) {
    return __atomic_load_n(&x->set, __ATOMIC_ACQUIRE) == s && x->count == s->count && x->head == s->head && x->tail == s->tail;
}
/* Position a node takes in the hash; equal keys share the first one's. */
static inline void enter(Slot *x, Node *a, uint32_t n) {
    uint32_t h = (uint32_t)a->key & x->mask;
    /* Equal keys: the first one in the list is the engine's answer. */
    while (x->hash[h] && x->nodes[x->hash[h] - 1u]->key != a->key) h = (h + 1u) & x->mask;
    if (a->changed) x->marked[n / 32u] |= 1u << n % 32u;
    x->nodes[n] = a;
    if (!x->hash[h]) x->hash[h] = (uint16_t)(n + 1u);
}
/* Nodes were only added since: take them in. */
static int extend(Slot *x, const Set *s) {
    if (x->head != s->head || s->count <= x->count || s->count > x->cap || s->count > MAX_NODES) return 0;
    uint32_t n = x->count;
    Node *last = x->tail;
    for (Node *a = last->next; a; last = a, a = a->next) {
        if (n == s->count) { x->set = NULL; return 0; }
        enter(x, a, n++);
    }
    if (n != s->count || last != s->tail) { x->set = NULL; return 0; }
    x->count = n; x->tail = last;
    return 1;
}
static Slot *indexed(const Set *s) {
    Slot *x = row_of(s);
    for (unsigned i = 0; i < WAYS; ++i, ++x)
        if (valid(x, s) || (__atomic_load_n(&x->set, __ATOMIC_ACQUIRE) == s && extend(x, s))) { x->used = frame_now; return x; }
    return NULL;
}
/* This set's own place, or the one nobody asked for the longest. */
static Slot *place_for(const Set *s) {
    Slot *x = row_of(s), *oldest = x;
    for (unsigned i = 0; i < WAYS; ++i, ++x) {
        if (x->set == s || x->asked == s) return x;
        if (frame_now - x->used > frame_now - oldest->used) oldest = x;
    }
    return oldest;
}
static int build(Slot *x, const Set *s) {
    const uint32_t count = s->count;
    x->set = NULL;
    if (count > x->cap) {
        uint32_t cap = 64u;
        while (cap < count) cap *= 2u;
        void *p = malloc(cap * sizeof(Node *) + cap / 8u + cap * 2u * sizeof(uint16_t));
        if (!p) return 0;
        free(x->nodes);
        x->nodes = p; x->cap = cap; x->mask = cap * 2u - 1u;
        x->marked = (uint32_t *)(x->nodes + cap);
        x->hash = (uint16_t *)(x->marked + cap / 32u);
    }
    memset(x->marked, 0, x->cap / 8u + (x->mask + 1u) * sizeof(uint16_t));
    uint32_t n = 0;
    for (Node *a = s->head; a; a = a->next) {
        if (n == count) return 0;
        enter(x, a, n++);
    }
    if (n != count) return 0;
    x->count = count; x->head = s->head; x->tail = s->tail; x->last = 0;
    __atomic_store_n(&x->set, s, __ATOMIC_RELEASE);
    COUNT(n_build, 1);
#ifdef DEBUG_SOLOADER
    if (n > n_longest) n_longest = n;
#endif
    return 1;
}

__attribute__((used)) static Node *watch_find(const Set *s, const uint64_t *key_at) {
    const uint64_t key = *key_at;
    if (s->count >= MIN_NODES && this_thread() != game_thread) drop(s);
    else if (s->count >= MIN_NODES && s->count <= MAX_NODES) {
        COUNT(n_find, 1);
        Slot *x = indexed(s);
        if (!x) {
            /* A list that changes all the time is not worth an index. */
            Slot *p = place_for(s);
            if (p->asked == s && build(p, s)) { x = p; p->asked = NULL; }
            else p->asked = s;
            p->used = frame_now;
        }
        if (x) {
            COUNT(n_indexed, 1);
            for (uint32_t h = (uint32_t)key & x->mask; x->hash[h]; h = (h + 1u) & x->mask)
                if (x->nodes[x->hash[h] - 1u]->key == key) {
                    const uint32_t i = x->hash[h] - 1u;
                    x->marked[i / 32u] |= 1u << i % 32u;
                    return x->nodes[i];
                }
            return NULL;
        }
        COUNT(n_walked, s->count);
    }
    for (Node *a = s->head; a; a = a->next) if (a->key == key) return a;
    return NULL;
}
/* The next changed node after this one. */
__attribute__((used)) static Node *watch_next(const Set *s, Node *a) {
    if (s->count >= MIN_NODES && this_thread() == game_thread) {
        Slot *x = indexed(s);
        if (x) {
            uint32_t i = 0;
            if (a != x->head) {
                i = x->last;
                if (i < x->count && x->nodes[i] != a) ++i; /* the engine itself went on to the next */
                if (i >= x->count || x->nodes[i] != a)
                    for (i = 0; i < x->count && x->nodes[i] != a; ++i) {}
            }
            if (i < x->count) {
                uint32_t w = ++i / 32u, bits = i < x->count ? x->marked[w] & (~0u << i % 32u) : 0;
                for (const uint32_t words = (x->count + 31u) / 32u; w < words; bits = ++w < words ? x->marked[w] : 0)
                    for (; bits; bits &= bits - 1u) {
                        i = w * 32u + (uint32_t)__builtin_ctz(bits);
                        if (x->nodes[i]->changed) { x->last = i; return x->nodes[i]; }
                        x->marked[w] &= ~(1u << i % 32u);
                    }
                return NULL;
            }
        }
        COUNT(n_walked, s->count);
    }
    for (a = a->next; a; a = a->next) if (a->changed) return a;
    return NULL;
}
/* The new node is linked after this returns; the next lookup takes it in. */
static void create_node(Node *a, const Set *s) { if (this_thread() != game_thread) drop(s); node_create(a); }
static void destroy_node(Node *a, const Set *s) { drop(s); forget_owners(s); node_destroy(a); }
__attribute__((used)) static Node *watch_add(const Set *s, const uint64_t *key_at) {
    forget_owners(s);
    return watch_find(s, key_at);
}

static inline void *object_of(Func *f) { return ((void *(*)(Func *))f->vt[3])(f); }
/* Takes the object's listeners off this node; an empty node goes too. */
static int take_off(Set *s, Node *a, void *object, int *gone) {
    if (ring_remove(RING(a), object) <= 0) return 0;
    if (*RING(a)) return 1;
    if (a->prev) a->prev->next = a->next; else s->head = a->next;
    if (a->next) a->next->prev = a->prev; else s->tail = a->prev;
    a->prev = a->next = NULL;
    --s->count;
    drop(s);
    node_destroy(a);
    pool_free(*pool_at, a);
    *gone = 1;
    return 1;
}
static int walk_off(Set *s, void *object) {
    int found = 0, gone = 0;
    for (Node *a = s->head, *next; a; a = next) {
        next = a->next;
        if (next) __builtin_prefetch(next);
        Func *last = *RING(a), *f = last;
        if (!last) continue;
        do f = f->next; while (object_of(f) != object && f != last);
        if (object_of(f) == object) found |= take_off(s, a, object, &gone);
    }
    if (gone) forget_owners(s);
    return found;
}
static inline uint32_t note_row(const Owner *o, const void *object) {
    return ((uint32_t)(uintptr_t)object * 0x9e3779b1u) >> (32u - o->first_bits);
}
static int note_owners(Owner *o, const Set *s) {
    uint32_t notes = 0, nodes = 0;
    o->set = NULL;
    if (s->count > MAX_NODES) return 0;
    if (s->count > o->room) {
        Node **p = realloc(o->nodes, s->count * sizeof(Node *));
        if (!p) return 0;
        o->nodes = p; o->room = s->count;
    }
    for (Node *a = s->head; a; a = a->next) {
        if (nodes == s->count) return 0;
        o->nodes[nodes++] = a;
        Func *last = *RING(a), *f = last;
        const uint32_t from = notes;
        if (last) do {
            f = f->next;
            void *object = object_of(f);
            /* Twice in one node: a second note would only find nothing. */
            if (notes > from && o->notes[notes - 1u].object == object) continue;
            if (notes == o->notes_room) {
                const uint32_t room = notes ? notes * 2u : 256u;
                Note *p = room <= MAX_NOTES ? realloc(o->notes, room * sizeof(Note)) : NULL;
                if (!p) return 0;
                o->notes = p; o->notes_room = room;
            }
            o->notes[notes++] = (Note){ object, (uint16_t)nodes, 0 };
        } while (f != last);
    }
    if (nodes != s->count) return 0;
    uint32_t bits = 6u;
    while ((1u << bits) < notes) ++bits;
    if (bits > o->first_bits) {
        uint16_t *p = realloc(o->first, sizeof(uint16_t) << bits);
        if (!p) return 0;
        o->first = p; o->first_bits = bits;
    }
    memset(o->first, 0, sizeof(uint16_t) << o->first_bits);
    /* From the end, so that each object's nodes come in list order. */
    for (uint32_t i = notes; i-- > 0;) {
        uint16_t *row = &o->first[note_row(o, o->notes[i].object)];
        o->notes[i].next = *row; *row = (uint16_t)(i + 1u);
    }
    o->count = s->count; o->head = s->head; o->tail = s->tail;
    __atomic_store_n(&o->set, s, __ATOMIC_RELEASE);
    return 1;
}
/* RemoveAllCallbacks(set, object). */
static int remove_all(Set *s, void *object) {
    static int busy;
    if (s->count < MIN_NODES || busy || !object || !mcsm_load_trims() || this_thread() != game_thread) return walk_off(s, object);
    Owner *o = NULL, *oldest = owners;
    for (Owner *x = owners; x < owners + OWNERS; ++x) {
        if (x->set == s || x->asked == s) { o = x; break; }
        if (owner_clock - x->used > owner_clock - oldest->used) oldest = x;
    }
    if (!o) {
        const int found = walk_off(s, object);
        oldest->set = NULL; oldest->asked = s; oldest->used = ++owner_clock;
        return found;
    }
    o->used = ++owner_clock;
    if (o->set != s || o->count != s->count || o->head != s->head || o->tail != s->tail) {
        o->asked = NULL;
        if (!note_owners(o, s)) return walk_off(s, object);
    }
    int found = 0;
    busy = 1;
    for (uint32_t i = o->first[note_row(o, object)]; i; i = o->notes[i - 1u].next) {
        const Note *n = &o->notes[i - 1u];
        Node *a = n->object == object ? o->nodes[n->node - 1u] : NULL;
        if (!a) continue;
        int gone = 0;
        found |= take_off(s, a, object, &gone);
        /* Taking a listener off changed the set some other way. */
        if (o->set != s) { found |= walk_off(s, object); break; }
        if (gone) { o->nodes[n->node - 1u] = NULL; o->count = s->count; o->head = s->head; o->tail = s->tail; }
    }
    busy = 0;
    return found;
}

/* AddCallbackBase(set r0, key r1, function r2): everything up to its search. */
__attribute__((naked, used)) static void add_entry(void) {
    __asm__ volatile(
        "mov r6, r1\n" "mov r7, r2\n" "bl watch_add\n"
        "mov r4, r0\n" "cmp r0, #0\n" "beq 1f\n"
        "ldr r1, =watch_add_found\n" "ldr pc, [r1]\n"
        "1:\n" "ldr r1, =watch_add_missing\n" "ldr pc, [r1]\n");
}
/* Both replace part of a loop: r4-r11 belong to the engine, lr is saved. */
__attribute__((naked, used)) static void find_entry(void) {
    __asm__ volatile(
        "mov r0, r4\n" "add r1, r6, #16\n" "bl watch_find\n"
        "mov ip, r0\n" "cmp r0, #0\n" "beq 1f\n"
        "ldr r1, =watch_found\n" "ldr pc, [r1]\n"
        "1:\n" "ldr r1, =watch_missing\n" "ldr pc, [r1]\n");
}
__attribute__((naked, used)) static void next_entry(void) {
    __asm__ volatile(
        "mov r0, r6\n" "mov r1, r4\n" "bl watch_next\n"
        "mov r4, r0\n" "cmp r0, #0\n" "beq 1f\n"
        "ldr r1, =watch_next_found\n" "ldr pc, [r1]\n"
        "1:\n" "ldr r1, =watch_next_none\n" "ldr pc, [r1]\n");
}

void mcsm_property_watch_frame(void) {
    game_thread = this_thread();
    ++frame_now;
#ifdef DEBUG_SOLOADER
    static uint32_t frames;
    if (++frames < 300u) return;
    l_info("PROPWATCH: per frame x10: lookups=%u indexed=%u built=%u dropped=%u walked=%u longest=%u",
           n_find * 10u / frames, n_indexed * 10u / frames, n_build * 10u / frames, n_drop * 10u / frames,
           n_walked * 10u / frames, n_longest);
    frames = n_find = n_indexed = n_build = n_drop = n_walked = n_longest = 0;
#endif
}

static void put(uintptr_t at, const uint32_t *code, unsigned bytes) {
    kuKernelCpuUnrestrictedMemcpy((void *)at, code, bytes);
    kuKernelFlushCaches((void *)at, bytes);
}
void mcsm_property_watch_patch(so_module *m) {
    static int installed;
    if (!m || installed) return;
    const uintptr_t t = m->text_base;
    /* Place, original instruction, replacement kind. */
    static const struct { uint32_t at, was, set; } site[SITES] = {
        { 0xa95b54u, 0xe594c010u, 0 }, /* MarkModified: ldr ip, [r4, #16] */
        { 0xa959e8u, 0xe5944004u, 0 }, /* ProcessModifications: ldr r4, [r4, #4] */
        { 0xa911c0u, 0xebfffc3fu, 5 }, /* AddCallbackBase: new node, set in r5 */
        { 0xa91054u, 0xebfffca6u, 8 }, /* RemoveAllCallbacks: set in r8 */
        { 0xa913e4u, 0xebfffbc2u, 10 },/* RemoveCallbackBase: set in r10 */
        { 0xa94e20u, 0xebffed33u, 5 }, /* ClearKeys: set in r5 */
        { 0xa91158u, 0xe5904010u, 0 }, /* AddCallbackBase: ldr r4, [r0, #16] */
    };
    static const uint32_t near_by[][2] = {
        { 0xa90fa4u, 0xe92d43f8u }, { 0xa90fa8u, 0xe5904010u }, { 0xa90fd0u, 0xeb0768afu },
        { 0xa91058u, 0xe59f0058u }, { 0xa91060u, 0xe79f0000u }, { 0xa91064u, 0xeb079d39u }, { 0xa910b8u, 0x005970d0u },
        { 0xc6b2dcu, 0xe593300cu }, { 0xc6b2f0u, 0xe1540005u },
        { 0xa95b60u, 0xe1c601d0u }, { 0xa95b94u, 0xe3a0a000u }, { 0xa95c3cu, 0xe5948008u },
        { 0xa959f4u, 0xe5d43010u }, { 0xa95a24u, 0xe5965008u }, { 0xa902c4u, 0xe92d4038u },
        { 0xa902f4u, 0xe92d4038u }, { 0xa91008u, 0xe5982014u }, { 0xa91398u, 0xe59a2014u },
        { 0xa94e00u, 0xe5853010u }, { 0xa911f4u, 0xe5854014u },
        { 0xa91154u, 0xe1a05000u }, { 0xa9115cu, 0xe1a06001u }, { 0xa91160u, 0xe1a07002u },
        { 0xa911a0u, 0xe59f8080u }, { 0xa91204u, 0xe2840014u },
    };
    int ok = 1;
    for (unsigned i = 0; i < SITES; ++i) ok &= *(const uint32_t *)(t + site[i].at) == site[i].was;
    for (unsigned i = 0; i < sizeof(near_by) / sizeof(*near_by); ++i) ok &= *(const uint32_t *)(t + near_by[i][0]) == near_by[i][1];
    uintptr_t island[SITES] = {0};
    uint32_t jump[SITES];
    const uintptr_t target[SITES] = { (uintptr_t)find_entry, (uintptr_t)next_entry, (uintptr_t)create_node,
                                  (uintptr_t)destroy_node, (uintptr_t)destroy_node, (uintptr_t)destroy_node,
                                  (uintptr_t)add_entry };
    for (unsigned i = 0; ok && i < SITES; ++i) {
        const uintptr_t at = t + site[i].at;
        island[i] = so_alloc_arena(m, 0, at, 12);
        const intptr_t d = (intptr_t)island[i] - (intptr_t)at - 8;
        if (!island[i] || (island[i] & 3u) || d < -33554432 || d > 33554428) { ok = 0; break; }
        jump[i] = (site[i].set ? 0xeb000000u : 0xea000000u) | (((uint32_t)d >> 2) & 0xffffffu);
        const uint32_t code[3] = { site[i].set ? 0xe1a01000u | site[i].set : 0xe1a00000u, 0xe51ff004u, (uint32_t)target[i] };
        put(island[i], code, sizeof(code));
    }
    if (!ok) { _log_print(LT_WARN, "PROPWATCH: engine code not as expected; original walk kept"); return; }
    node_create = (void (*)(Node *))(t + 0xa902c4u);
    node_destroy = (void (*)(Node *))(t + 0xa902f4u);
    ring_remove = (int (*)(Func **, void *))(t + 0xc6b294u);
    pool_free = (void (*)(void *, void *))(t + 0xc78550u);
    pool_at = (void **)(t + 0xa91068u + 0x5970d0u);
    watch_found = t + 0xa95c3cu; watch_missing = t + 0xa95b94u;
    watch_add_found = t + 0xa91204u; watch_add_missing = t + 0xa911a0u;
    watch_next_found = t + 0xa959f4u; watch_next_none = t + 0xa95a24u;
    /* The places that change a list first, then those that use the index. */
    for (unsigned i = SITES; i-- > 0;) put(t + site[i].at, &jump[i], 4);
    const uint32_t all[2] = { 0xe51ff004u, (uint32_t)(uintptr_t)remove_all };
    put(t + 0xa90fa4u, all, sizeof(all));
    installed = 1;
    _log_print(LT_INFO, "PROPWATCH: indexed listener lookup active");
}
