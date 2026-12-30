/* Keeps large reads that are mostly repeated pixels.
 *
 * The picture of the autosave sign is 1 MB without compression, and the engine
 * drops it as soon as the sign is gone. Every autosave read it again in one
 * piece while the game thread waited: a frame of 90 to 130 ms in all recordings.
 * The fonts do the same with 512 KB at scene changes. Such a picture is
 * mostly runs of one colour, so a copy that only names the runs is small, and
 * writing it out again takes a fraction of the time the card needs.
 *
 * The game files never change while the game runs, so place and size are enough
 * to know a read again. */
#include "utils/kept_reads.h"
#include "utils/crowd_perf.h"
#include "utils/logger.h"
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/kernel/threadmgr.h>

#define KEPT_LEAST (256u * 1024u)  /* smaller reads are quick, and scenes have too many of them */
#define KEPT_MOST  (2048u * 1024u)
#define KEPT_TOTAL (1024u * 1024u) /* memory for all copies */
#define KEPT_READS 12u
#define RUN_LEAST  4u              /* shorter runs cost more to name than to copy */

/* A copy is a list of parts: a word with the length in words, times two, plus 1 for a
 * run. A run has one word more, the others all of theirs. The last 0 to 3 bytes follow. */
typedef struct { unsigned pack, offset, count, bytes, used; uint32_t *copy; } Kept;
static Kept kept[KEPT_READS];
static unsigned kept_bytes, kept_clock;
static atomic_flag busy = ATOMIC_FLAG_INIT;  /* reads never wait for it: the card has the bytes too */

static int enter(void) { return !atomic_flag_test_and_set_explicit(&busy, memory_order_acquire); }
static void leave(void) { atomic_flag_clear_explicit(&busy, memory_order_release); }

/* Words from here that are the same, two at a time. */
static unsigned run_at(const uint32_t *from, unsigned at, unsigned words) {
    unsigned end = at + RUN_LEAST;
    while (end + 2u <= words && !((from[end] ^ from[at]) | (from[end + 1u] ^ from[at]))) end += 2u;
    if (end < words && from[end] == from[at]) ++end;
    return end - at;
}
/* Writes the copy. Its length in words, or 0 if it would be longer than most. */
static unsigned squeeze(const uint32_t *from, unsigned words, uint32_t *to, unsigned most) {
    unsigned size = 0, at = 0;
    while (at < words) {
        const unsigned plain = at;
        int run = 0;
        /* A run needs four equal words. Looking at the last two first often rules out
         * three starts at once. */
        while (words - at >= RUN_LEAST) {
            if (from[at + 2u] != from[at + 3u]) at += 3u;
            else if (from[at + 1u] != from[at + 2u]) at += 2u;
            else if (from[at] != from[at + 1u]) at += 1u;
            else { run = 1; break; }
            if (at - plain > most) return 0;
        }
        if (!run) at = words;
        if (at > plain) {
            if (size + 1u + at - plain > most) return 0;
            to[size] = (at - plain) << 1;
            memcpy(to + size + 1u, from + plain, (at - plain) * 4u);
            size += 1u + at - plain;
        }
        if (run) {
            const unsigned same = run_at(from, at, words);
            if (size + 2u > most) return 0;
            to[size] = same << 1 | 1u; to[size + 1u] = from[at];
            size += 2u; at += same;
        }
    }
    return size;
}
_Static_assert(RUN_LEAST == 4u, "squeeze looks at four words");
static void spread(const uint32_t *from, uint32_t *to, unsigned words) {
    const uint32_t *const end = to + words;
    while (to < end) {
        const unsigned part = *from++, n = part >> 1;
        if (part & 1u) {
            const uint32_t word = *from++;
            for (unsigned i = 0; i < n; ++i) to[i] = word;
        } else { memcpy(to, from, n * 4u); from += n; }
        to += n;
    }
}
static int fits(const void *buffer, unsigned count) {
    return count >= KEPT_LEAST && count <= KEPT_MOST && !((uintptr_t)buffer & 3u) && mcsm_load_trims();
}
static Kept *find(unsigned pack, unsigned count, unsigned offset) {
    for (unsigned i = 0; i < KEPT_READS; ++i)
        if (kept[i].copy && kept[i].offset == offset && kept[i].pack == pack && kept[i].count == count) return &kept[i];
    return NULL;
}
static void drop(Kept *k) {
    free(k->copy); k->copy = NULL;
    kept_bytes -= k->bytes;
}

int mcsm_kept_read(unsigned pack, void *buffer, unsigned count, unsigned offset) {
    if (!fits(buffer, count) || !enter()) return 0;
    Kept *k = find(pack, count, offset);
    if (k) {
        const unsigned words = count / 4u, tail = count & 3u;
        k->used = ++kept_clock;
        spread(k->copy, buffer, words);
        if (tail) memcpy((char *)buffer + words * 4u, (const char *)k->copy + k->bytes - tail, tail);
    }
    leave();
    return k != NULL;
}
void mcsm_kept_add(unsigned pack, const void *buffer, unsigned count, unsigned offset) {
    if (!fits(buffer, count) || !enter()) return;
    const unsigned words = count / 4u, tail = count & 3u;
    unsigned most = words / 2u;
    if (most > KEPT_TOTAL / 8u) most = KEPT_TOTAL / 8u; /* half of the memory */
    /* Room for the longest copy, cut down to the real length afterwards. */
    uint32_t *copy = find(pack, count, offset) ? NULL : malloc(most * 4u + tail);
    const unsigned size = copy ? squeeze(buffer, words, copy, most) : 0;
    if (size) {
        const unsigned bytes = size * 4u + tail;
        Kept *place = NULL;
        for (;;) {
            Kept *oldest = NULL;
            place = NULL;
            for (unsigned i = 0; i < KEPT_READS; ++i) {
                if (!kept[i].copy) place = &kept[i];
                else if (!oldest || kept_clock - kept[i].used > kept_clock - oldest->used) oldest = &kept[i];
            }
            if ((place && kept_bytes + bytes <= KEPT_TOTAL) || !oldest) break;
            drop(oldest);
        }
        if (tail) memcpy(copy + size, (const char *)buffer + words * 4u, tail);
        uint32_t *shorter = realloc(copy, bytes);
        *place = (Kept){ pack, offset, count, bytes, ++kept_clock, shorter ? shorter : copy };
        kept_bytes += bytes;
        l_info("KEPT: a read of %u KB in %u KB; %u KB in all", count / 1024u, bytes / 1024u, kept_bytes / 1024u);
    } else free(copy);
    leave();
}
unsigned mcsm_kept_release(void) {
    /* Memory has run out. Whoever is inside needs a few milliseconds and has up to
     * 512 KB of its own; it never asks the engine's allocator, which calls this. */
    for (unsigned i = 0; !enter(); ++i) {
        if (i == 20u) return 0;
        sceKernelDelayThread(1000);
    }
    const unsigned bytes = kept_bytes;
    for (unsigned i = 0; i < KEPT_READS; ++i) if (kept[i].copy) drop(&kept[i]);
    leave();
    return bytes;
}
