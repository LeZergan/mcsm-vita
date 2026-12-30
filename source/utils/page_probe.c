/* Diagnostics build only: what it costs to reach memory that lies far apart.
 *
 * The engine's time is mostly waiting for memory, spread over more than 100 MB.
 * With pages of 4 KB the processor can remember where about half a megabyte of
 * it is, and has to look up the rest each time. Contiguous memory may be mapped
 * in larger pages; the game has 16 MB of it, for textures that fit nowhere else,
 * and no document says how it is mapped. So this measures: 1024 lines side by side, then the same number with one
 * in each 4 KB, both small enough for the cache. The difference is the look-up.
 *
 * Runs once at start, a few milliseconds, only if the folder
 * ux0:data/mcsm/tune/pages exists. Nothing is kept. */
#ifdef DEBUG_SOLOADER
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <kubridge.h>
#include <psp2/io/dirent.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include "page_probe.h"
#include "logger.h"

extern uintptr_t so_alloc_arena(so_module *, uintptr_t, uintptr_t, size_t);
#define PLACES 1024u
#define AREA (PLACES * 4096u)
#define ROUNDS 64u

/* Nanoseconds for a read that waits for the one before. Reads only. */
__attribute__((noipa)) static unsigned walk(const uint8_t *base, unsigned page) {
    unsigned i = 0, wait = 0;
    uint64_t from = 0;
    for (unsigned round = 0; round <= ROUNDS; ++round) {
        if (round == 1) from = sceKernelGetProcessTimeWide(); /* the first one fills the cache */
        for (unsigned n = 0; n < PLACES; ++n) {
            i = (i * 5u + 1u) & (PLACES - 1u); /* every place once, in no order a prefetcher knows */
            uint32_t v = *(const volatile uint32_t *)(base + (page ? i * 4096u + (i >> 1 & 127u) * 32u : i * 32u) + wait);
            __asm__ volatile("eor %0, %1, %1" : "=r"(wait) : "r"(v));
        }
    }
    return (unsigned)((sceKernelGetProcessTimeWide() - from) * 1000u / (PLACES * ROUNDS));
}
static void report(const char *name, const void *base) {
    const unsigned near = walk(base, 0), far = walk(base, 1);
    _log_print(LT_INFO, "PAGES: %s at %p: near %u ns, one per 4 KB %u ns", name, base, near, far);
}

/* ---- the engine's small objects in contiguous memory, as a trial ----------
 *
 * Folder ux0:data/mcsm/tune/pools_<MB>. Nodes, property sets and their keys,
 * models, controllers: 32 pools, whose first pages take 10.3 MB. Each pool gets
 * a page with one call and gives it back with one other. Those two calls lead
 * here; whatever does not fit comes from the engine's heap as before. In the
 * heaviest scenes textures need this memory too: watch the VGLfree lines. */
#define UNIT 4096u
#define UNITS_MAX 4096u
static uint8_t *pool_memory;
static unsigned pool_units, pool_used;
static uint16_t pool_run[UNITS_MAX]; /* at the first unit of a page: how many units */
static volatile int pool_busy;
static void *(*pool_new)(unsigned, int, int);
static void (*pool_delete)(void *);

static void pool_lock(void) { while (__atomic_exchange_n(&pool_busy, 1, __ATOMIC_ACQUIRE)) sceKernelDelayThread(50); }
static void pool_unlock(void) { __atomic_store_n(&pool_busy, 0, __ATOMIC_RELEASE); }
static void *pool_take(unsigned bytes, int heap, int alignment) {
    const unsigned want = (bytes + UNIT - 1u) / UNIT;
    void *page = NULL;
    if (bytes && want <= pool_units) {
        pool_lock();
        for (unsigned i = 0, open = 0; i < pool_units;) {
            if (pool_run[i]) { i += pool_run[i]; open = 0; continue; }
            ++i;
            if (++open == want) {
                pool_run[i - want] = (uint16_t)want;
                pool_used += want;
                page = pool_memory + (i - want) * UNIT;
                break;
            }
        }
        pool_unlock();
    }
    return page ? page : pool_new(bytes, heap, alignment);
}
static void pool_give(void *page) {
    const uintptr_t at = (uintptr_t)page - (uintptr_t)pool_memory;
    if (at >= pool_units * UNIT) { pool_delete(page); return; }
    pool_lock();
    pool_used -= pool_run[at / UNIT];
    pool_run[at / UNIT] = 0;
    pool_unlock();
}
static int pool_calls(so_module *m) {
    static const uint32_t expected[2] = { 0xebfffe02u, 0xebfffe64u };
    const uintptr_t t = m->text_base, take = t + 0xc7d18cu, give = t + 0xc7d064u;
    if (!so_text_range_valid(m, give, 0x12cu) || *(const uint32_t *)take != expected[0] || *(const uint32_t *)give != expected[1]) return 0;
    const uintptr_t island = so_alloc_arena(m, 0, take, 16);
    if (!island || (island & 3u)) return 0;
    const intptr_t a = (intptr_t)island - (intptr_t)take - 8, b = (intptr_t)island + 8 - (intptr_t)give - 8;
    if (a < -33554432 || a > 33554428 || b < -33554432 || b > 33554428) return 0;
    const uint32_t jump[4] = { 0xe51ff004u, (uint32_t)(uintptr_t)pool_take, 0xe51ff004u, (uint32_t)(uintptr_t)pool_give };
    const uint32_t call_a = 0xeb000000u | (((uint32_t)a >> 2) & 0xffffffu), call_b = 0xeb000000u | (((uint32_t)b >> 2) & 0xffffffu);
    pool_new = (void *(*)(unsigned, int, int))(t + 0xc7c99cu);
    pool_delete = (void (*)(void *))(t + 0xc7c9fcu);
    kuKernelCpuUnrestrictedMemcpy((void *)island, jump, sizeof(jump)); kuKernelFlushCaches((void *)island, sizeof(jump));
    kuKernelCpuUnrestrictedMemcpy((void *)give, &call_b, 4); kuKernelFlushCaches((void *)give, 4);
    kuKernelCpuUnrestrictedMemcpy((void *)take, &call_a, 4); kuKernelFlushCaches((void *)take, 4);
    return 1;
}
/* Before the engine's constructors, which make the pools. */
void mcsm_pool_trial(so_module *m) {
    unsigned megabytes = 0;
    SceIoDirent e;
    const SceUID dir = sceIoDopen("ux0:data/mcsm/tune");
    if (dir < 0) return;
    memset(&e, 0, sizeof(e));
    while (sceIoDread(dir, &e) > 0) {
        unsigned n;
        if (sscanf(e.d_name, "pools_%u", &n) == 1) megabytes = n;
        memset(&e, 0, sizeof(e));
    }
    sceIoDclose(dir);
    if (!m || !megabytes) return;
    if (megabytes > 16) megabytes = 16;
    void *base = NULL;
    const SceUID block = sceKernelAllocMemBlock("mcsm_pools", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW, megabytes << 20, NULL);
    if (block >= 0 && sceKernelGetMemBlockBase(block, &base) >= 0 && base) {
        pool_memory = base; pool_units = (megabytes << 20) / UNIT;
        if (pool_calls(m)) { _log_print(LT_INFO, "POOLS: %u MB of contiguous memory at %p", megabytes, base); return; }
        pool_units = 0;
    }
    if (block >= 0) sceKernelFreeMemBlock(block);
    _log_print(LT_WARN, "POOLS: not used, 0x%08X", (unsigned)block);
}

void mcsm_page_probe(so_module *m) {
    SceIoStat st;
    if (sceIoGetstat("ux0:data/mcsm/tune/pages", &st) < 0) return;
    if (m && m->text_size >= AREA) report("engine code", (const void *)m->text_base);
    void *heap = memalign(4096, AREA);
    if (heap) { report("engine heap", heap); free(heap); }
    static const struct { const char *name; SceKernelMemBlockType type; } kinds[] = {
        { "normal block", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW }, { "contiguous block", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW } };
    for (unsigned k = 0; k < 2; ++k) {
        void *base = NULL;
        const SceUID block = sceKernelAllocMemBlock("mcsm_pages", kinds[k].type, AREA, NULL);
        if (block < 0) { _log_print(LT_INFO, "PAGES: %s refused 0x%08X", kinds[k].name, (unsigned)block); continue; }
        if (sceKernelGetMemBlockBase(block, &base) >= 0 && base) report(kinds[k].name, base);
        sceKernelFreeMemBlock(block);
    }
}
#endif
