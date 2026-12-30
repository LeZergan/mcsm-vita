/* The C library has one lock around its whole heap. When a new shot starts the
 * game makes thousands of small allocations while its loading threads do the
 * same, and the game thread then sleeps for that lock: about 23 ms of an
 * average long frame. Small blocks come from a region of their own instead: one
 * free list per size, changed with a single compare-and-swap. A thread that is
 * interrupted in the middle holds nothing the others need.
 *
 * The region is part of the normal heap and is never given back, so reading the
 * link of a block somebody else just took is harmless; the counter beside the
 * list head makes the swap fail in that case. */
#include "utils/small_blocks.h"
#include "utils/logger.h"
#include <malloc.h>
#include <stdint.h>
#include <string.h>

enum { REGION = 32 * 1024 * 1024, RUN = 16 * 1024, RUNS = REGION / RUN, CLASSES = 44, LARGEST = 2048 };
#define FREED 0x5AFEB10Cu

static uintptr_t region;                        /* 0: not in use */
static uint8_t run_class[RUNS];
static unsigned runs_used;
static uint64_t heads[CLASSES] __attribute__((aligned(64))); /* counter << 32 | first free block */
static unsigned refused;

static inline unsigned class_of(size_t size) {  /* 16..512 by 16, then ..2048 by 128 */
    return size <= 512 ? (unsigned)((size + 15u) >> 4) - 1u : 32u + (unsigned)((size - 512u + 127u) >> 7) - 1u;
}
static inline unsigned class_size(unsigned c) { return c < 32 ? (c + 1u) << 4 : 512u + ((c - 31u) << 7); }

static void push(unsigned c, uintptr_t first, uintptr_t last) {
    uint64_t head = __atomic_load_n(&heads[c], __ATOMIC_RELAXED), next;
    do {
        *(volatile uint32_t *)last = (uint32_t)head;
        next = (((head >> 32) + 1u) << 32) | (uint32_t)(first - region + 1u);
    } while (!__atomic_compare_exchange_n(&heads[c], &head, next, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}
static uintptr_t pop(unsigned c) {
    uint64_t head = __atomic_load_n(&heads[c], __ATOMIC_ACQUIRE), next;
    uintptr_t block;
    do {
        const uint32_t at = (uint32_t)head;
        if (!at) return 0;
        block = region + at - 1u;
        next = (((head >> 32) + 1u) << 32) | *(const volatile uint32_t *)block;
    } while (!__atomic_compare_exchange_n(&heads[c], &head, next, 0, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE));
    return block;
}
/* A fresh run: keep its first block, offer the rest. */
static uintptr_t refill(unsigned c) {
    unsigned run = __atomic_load_n(&runs_used, __ATOMIC_RELAXED);
    do {
        if (run >= RUNS) { __atomic_fetch_add(&refused, 1, __ATOMIC_RELAXED); return 0; }
    } while (!__atomic_compare_exchange_n(&runs_used, &run, run + 1u, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    __atomic_store_n(&run_class[run], (uint8_t)c, __ATOMIC_RELEASE);
    const unsigned size = class_size(c), count = RUN / size;
    const uintptr_t base = region + (uintptr_t)run * RUN;
    for (unsigned i = 1; i < count; ++i) {
        uint32_t *block = (uint32_t *)(base + i * size);
        block[0] = i + 1u < count ? (uint32_t)(base + (i + 1u) * size - region + 1u) : 0;
        block[1] = (uint32_t)(uintptr_t)block ^ FREED;
    }
    push(c, base + size, base + (count - 1u) * size);
    return base;
}

void mcsm_small_init(void) {
    if (region) return;
    void *memory = memalign(64, REGION);
    if (!memory) { _log_print(LT_WARN, "SMALL: no memory, using the normal heap"); return; }
    __atomic_store_n(&region, (uintptr_t)memory, __ATOMIC_RELEASE);
    _log_print(LT_INFO, "SMALL: lock-free blocks up to %u bytes in %p-%p", (unsigned)LARGEST, memory, (void *)((uintptr_t)memory + REGION));
}
void *mcsm_small_alloc(size_t size) {
    if (!region || size > LARGEST) return NULL;
    const unsigned c = class_of(size ? size : 1u);
    uintptr_t block = pop(c);
    if (!block && !(block = refill(c))) return NULL;
    ((uint32_t *)block)[1] = 0;
    return (void *)block;
}
size_t mcsm_small_size(const void *ptr) {
    const uintptr_t at = (uintptr_t)ptr - region;
    return region && at < REGION ? class_size(__atomic_load_n(&run_class[at / RUN], __ATOMIC_ACQUIRE)) : 0;
}
int mcsm_small_free(void *ptr) {
    const uintptr_t at = (uintptr_t)ptr - region;
    if (!region || at >= REGION) return 0;
    const unsigned c = __atomic_load_n(&run_class[at / RUN], __ATOMIC_ACQUIRE);
    uint32_t *block = ptr;
    /* Not the start of a block, or already free: ignoring it costs one block,
     * linking it would hand the same memory to two owners. */
    if ((at % RUN) % class_size(c) || block[1] == ((uint32_t)(uintptr_t)ptr ^ FREED)) {
        static unsigned told;
        if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 4) _log_print(LT_WARN, "SMALL: ignored a bad free of %p", ptr);
        return 1;
    }
    block[1] = (uint32_t)(uintptr_t)ptr ^ FREED;
    push(c, (uintptr_t)ptr, (uintptr_t)ptr);
    return 1;
}
void mcsm_small_report(void) {
    if (region) _log_print(LT_INFO, "SMALL: %u of %u KB in use, %u requests did not fit",
        __atomic_load_n(&runs_used, __ATOMIC_RELAXED) * (RUN / 1024u), (unsigned)(REGION / 1024), __atomic_load_n(&refused, __ATOMIC_RELAXED));
}
