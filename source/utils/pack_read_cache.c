#include "pack_read_cache.h"
#include "logger.h"
#include "load_memory.h"
#include "kept_reads.h"
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <psp2/kernel/threadmgr.h>

/* The physical owner can reopen an interrupted mounted file without exposing
 * recycled descriptors to concurrent cache readers. */
extern ssize_t mcsm_data_pread_physical(unsigned pack,void *buffer,size_t count,off_t offset);

/* r191 gameplay reads typically request 6-16 KiB. The header cache only covered
 * <=1 KiB, so every sequential audio/archive block still reached the card.
 * The first miss reads exactly the demand. Only a continuation of an observed
 * stream reads ahead, at most 64 KiB. Sixteen independent windows use 1 MiB of
 * CPU memory; no per-read allocation or file-cursor mutation. r231 removes the
 * speculative worker: in the latest session 169 of 431 completed prefetched
 * windows were not consumed by the final log sample. They still contend on the same card/descriptor as
 * required audio and scene reads. Retain observed sequential demand read-ahead.
 * A competing reader skips a locked window and can always use native pread.
 * All metadata AND bytes are accessed under the same try-lock. */
#define STREAM_WINDOWS 16u
#define STREAM_BYTES 65536u
#define STREAM_MAX_DEMAND STREAM_BYTES
typedef struct {
    atomic_uint locked;
    atomic_uint hint;
    unsigned pack, offset, size, demand_end, used;
    unsigned char bytes[STREAM_BYTES] __attribute__((aligned(16)));
} StreamWindow;
static StreamWindow windows[STREAM_WINDOWS];
/* Bounded routing hints, not a second copy of window metadata. Collisions and
 * stale routes always validate identity/range under the original try-lock. */
static atomic_uint routed_windows[256];
static atomic_uint clock_stamp;
static atomic_uint hits, fills, ahead, bypass, read_calls, read_bytes, hit_bytes;
static atomic_uint overlap_reads, overlap_bytes, header_gap_reads;
/* ★ READ AMPLIFICATION, which no counter here could express before.
 * The 2026-11-01 device log read 156 MB off the card (native_bytes) while
 * serving 25 MB of cache hits, and 4586 fills earned only 1.8 hits each at
 * about 3 KB per hit -- so most of every 64 KiB window looked wasted. But
 * `looked` was as far as it went: a fill also satisfies the read that
 * triggered it, and nothing recorded how many bytes callers actually asked
 * for. request_bytes is that denominator, so native_bytes / request_bytes
 * reads straight off the next log. One add per call, beside a memcpy or a
 * card syscall. If the ratio is near 1 the read-ahead is earning its keep
 * and STREAM_BYTES should stay; if it is 4 we are reading the card four
 * times over and the window is too big for this access pattern. */
static atomic_uint request_calls, request_bytes;
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "stream cache must not block");
_Static_assert((STREAM_WINDOWS & (STREAM_WINDOWS - 1u)) == 0, "window mask");

static int try_lock(StreamWindow *w) {
    unsigned free = 0;
    return atomic_compare_exchange_strong_explicit(&w->locked, &free, 1,
               memory_order_acquire, memory_order_relaxed);
}
static void unlock(StreamWindow *w) {
    atomic_store_explicit(&w->locked, 0, memory_order_release);
}
/* Negative-only hint: a <=64 KiB window spans at most two 64 KiB regions.
 * Readers may miss a concurrently replaced window, but always validate the
 * real identity/range while locked before copying bytes. No unlocked metadata. */
static int may_contain(const StreamWindow *w, unsigned pack, unsigned at) {
    unsigned hint = atomic_load_explicit(&w->hint, memory_order_relaxed);
    return (hint >> 16) == pack && (unsigned)((at >> 16) - (hint & 0xffffu)) <= 1u;
}
static void count_event(atomic_uint *counter, unsigned amount) {
#ifdef DEBUG_SOLOADER
    if (mcsm_logging_enabled()) atomic_fetch_add_explicit(counter, amount, memory_order_relaxed);
#else
    (void)counter; (void)amount;
#endif
}
static ssize_t card_at(unsigned pack, void *buffer, size_t count, off_t offset) {
    ssize_t got = mcsm_data_pread_physical(pack, buffer, count, offset);
    count_event(&read_calls, 1);
    if (got > 0) count_event(&read_bytes, (unsigned)got);
    return got;
}
static ssize_t read_at(unsigned pack, void *buffer, size_t count, off_t offset) {
    if (mcsm_load_memory_read(pack, buffer, (unsigned)count, (unsigned)offset)) return (ssize_t)count;
    return card_at(pack, buffer, count, offset);
}
static int contains(const StreamWindow *w, unsigned pack, unsigned at, unsigned count) {
    return w->size && w->pack == pack && at >= w->offset &&
           at - w->offset <= w->size && count <= w->size - (at - w->offset);
}
static unsigned route_slot(unsigned pack,unsigned region) {
    return ((pack*0x9e3779b1u)^region)&255u;
}
static void route_publish(StreamWindow *w) {
    if(!w->size)return;
    unsigned id=(unsigned)(w-windows)+1u;
    atomic_store_explicit(&routed_windows[route_slot(w->pack,w->offset>>16)],id,memory_order_relaxed);
    atomic_store_explicit(&routed_windows[route_slot(w->pack,(w->offset+w->size-1u)>>16)],id,memory_order_relaxed);
}
static StreamWindow *route_find(unsigned pack,unsigned at,unsigned count) {
    unsigned id=atomic_load_explicit(&routed_windows[route_slot(pack,at>>16)],memory_order_relaxed);
    if(!id || id>STREAM_WINDOWS)return NULL;
    StreamWindow *w=&windows[id-1u];
    if(!try_lock(w))return NULL;
    if(contains(w,pack,at,count))return w;
    unlock(w);return NULL;
}
/* Chunk headers may be served by the independent small-read cache. A bounded
 * forward gap still belongs to an observed stream; arbitrary seeks do not. */
static int continues(const StreamWindow *w, unsigned pack, unsigned at) {
    return w->size && w->pack == pack && at >= w->demand_end &&
           at - w->demand_end <= 64u;
}
static unsigned prefix_size(const StreamWindow *w, unsigned pack, unsigned at) {
    if (!w->size || w->pack != pack || at < w->offset || at - w->offset >= w->size) return 0;
    return w->size - (at - w->offset);
}
static ssize_t hit(StreamWindow *w, void *buffer, unsigned at, unsigned count) {
    memcpy(buffer, w->bytes + at - w->offset, count);
    w->demand_end = at + count;
    w->used = atomic_load_explicit(&clock_stamp,memory_order_relaxed);
    route_publish(w);
    unlock(w);
    count_event(&hits, 1);
    count_event(&hit_bytes, count);
    return (ssize_t)count;
}

/* Preserve the log format so old/new sessions can be compared. */
void mcsm_pack_read_async_snapshot(unsigned values[4]) {
    for (unsigned i = 0; i < 4; ++i) values[i] = 0;
}

/* Header-page misses can reuse payload read-ahead before issuing another card
 * read. Do not move the payload continuation marker for these tiny reads. */
int mcsm_pack_read_try_cached(unsigned pack, void *buffer, unsigned count, unsigned at) {
    if (!buffer || !count) return 0;
    StreamWindow *routed=route_find(pack,at,count);
    if(routed) {
        memcpy(buffer,routed->bytes+at-routed->offset,count);
        routed->used=atomic_load_explicit(&clock_stamp,memory_order_relaxed);
        route_publish(routed);unlock(routed);
        count_event(&hits,1);count_event(&hit_bytes,count);return 1;
    }
    unsigned stamp = atomic_load_explicit(&clock_stamp, memory_order_relaxed);
    for (unsigned n = 0; n < STREAM_WINDOWS; ++n) {
        StreamWindow *w = &windows[(stamp + n) & (STREAM_WINDOWS - 1u)];
        if (!may_contain(w, pack, at)) continue;
        if (!try_lock(w)) continue;
        if (contains(w, pack, at, count)) {
            memcpy(buffer, w->bytes + at - w->offset, count);
            w->used = atomic_load_explicit(&clock_stamp,memory_order_relaxed);
            route_publish(w);
            unlock(w);
            count_event(&hits, 1);
            count_event(&hit_bytes, count);
            return 1;
        }
        unlock(w);
    }
    return 0;
}

ssize_t mcsm_pack_read_cached(int fd, unsigned pack, uint32_t file_size,
                            void *buffer, size_t count, off_t offset) {
    (void)fd; /* physical descriptor lifetime belongs to game_data.c */
    /* Also defend the API boundary: the existing VFD caller already clamps to
     * both the virtual archive and physical container. Never cache mutable IO. */
    if (offset < 0) { errno = EINVAL; return -1; }
    if (!count || (uint64_t)offset >= file_size) return 0;
    if (!buffer) { errno = EFAULT; return -1; }
    if (count > file_size - (uint64_t)offset) count = file_size - (uint64_t)offset;
    count_event(&request_calls, 1);
    count_event(&request_bytes, (unsigned)count);
    if (count > STREAM_MAX_DEMAND || count <= 1024) {
        /* The load memory hears of every read, or it would fetch this one for nobody. */
        if (count > 1024 && (mcsm_load_memory_read(pack, buffer, (unsigned)count, (unsigned)offset) ||
                             mcsm_kept_read(pack, buffer, (unsigned)count, (unsigned)offset))) return (ssize_t)count;
        count_event(&bypass, 1);
        if (count <= 1024) return read_at(pack, buffer, count, offset);
        const ssize_t got = card_at(pack, buffer, count, offset);
        if (got == (ssize_t)count) mcsm_kept_add(pack, buffer, (unsigned)count, (unsigned)offset);
        return got;
    }
    const unsigned at = (unsigned)offset;
    const unsigned stamp = atomic_fetch_add_explicit(&clock_stamp, 1, memory_order_relaxed) + 1u;
    StreamWindow *routed=route_find(pack,at,(unsigned)count);
    if(routed)return hit(routed,buffer,at,(unsigned)count);
    /* A hit should not claim and release fifteen unrelated windows. The miss
     * path below still performs its original locked continuation/LRU selection. */
    for (unsigned n = 0; n < STREAM_WINDOWS; ++n) {
        StreamWindow *w = &windows[(stamp + n) & (STREAM_WINDOWS - 1u)];
        if (!may_contain(w, pack, at) || !try_lock(w)) continue;
        if (contains(w, pack, at, (unsigned)count)) return hit(w, buffer, at, (unsigned)count);
        unlock(w);
    }
    int candidate = -1, continuation = -1, overlap = -1;
    unsigned best_prefix = 0;
    unsigned oldest_age = 0;
    for (unsigned n = 0; n < STREAM_WINDOWS; ++n) {
        unsigned i = (stamp + n) & (STREAM_WINDOWS - 1u);
        StreamWindow *w = &windows[i];
        if (!try_lock(w)) continue;
        if (contains(w, pack, at, (unsigned)count)) return hit(w, buffer, at, (unsigned)count);
        if (continues(w, pack, at)) continuation = (int)i;
        unsigned prefix = prefix_size(w, pack, at);
        if (prefix > best_prefix) { best_prefix = prefix; overlap = (int)i; }
        unsigned age = w->size ? atomic_load_explicit(&clock_stamp,memory_order_relaxed) - w->used : ~0u;
        if (candidate < 0 || age > oldest_age) { candidate = (int)i; oldest_age = age; }
        unlock(w);
    }
    if (continuation >= 0) candidate = continuation;
    if (overlap >= 0) candidate = overlap;
    if (candidate >= 0) {
        StreamWindow *w = &windows[candidate];
        if (try_lock(w)) {
            /* Recheck after reacquiring: another reader may have replaced it. */
            if (contains(w, pack, at, (unsigned)count)) return hit(w, buffer, at, (unsigned)count);
            const int sequential = continues(w, pack, at);
            unsigned prefix = prefix_size(w, pack, at); /* strictly less than count after contains */
            const int header_gap = sequential && at != w->demand_end;
            size_t want = sequential ? STREAM_BYTES : count;
            if (want > file_size - at) want = file_size - at;
            if (prefix) memmove(w->bytes, w->bytes + at - w->offset, prefix);
            w->size = 0;
            ssize_t tail = read_at(pack, w->bytes + prefix, want - prefix, offset + prefix);
            ssize_t got = tail > 0 ? (ssize_t)prefix + tail : tail;
            const int saved_errno = errno;
            count_event(&fills, 1);
            if (want > count) count_event(&ahead, 1);
            if (header_gap && want > count) count_event(&header_gap_reads, 1);
            if (got > 0) {
                w->offset = at; w->pack = pack; w->size = (unsigned)got;
                atomic_store_explicit(&w->hint, (pack << 16) | (at >> 16), memory_order_relaxed);
                w->used = atomic_load_explicit(&clock_stamp,memory_order_relaxed);
                route_publish(w);
                unsigned delivered = (size_t)got < count ? (unsigned)got : (unsigned)count;
                w->demand_end = at + delivered;
                if ((size_t)got >= count || want == count) memcpy(buffer, w->bytes, delivered);
            }
            unlock(w);
            errno = saved_errno;
            if (prefix && got >= (ssize_t)count) {
                count_event(&overlap_reads, 1);
                count_event(&overlap_bytes, prefix);
            }
            if (got >= (ssize_t)count) return (ssize_t)count;
            if (want == count && !prefix) return got;
            /* A failed/short speculative request must not change the original
             * demand's error/EOF contract. Retry only that exact native range. */
        }
    }
    count_event(&bypass, 1);
    return read_at(pack, buffer, count, offset);
}
void mcsm_pack_read_detail_snapshot(unsigned values[3]) {
    atomic_uint *fields[] = { &overlap_reads, &overlap_bytes, &header_gap_reads };
    for (unsigned i = 0; i < 3; ++i) values[i] = atomic_load_explicit(fields[i], memory_order_relaxed);
}
void mcsm_pack_read_snapshot(unsigned values[9]) {
    atomic_uint *fields[] = { &hits, &fills, &ahead, &bypass, &read_calls, &read_bytes, &hit_bytes,
                              &request_calls, &request_bytes };
    for (unsigned i = 0; i < 9; ++i) values[i] = atomic_load_explicit(fields[i], memory_order_relaxed);
}
