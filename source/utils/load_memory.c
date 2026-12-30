/* Remembers what a scene load reads, and reads it ahead the next time.
 *
 * A load asks for one to two thousand small pieces scattered over an 800 MB
 * pack. The card needs about 4 ms to start any read, so "Continue Episode 1"
 * spent 6 of its 13 seconds on 18 MB that joined reads deliver in 2.5. The
 * engine's sixteen loader threads race, so the order changes every time, but
 * about nine tenths of the pieces are the same. This file keeps the pieces of
 * each load. Once a load looks like a known one, a thread fetches the rest of
 * its pieces in joined reads, roughly in the order they were needed before.
 *
 * The memory only decides WHAT is read early. The bytes always come from the
 * pack itself, at the place the game asked for, so a wrong or damaged memory can
 * cost time but can never change data. */
#include "utils/load_memory.h"
#include "utils/logger.h"
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

extern ssize_t mcsm_data_pread_physical(unsigned pack, void *buffer, size_t count, off_t offset);

#define STORE_PATH   "ux0:data/mcsm/load_memory.bin"
#define MAGIC        0x334d4c4du /* MLM3 */
#define LOG_MAX      49152u
#define HASH_SIZE    8192u
#define RUN_MAX      4096u
#define LOADS_MAX    128u
#define PART_BYTES   (256u * 1024u)
#define PARTS        64u              /* 16 MB, borrowed only while a load runs */
#define JOIN_GAP     (32u * 1024u)
#define RUN_CHECK_US 2000000u
#define RUN_QUIET    (512u * 1024u)   /* less than this per check: the load is over */
#define RUN_MIN      (3u * 1024u * 1024u) /* smaller runs are streaming during play: not worth a write */
#define TRUST        6u               /* parts fetched before the first one proves useful */
#define SURE         96u              /* votes needed to call it a known load */
#define MAX_PACKS    255u
#define HEAD         (3u + MAX_PACKS)

/* One piece, or with pack 0 the end of a load. */
typedef struct { uint32_t offset; uint32_t size_pack; } Piece;
#define PACK(p) ((p).size_pack >> 24)
#define SIZE(p) ((p).size_pack & 0xffffffu)

enum { WAITING, READING, READY, DONE };
/* Neighbouring pieces of the current load, fetched by one read. */
typedef struct { unsigned pack, offset, size, first, state, users, slot, used; int left; } Join;
typedef struct { uint32_t offset, size, pack; unsigned short join, order; unsigned char taken; } Want;

static SceKernelLwMutexWork lock;
static SceUID wake = -1;
static int running;
static unsigned sizes[MAX_PACKS], pack_count;

static Piece *known;                  /* finished loads, oldest first */
static unsigned known_count;
static unsigned short *same;          /* previous piece with the same hash, +1 */
static unsigned char *load_of;
static unsigned short heads[HASH_SIZE];
static unsigned load_start[LOADS_MAX + 1], load_count;

static Piece *run;                    /* the load going on now */
static unsigned run_count, run_reads, run_bytes, run_expected;

static unsigned votes[LOADS_MAX];
static int following = -1, target = -1;
static Want *wants;                   /* pieces of the followed load by position */
static Join *joins;
static unsigned want_count, join_count;
static unsigned char *memory;
static SceUID memory_block = -1;
static unsigned slots;
static int slot_owner[PARTS];
static unsigned served, served_bytes, fetched, fetched_bytes;
#ifdef DEBUG_SOLOADER
static unsigned waited_us, fetch_us;
#endif
static unsigned tried, useful;        /* parts of the followed load: fetched, and then wanted */

static void enter(void) { sceKernelLockLwMutex(&lock, 1, NULL); }
static void leave(void) { sceKernelUnlockLwMutex(&lock, 1); }

static unsigned hash(unsigned pack, unsigned offset) {
    return ((offset ^ pack * 0x9e3779b1u) * 0x7feb352du) >> 19;
}
static int holds(Piece p, unsigned pack, unsigned offset, unsigned count) {
    return PACK(p) == pack && offset >= p.offset && offset - p.offset < SIZE(p) &&
           count <= SIZE(p) - (offset - p.offset);
}
static void index_all(void) {
    memset(heads, 0, sizeof(heads));
    load_count = 0; load_start[0] = 0;
    for (unsigned i = 0; i < known_count; ++i) {
        same[i] = 0;
        load_of[i] = (unsigned char)load_count;
        if (PACK(known[i])) {
            const unsigned h = hash(PACK(known[i]), known[i].offset);
            same[i] = heads[h]; heads[h] = (unsigned short)(i + 1u);
        } else load_start[++load_count] = i + 1u;
    }
}
static int piece_valid(Piece p) {
    const unsigned pack = PACK(p), size = SIZE(p);
    return !pack ? !p.size_pack && !p.offset
                 : pack < pack_count && size && p.offset < sizes[pack] && size <= sizes[pack] - p.offset;
}

/* ---- which load is this? -------------------------------------------------- */

static void vote(unsigned pack, unsigned offset) {
    for (unsigned i = 0; i < load_count; ++i) votes[i] -= votes[i] / 16u;
    unsigned char seen[LOADS_MAX] = {0};
    for (unsigned i = heads[hash(pack, offset)], n = 0; i && n < 128; i = same[i - 1], ++n) {
        const unsigned load = load_of[i - 1];
        if (known[i - 1].offset != offset || PACK(known[i - 1]) != pack || seen[load]) continue;
        seen[load] = 1; votes[load] += 16u;
    }
    /* The newest of equals: it saw the mods and settings of today. */
    int best = following;
    for (unsigned i = 0; i < load_count; ++i)
        if (votes[i] >= SURE && (best < 0 || ((int)i != best && votes[i] > votes[best] + 64u) ||
                                 (following < 0 && votes[i] >= votes[best]))) best = (int)i;
    target = best;
}
/* Continuous small reads, such as an audio bank, are kept as one piece. */
static void remember(unsigned pack, unsigned offset, unsigned count) {
    if (run_count) {
        Piece *p = &run[run_count - 1];
        if (PACK(*p) == pack && offset == p->offset + SIZE(*p) && SIZE(*p) + count <= 65536u) { p->size_pack += count; return; }
        for (unsigned n = 1; n <= 32 && n <= run_count; ++n)
            if (holds(run[run_count - n], pack, offset, count)) return;
    }
    if (run_count < RUN_MAX) run[run_count++] = (Piece){ offset, pack << 24 | count };
}

/* ---- the pieces of the followed load -------------------------------------- */

static int by_place(const void *a, const void *b) {
    const Want *x = a, *y = b;
    if (x->pack != y->pack) return x->pack < y->pack ? -1 : 1;
    if (x->offset != y->offset) return x->offset < y->offset ? -1 : 1;
    return 0;
}
static int by_first(const void *a, const void *b) {
    return (int)((const Join *)a)->first - (int)((const Join *)b)->first;
}
/* The game has this range now; fetching it would be a waste. */
static int take(unsigned pack, unsigned offset, unsigned count) {
    unsigned low = 0, high = want_count;
    while (low < high) {
        const unsigned m = (low + high) / 2u;
        if (wants[m].pack < pack || (wants[m].pack == pack && wants[m].offset <= offset)) low = m + 1u; else high = m;
    }
    int hit = 0;
    /* Pieces that start a little earlier may still contain this range. */
    for (unsigned i = low > 8u ? low - 8u : 0; i < want_count; ++i) {
        Want *w = &wants[i];
        if (w->pack > pack || (w->pack == pack && w->offset >= offset + count)) break;
        if (w->pack != pack || offset >= w->offset + w->size) continue;
        hit = 1;
        if (!w->taken && w->offset + w->size <= offset + count) { w->taken = 1; --joins[w->join].left; }
    }
    return hit;
}
static void let_go(void) {
    /* Reader thread only, after the game stopped asking for these parts. */
    enter();
    const unsigned old = join_count;
    for (unsigned i = 0; i < old; ++i) if (joins[i].state == READY) joins[i].state = DONE;
    following = -1; want_count = 0;
    leave();
    for (unsigned i = 0; i < old; ++i)
        while (__atomic_load_n(&joins[i].users, __ATOMIC_ACQUIRE)) sceKernelDelayThread(200);
    join_count = 0;
}
static void follow(int load) {
    let_go();
    if (memory_block < 0) {
        for (slots = PARTS; slots >= 16u; slots /= 2u) {
            memory_block = sceKernelAllocMemBlock("mcsm_loads", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, slots * PART_BYTES, NULL);
            if (memory_block >= 0) break;
        }
        if (memory_block < 0) return;
        if (sceKernelGetMemBlockBase(memory_block, (void **)&memory) < 0) {
            sceKernelFreeMemBlock(memory_block); memory_block = -1;
            return;
        }
    }
    for (unsigned i = 0; i < slots; ++i) slot_owner[i] = -1;
    unsigned n = 0, j = 0;
    for (unsigned i = load_start[load]; PACK(known[i]); ++i)
        if (SIZE(known[i]) <= PART_BYTES && n < RUN_MAX) {
            wants[n] = (Want){ known[i].offset, SIZE(known[i]), PACK(known[i]), 0, (unsigned short)n, 0 };
            ++n;
        }
    qsort(wants, n, sizeof(*wants), by_place);
    for (unsigned i = 0; i < n; ++i) {
        Join *last = j ? &joins[j - 1] : NULL;
        const unsigned end = wants[i].offset + wants[i].size;
        if (last && last->pack == wants[i].pack && wants[i].offset <= last->offset + last->size + JOIN_GAP &&
            end - last->offset <= PART_BYTES) {
            if (end > last->offset + last->size) last->size = end - last->offset;
            if (wants[i].order < last->first) last->first = wants[i].order;
        } else joins[j++] = (Join){ .pack = wants[i].pack, .offset = wants[i].offset, .size = wants[i].size, .first = wants[i].order };
    }
    qsort(joins, j, sizeof(*joins), by_first);
    /* Every piece lies whole in at least one join; give it to the first. */
    for (unsigned i = 0; i < n; ++i)
        for (unsigned k = 0; k < j; ++k)
            if (joins[k].pack == wants[i].pack && wants[i].offset >= joins[k].offset &&
                wants[i].offset + wants[i].size <= joins[k].offset + joins[k].size) {
                wants[i].join = (unsigned short)k; ++joins[k].left; break;
            }
    enter();
    want_count = n; join_count = j; tried = useful = 0;
    for (unsigned i = 0; i < run_count; ++i) take(PACK(run[i]), run[i].offset, SIZE(run[i]));
    following = load;
#ifdef DEBUG_SOLOADER
    const unsigned at_read = run_reads, left = want_count;
#endif
    leave();
#ifdef DEBUG_SOLOADER
    l_info("LOADS: following load %d (%u pieces in %u parts, %u slots) after %u reads", load, left, j, slots, at_read);
#endif
}
static Join *next_join(void) {
    /* A burst of streaming during play can look like a known load for a moment.
     * Reading megabytes for it would hold up the pieces the game does want, so
     * every part that proves useful pays for two more. */
    if (following < 0 || tried >= TRUST + 2u * useful) return NULL;
    Join *next = NULL;
    for (unsigned i = 0; i < join_count && !next; ++i)
        if (joins[i].state == WAITING && joins[i].left > 0) next = &joins[i];
    if (!next) return NULL;
    for (unsigned s = 0; s < slots; ++s) {
        Join *old = slot_owner[s] < 0 ? NULL : &joins[slot_owner[s]];
        if (old && (old->left > 0 || old->users || old->state == READING)) continue;
        if (old) old->state = DONE;
        slot_owner[s] = (int)(next - joins);
        next->slot = s; next->state = READING; ++tried;
        return next;
    }
    return NULL;
}

int mcsm_load_memory_read(unsigned pack, void *buffer, unsigned count, unsigned offset) {
    if (!__atomic_load_n(&running, __ATOMIC_ACQUIRE) || !count || count > 0xffffffu || pack >= pack_count) return 0;
    enter();
    remember(pack, offset, count);
    ++run_reads; run_bytes += count;
    vote(pack, offset);
    Join *found = NULL;
    if (following >= 0) {
        run_expected += (unsigned)take(pack, offset, count);
        for (unsigned i = 0; i < slots; ++i) {
            if (slot_owner[i] < 0) continue;
            Join *j = &joins[slot_owner[i]];
            if ((j->state == READING || j->state == READY) && j->pack == pack && offset >= j->offset &&
                offset - j->offset < j->size && count <= j->size - (offset - j->offset)) {
                found = j; ++j->users;
                if (!j->used) { j->used = 1; ++useful; }
                break;
            }
        }
    }
    const int more = target != following || following >= 0;
    leave();
    if (more) sceKernelSignalSema(wake, 1);
    if (!found) return 0;
    /* Already on its way: that read ends sooner than a new one would. */
#ifdef DEBUG_SOLOADER
    const uint64_t since = sceKernelGetProcessTimeWide();
#endif
    while (__atomic_load_n(&found->state, __ATOMIC_ACQUIRE) == READING) sceKernelDelayThread(250);
#ifdef DEBUG_SOLOADER
    __atomic_fetch_add(&waited_us, (unsigned)(sceKernelGetProcessTimeWide() - since), __ATOMIC_RELAXED);
#endif
    /* DONE is only set on a failed read or when the load is let go, and the
     * part keeps its bytes until the last user has left. */
    const int ready = __atomic_load_n(&found->state, __ATOMIC_ACQUIRE) == READY;
    if (ready) memcpy(buffer, memory + found->slot * PART_BYTES + (offset - found->offset), count);
    enter();
    if (ready) { ++served; served_bytes += count; }
    __atomic_sub_fetch(&found->users, 1, __ATOMIC_RELEASE);
    leave();
    return ready;
}

/* ---- keeping finished loads ----------------------------------------------- */

/* The file gets its full size once and is then written in place. Emptying it
 * first would make the card look for free space again, which can stop every
 * other read for seconds. A half-finished write only leaves useless hints. */
static int store_exists;
static int store_rewrite(void) {
    const SceUID fd = sceIoOpen(STORE_PATH, SCE_O_WRONLY | SCE_O_CREAT, 0666);
    if (fd < 0) return 0;
    uint32_t head[HEAD] = { MAGIC, pack_count, known_count };
    for (unsigned i = 0; i < pack_count; ++i) head[3 + i] = sizes[i];
    const unsigned bytes = (store_exists ? known_count : LOG_MAX) * sizeof(*known);
    const int ok = sceIoWrite(fd, head, sizeof(head)) == (int)sizeof(head) && sceIoWrite(fd, known, bytes) == (int)bytes;
    store_exists = ok;
    sceIoClose(fd);
    return ok;
}
/* The packs are known by number, and the numbers change when an episode is added or
 * the memory comes from another console. A pack is recognised by its size; pieces of
 * packs that are not here, or of two with the same size, are left out. */
static void pack_map(const uint32_t *head, unsigned char *map) {
    const unsigned count = head[1];
    memset(map, 0, MAX_PACKS + 1u);
    for (unsigned i = 1; i < count; ++i) {
        unsigned found = 0, twins = 0;
        for (unsigned k = 1; k < pack_count; ++k) if (head[3 + i] && sizes[k] == head[3 + i]) { found = k; ++twins; }
        for (unsigned k = 1; k < count; ++k) if (k != i && head[3 + k] == head[3 + i]) ++twins;
        if (i < pack_count && sizes[i] == head[3 + i]) map[i] = (unsigned char)i;
        else if (twins == 1) map[i] = (unsigned char)found;
    }
}
static unsigned store_read(const char *path) {
    const SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return 0;
    uint32_t head[HEAD];
    known_count = 0;
    if (sceIoRead(fd, head, sizeof(head)) == (int)sizeof(head) && head[0] == MAGIC && head[1] && head[1] <= MAX_PACKS && head[2] <= LOG_MAX) {
        unsigned char map[MAX_PACKS + 1u];
        pack_map(head, map);
        const int got = sceIoRead(fd, known, LOG_MAX * sizeof(*known));
        unsigned n = got > 0 ? (unsigned)got / sizeof(*known) : 0, kept = 0, start = 0, from = 0, ends = 0;
        store_exists = n == LOG_MAX;
        if (n > head[2]) n = head[2];
        /* Only whole loads: an interrupted write ends in the middle of one. */
        for (unsigned i = 0; i < n && ends < LOADS_MAX; ++i) {
            const Piece p = known[i];
            if (PACK(p)) {
                const Piece q = { p.offset, (uint32_t)map[PACK(p)] << 24 | SIZE(p) };
                if (PACK(p) >= head[1] || !SIZE(p)) break;
                if (PACK(q)) { if (!piece_valid(q)) break; known[kept++] = q; }
            } else {
                if (!piece_valid(p)) break;
                /* Less than half of a load is no picture of it. */
                if (kept > start && (kept - start) * 2u >= i - from) { known[kept++] = p; ++ends; } else kept = start;
                start = kept; from = i + 1u;
            }
        }
        known_count = start;
    }
    sceIoClose(fd);
    return known_count;
}
static void store_load(void) {
    (void)store_read(STORE_PATH);
}
static void forget(unsigned load) {
    const unsigned from = load_start[load], to = load_start[load + 1];
    memmove(known + from, known + to, (known_count - to) * sizeof(*known));
    known_count -= to - from;
    index_all();
}
/* The game has been quiet: file the finished load, unless it went as expected. */
static void run_finish(void) {
    const int old = following;
    let_go();
    if (memory_block >= 0) { sceKernelFreeMemBlock(memory_block); memory_block = -1; memory = NULL; }
    int added = 0;
    enter();
    const unsigned count = run_count, reads = run_reads, expected = run_expected, total = run_bytes;
    if (total >= RUN_MIN && count < RUN_MAX && expected * 10u < reads * 9u) {
        /* The same load with other pieces replaces its older self. A small load
         * that only shares pieces with a big one must not push that one out. */
        if (old >= 0 && expected * 10u >= reads * 6u &&
            count * 10u >= (load_start[old + 1] - load_start[old]) * 6u) forget((unsigned)old);
        while (load_count && (known_count + count + 1u > LOG_MAX || load_count >= LOADS_MAX)) forget(0);
        memcpy(known + known_count, run, count * sizeof(*run));
        known_count += count;
        known[known_count++] = (Piece){ 0, 0 };
        index_all();
        added = 1;
    }
    run_count = run_reads = run_bytes = run_expected = 0;
    memset(votes, 0, sizeof(votes));
    target = -1;
    const unsigned s = served, sb = served_bytes, f = fetched, fb = fetched_bytes, loads = load_count;
    served = served_bytes = fetched = fetched_bytes = 0;
    leave();
    if (total < RUN_MIN) return;
    const uint64_t before = sceKernelGetProcessTimeWide();
    const int saved = added ? store_rewrite() : 1;
    const unsigned took = (unsigned)((sceKernelGetProcessTimeWide() - before) / 1000u);
    l_info("LOADS: %u reads, %u pieces, %u KB, %u expected (load %d of %u); %u served early (%u KB) from %u joined reads (%u KB)%s (%u ms)",
           reads, count, total / 1024u, expected, old, loads, s, sb / 1024u, f, fb / 1024u,
           added ? saved ? "; remembered" : "; could not be saved" : "", took);
#ifdef DEBUG_SOLOADER
    l_info("LOADS: joined reads took %u ms; the game waited %u ms for parts on their way", fetch_us / 1000u, __atomic_exchange_n(&waited_us, 0u, __ATOMIC_RELAXED) / 1000u);
    fetch_us = 0;
#endif
}

static int reader(SceSize size, void *arg) {
    (void)size; (void)arg;
    uint64_t checked = sceKernelGetProcessTimeWide();
    unsigned before = 0;
    for (;;) {
        SceUInt timeout = 250000;
        sceKernelWaitSema(wake, 1, &timeout);
        enter();
        const int change = target != following ? target : -1;
        leave();
        if (change >= 0) follow(change);
        for (;;) {
            enter();
            Join *j = next_join();
            leave();
            if (!j) break;
#ifdef DEBUG_SOLOADER
            const uint64_t since = sceKernelGetProcessTimeWide();
#endif
            const ssize_t got = mcsm_data_pread_physical(j->pack, memory + j->slot * PART_BYTES, j->size, j->offset);
#ifdef DEBUG_SOLOADER
            fetch_us += (unsigned)(sceKernelGetProcessTimeWide() - since);
#endif
            enter();
            ++fetched; if (got > 0) fetched_bytes += (unsigned)got;
            __atomic_store_n(&j->state, got == (ssize_t)j->size ? READY : DONE, __ATOMIC_RELEASE);
            const int changed = target != following;
            leave();
            if (changed) break;
        }
        const uint64_t now = sceKernelGetProcessTimeWide();
        if (now - checked < RUN_CHECK_US) continue;
        checked = now;
        enter();
        const unsigned bytes = run_bytes;
        leave();
        if (bytes && bytes - before < RUN_QUIET) { run_finish(); before = 0; }
        else before = bytes;
    }
    return 0;
}

void mcsm_load_memory_start(const unsigned *pack_sizes, unsigned count) {
    if (running || !pack_sizes || count < 2) return;
    pack_count = count < MAX_PACKS ? count : MAX_PACKS;
    memcpy(sizes, pack_sizes, pack_count * sizeof(*sizes));
    known = calloc(LOG_MAX, sizeof(*known));
    same = malloc(LOG_MAX * sizeof(*same));
    load_of = malloc(LOG_MAX);
    run = malloc(RUN_MAX * sizeof(*run));
    wants = malloc(RUN_MAX * sizeof(*wants));
    joins = malloc(RUN_MAX * sizeof(*joins));
    SceUID thread = -1;
    if (known && same && load_of && run && wants && joins && sceKernelCreateLwMutex(&lock, "mcsm_loads", 0, 0, NULL) >= 0) {
        wake = sceKernelCreateSema("mcsm_loads", 0, 0, 1, NULL);
        if (wake >= 0) thread = sceKernelCreateThread("mcsm_loads", reader, 0x10000100, 0x4000, 0, 0, NULL);
    }
    if (thread < 0) {
        free(known); free(same); free(load_of); free(run); free(wants); free(joins);
        l_warn("LOADS: no memory for reading ahead; loads stay as they were");
        return;
    }
    store_load();
    index_all();
    l_info("LOADS: %u loads, %u pieces known", load_count, known_count);
    __atomic_store_n(&running, 1, __ATOMIC_RELEASE);
    sceKernelStartThread(thread, 0, NULL);
}
