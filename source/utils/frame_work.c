#include "frame_work.h"
#include "perf_trace.h"
#include "logger.h"
#include "config.h"
#include <kubridge/kubridge.h>
#include <stdint.h>
#include <string.h>

extern uintptr_t so_alloc_arena(so_module *, uintptr_t, uintptr_t, size_t);
typedef void (*Work)(uintptr_t);
static Work native_gc, native_cache, native_memory;
static void gc_work(uintptr_t mode) {
    uint64_t start = mcsm_perf_begin(PERF_SCRIPT_GC);
    native_gc(mode);
    mcsm_perf_end(PERF_SCRIPT_GC, start, 0);
}
static void cache_work(uintptr_t manager) {
    uint64_t start = mcsm_perf_begin(PERF_STREAM_UPDATE);
    native_cache(manager);
    mcsm_perf_end(PERF_STREAM_UPDATE, start, 0);
}
static void memory_work(uintptr_t manager) {
    uint64_t start = mcsm_perf_begin(PERF_OBJECT_MEMORY);
    native_memory(manager);
    mcsm_perf_end(PERF_OBJECT_MEMORY, start, 0);
}
/* ☠ A FRAME THAT FAILS CAN CRASH THE ENGINE ITSELF (device, r315).
 * When the render thread cannot prepare a frame, the engine frees at least 32 MB
 * of cached objects and tries that frame again. If that happens while the last
 * free frame is being handed over, there is no current update list yet, and
 * T3RenderResource::Destroy passes the missing one on. The game thread dies and
 * the picture stays up, so it looks like a freeze. No list holds no references,
 * so the call is simply skipped. */
static unsigned (*failed_heap)(void), (*failed_vram)(void);
static int frame_failed(const uint32_t *list, uint32_t *result) {
    static const struct { const char *what; unsigned char count, head; } stage[] = {
        {"texture stream",0x40,0x44},{"new vertices",0x28,0x2c},{"new indices",0x34,0x38},
        {"parameters",0x04,0x08},{"vertices",0x10,0x14},{"indices",0x1c,0x20}};
    result[0] = failed_heap(); result[1] = failed_vram();
    static unsigned told;
    if (told++ < 40) for (unsigned i = 0; i < sizeof(stage)/sizeof(stage[0]); ++i) {
        /* Stages run in this order and empty their list, so the first one left is it. */
        const uint32_t count = list[stage[i].count/4], *e = (const uint32_t *)(uintptr_t)list[stage[i].head/4];
        if (!count || !e) continue;
        _log_print(LT_WARN,"FRAME: not drawn, could not prepare %s (%u left) heap=%u vram=%u entry=%X %X %X %X %X %X %X",
            stage[i].what,(unsigned)count,(unsigned)result[0],(unsigned)result[1],(unsigned)e[2],(unsigned)e[3],
            (unsigned)e[4],(unsigned)e[5],(unsigned)e[6],(unsigned)e[7],(unsigned)e[8]);
        break;
    }
    return -1;
}
/* The other way to fail: one streamed texture was not there within 0.25 s. */
static int texture_late(const uint32_t *entry) {
    static unsigned told;
    if (told++ < 40) _log_print(LT_WARN,"FRAME: not drawn, texture %X was not loaded within 0.25 s",(unsigned)entry[2]);
    return -1;
}
static void failed_frame_patch(so_module *engine) {
    const uintptr_t base = engine->text_base;
    const uintptr_t destroy = so_symbol(engine,"_ZN16T3RenderResource7DestroyEPS_");
    const uintptr_t remove = so_symbol(engine,"_ZN21RenderFrameUpdateList24RemoveResourceReferencesEP16T3RenderResource");
    const uintptr_t failed = so_symbol(engine,"_ZN21RenderFrameUpdateList16_SetFailedResultER22RenderUpdateListResult");
    failed_heap = (unsigned (*)(void))so_symbol(engine,"_ZN6Memory27GetFailedHeapAllocationSizeEv");
    failed_vram = (unsigned (*)(void))so_symbol(engine,"_ZN6Memory27GetFailedVramAllocationSizeEv");
    const uintptr_t site = base + 0xb08d28u;
    if (!destroy || destroy-base != 0xb08c84u || !remove || remove-base != 0xadcce0u ||
        !failed || failed-base != 0xadba5cu || !failed_heap || !failed_vram ||
        *(const uint32_t *)site != (0xeb000000u | (((remove-site-8u)>>2)&0x00ffffffu))) {
        _log_print(LT_WARN,"FRAME: engine layout mismatch; failed frames are not guarded");
        return;
    }
    const uintptr_t arena = so_alloc_arena(engine,0,site,16);
    const intptr_t away = (intptr_t)arena-(intptr_t)site-8;
    if (!arena || (arena&3u) || away < -33554432 || away > 33554428) {
        _log_print(LT_WARN,"FRAME: no room for the failed-frame guard");
        return;
    }
    const uint32_t code[] = {0xe3500000u,0x012fff1eu,0xe51ff004u,(uint32_t)remove}; /* cmp r0,#0; bxeq lr; b remove */
    const uint32_t call = 0xeb000000u | (((uint32_t)away>>2)&0x00ffffffu);
    kuKernelCpuUnrestrictedMemcpy((void *)arena,code,sizeof(code));
    kuKernelFlushCaches((void *)arena,sizeof(code));
    kuKernelCpuUnrestrictedMemcpy((void *)site,&call,4);
    kuKernelFlushCaches((void *)site,4);
    hook_addr(failed,(uintptr_t)frame_failed);
    const uintptr_t late = base + 0xadc354u;
    const uintptr_t arena2 = so_alloc_arena(engine,0,late,24);
    const intptr_t away2 = (intptr_t)arena2-(intptr_t)late-8;
    if (*(const uint32_t *)late != 0xe3e00000u || !arena2 || (arena2&3u) || away2 < -33554432 || away2 > 33554428) return;
    const uint32_t code2[] = {0xe1a00005u,0xe59fc008u,0xe12fff3cu,0xe51ff004u,(uint32_t)(late+4u), /* mov r0,r5; ldr ip,=texture_late; */
                              (uint32_t)(uintptr_t)texture_late};                              /* blx ip; b back */
    const uint32_t jump2 = 0xea000000u | (((uint32_t)away2>>2)&0x00ffffffu);
    kuKernelCpuUnrestrictedMemcpy((void *)arena2,code2,sizeof(code2));
    kuKernelFlushCaches((void *)arena2,sizeof(code2));
    kuKernelCpuUnrestrictedMemcpy((void *)late,&jump2,4);
    kuKernelFlushCaches((void *)late,4);
}
/* LUA HEAP SIZE. Small script allocations (<4 KB) live in a private heap of a
 * fixed size: 5 MB in the Android build, 10 MB in Telltale's own Vita, console
 * and PS4 builds (LuaHeap.h). When that heap passes 80% or Lua's spill into the
 * main heap reaches the same size, ScriptManager::GarbageCollect runs its
 * pressure loop on the game thread. The size is a literal in four instructions:
 * the allocation and the end of the heap in LuaHeap::Initialize, and the two
 * spill tests in GarbageCollect. Written here, before the engine initialises
 * its script manager; each word is checked first, so a different binary keeps
 * the stock size. */
__attribute__((noinline)) static void lua_heap_patch(so_module *engine, uintptr_t gc) {
    const int mb = mcsm_cfg()->lua_heap_mb;
    if (mb != 10) return;
    const uintptr_t init = so_symbol(engine, "_ZN7LuaHeap10InitializeEv");
    if (!init || init - engine->text_base != 0xbbea74u || !so_text_range_valid(engine, init, 0x60u)) goto mismatch;
    static const struct { unsigned at; uint32_t stock, vita; } site[] = {
        { 0x30u, 0xe3a00605u, 0xe3a0060au },  /* mov r0, #5 MB -> #10 MB (allocation)  */
        { 0x54u, 0xe2823605u, 0xe282360au },  /* add r3, r2, #5 MB -> #10 MB (heap end) */
        { 0x6cu, 0xe3530605u, 0xe353060au },  /* cmp spill, #5 MB -> #10 MB            */
        { 0xdcu, 0xe340904fu, 0xe340909fu },  /* movt r9, #0x4f -> #0x9f (spill > limit-1) */
    };
    for (unsigned i = 0; i < 4; ++i)
        if (*(const uint32_t *)((i < 2 ? init : gc) + site[i].at) != site[i].stock) goto mismatch;
    for (unsigned i = 0; i < 4; ++i) {
        const uintptr_t at = (i < 2 ? init : gc) + site[i].at;
        kuKernelCpuUnrestrictedMemcpy((void *)at, &site[i].vita, 4);
        kuKernelFlushCaches((void *)at, 4);
    }
    _log_print(LT_INFO,"FRAMEWORK: Lua heap 10 MB (Telltale's Vita size; Android build has 5 MB)");
    return;
mismatch:
    _log_print(LT_WARN,"FRAMEWORK: Lua heap layout mismatch; stock 5 MB kept");
}
void mcsm_frame_work_patch(so_module *engine) {
    if (!engine) return;
    failed_frame_patch(engine);
    uintptr_t gc = so_symbol(engine, "_ZN13ScriptManager14GarbageCollectEi");
    uintptr_t script = so_symbol(engine, "_ZN13ScriptManager6UpdateEf");
    uintptr_t loop = so_symbol(engine, "_ZN10GameEngine4LoopEv");
    uintptr_t cache = so_symbol(engine, "_ZN22DataStreamCacheManager6UpdateEv");
    uintptr_t memory = so_symbol(engine, "_ZN11ObjCacheMgr23IncrementalManageMemoryEv");
    const uintptr_t base = engine->text_base;
    if (!gc || !script || !loop || !cache || !memory ||
        gc-base != 0xbc6318u || script-base != 0xbcedc4u || loop-base != 0xcb2e60u ||
        cache-base != 0xb8c460u || memory-base != 0x96c268u) goto mismatch;
    if (!so_text_range_valid(engine,gc,0x288u) ||
        !so_text_range_valid(engine,script,0x14u) ||
        !so_text_range_valid(engine,loop,0x248u)) goto mismatch;
    const uint32_t *g = (const uint32_t *)gc;
    /* Native pressure-gated incremental loop: sleep interval 1/3 s, work budget
     * 1/30 s. Full collection (mode 1), stop/restart (100/200), pressure gates,
     * Lua steps, finalizers and post-collection timestamp all remain native.
     * Use a 3.333 ms slice eligible after 20 ms: at the recorded 30 FPS this
     * permits one small slice per frame (~100 ms/s of budget), instead of a
     * whole-frame burst. A 2 ms slice would reduce reclamation throughput at
     * 30 FPS because the update cannot actually run every 20 ms.
     * A Lua atomic/finalizer can exceed the slice: the new scope records that. */
    if (g[0x6c/4] != 0xe3530605u || g[0xac/4] != 0xda00003cu ||
        g[0x150/4] != 0xeef1fa10u || g[0x154/4] != 0x5a00000eu ||
        g[0x15c/4] != 0xe3a01005u || g[0x160/4] != 0xe3a02001u ||
        g[0x278/4] != 0x55555555u || g[0x27c/4] != 0x3fd55555u ||
        g[0x280/4] != 0x11111111u || g[0x284/4] != 0x3fa11111u) goto mismatch;
    uintptr_t sites[] = { script+0x10u, loop+0x1c8u, loop+0x22cu, loop+0x244u };
    uintptr_t targets[] = { gc, cache, cache, memory };
    uintptr_t wrappers[] = { (uintptr_t)gc_work, (uintptr_t)cache_work,
                             (uintptr_t)cache_work, (uintptr_t)memory_work };
    uint32_t branches[4];
    for (unsigned i=0;i<4;++i) {
        uint32_t expected = 0xeb000000u | (((targets[i]-sites[i]-8u)>>2)&0x00ffffffu);
        if (*(const uint32_t *)sites[i] != expected) goto mismatch;
    }
    /* Only existing call instructions change. Permanent tail veneers preserve
     * their ABI, without entry unhooking or instruction-cache writes per frame. */
#ifdef DEBUG_SOLOADER
    const int diagnostics = mcsm_logging_enabled();
#else
    const int diagnostics = 0;
#endif
    for (unsigned i=0;diagnostics && i<4;++i) {
        uintptr_t arena = so_alloc_arena(engine, 0, sites[i], 8);
        intptr_t displacement = (intptr_t)arena - (intptr_t)sites[i] - 8;
        if (!arena || (arena&3u) || displacement < -33554432 || displacement > 33554428) goto mismatch;
        uint32_t code[] = { 0xe51ff004u, (uint32_t)wrappers[i] };
        kuKernelCpuUnrestrictedMemcpy((void *)arena,code,sizeof(code));
        kuKernelFlushCaches((void *)arena,sizeof(code));
        branches[i] = 0xeb000000u | (((uint32_t)displacement>>2)&0x00ffffffu);
    }
    native_gc=(Work)gc; native_cache=(Work)cache; native_memory=(Work)memory;
    const double cadence=0.020, budget=1.0/300.0;
    kuKernelCpuUnrestrictedMemcpy((void *)(gc+0x278),&cadence,sizeof(cadence));
    kuKernelCpuUnrestrictedMemcpy((void *)(gc+0x280),&budget,sizeof(budget));
    kuKernelFlushCaches((void *)(gc+0x278),16);
    for (unsigned i=0;diagnostics && i<4;++i) {
        kuKernelCpuUnrestrictedMemcpy((void *)sites[i],&branches[i],4);
        kuKernelFlushCaches((void *)sites[i],4);
    }
    _log_print(LT_INFO,"FRAMEWORK: incremental script collection 3.334ms/20ms; native forced collection and pressure gates retained; maintenance scopes active");
    lua_heap_patch(engine, gc);
    return;
mismatch:
    _log_print(LT_WARN,"FRAMEWORK: native layout/arena mismatch; original maintenance unchanged");
}
