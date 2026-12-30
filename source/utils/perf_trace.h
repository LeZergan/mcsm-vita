#ifndef MCSM_PERF_TRACE_H
#define MCSM_PERF_TRACE_H
#include <stdint.h>
#include <stddef.h>
typedef enum {
    PERF_SUBMIT_INTERVAL, PERF_SIM, PERF_RENDER, PERF_SWAP, PERF_SETUP,
    PERF_UPLOAD, PERF_HEAP_QUERY, PERF_VB_FENCE, PERF_ASSET_READ,
    PERF_CACHE_LOAD, PERF_CACHE_STORE, PERF_LINK, PERF_COMPILE, PERF_LANGUAGE,
    PERF_GC_WAIT, PERF_GPU_QUEUE, PERF_COMMON_DIALOG, PERF_SCRIPT_GC,
    PERF_STREAM_UPDATE, PERF_OBJECT_MEMORY, PERF_PACING, PERF_GPU_BEGIN,
    PERF_SKELETAL, PERF_DECOMPRESS, PERF_DRAW_SUBMIT, PERF_COUNT
} McsmPerfKind;
typedef enum {
    PERF_CACHE_RAM_HIT, PERF_CACHE_DISK_HIT, PERF_CACHE_LEGACY_HIT,
    PERF_CACHE_READ_FAILED, PERF_CACHE_RESTORED, PERF_CACHE_REJECTED,
    PERF_CACHE_COMPILED, PERF_CACHE_KEYLESS, PERF_CACHE_SAVED,
    PERF_CACHE_SAVE_FAILED, PERF_CACHE_NO_BINARY, PERF_CACHE_EVENT_COUNT
} McsmPerfCacheEvent;
typedef enum {
    PERF_VB_ROTATED, PERF_VB_ALLOCATED, PERF_VB_BUDGET_DENIED,
    PERF_VB_SIZE_DENIED, PERF_VB_BUSY, PERF_VB_ALLOC_FAILED,
    PERF_VB_BACKOFF, PERF_VB_DIRECT, PERF_VB_CPU_REFRESH,
    PERF_VB_ENTRY_FALLBACK, PERF_VB_ENTRY_FAILED,
    PERF_VB_CPU_RECLAIMED, PERF_VB_HEAP_RECOVERED, PERF_VB_COLD_RECLAIMED,
    PERF_VB_GPU_COMPLETED, PERF_VB_SPARE_SHARED,
    PERF_VB_SURPLUS_SHARED, PERF_VB_SURPLUS_SCAN,
    PERF_VB_MIRROR_HIT, PERF_VB_COMPARE_SKIPPED, PERF_VB_EVENT_COUNT
} McsmPerfBufferEvent;
#ifdef DEBUG_SOLOADER
uint64_t mcsm_perf_now(void);
void mcsm_perf_start(void);
uint64_t mcsm_perf_begin(McsmPerfKind kind);
void mcsm_perf_end(McsmPerfKind kind,uint64_t start,size_t bytes);
void mcsm_perf_submit(void);
void mcsm_perf_renderer(unsigned width,unsigned height,unsigned total,unsigned free_bytes,int valid);
void mcsm_perf_vram(unsigned free_bytes,int valid);
void mcsm_perf_cache_result(int hit);
void mcsm_perf_cache_event(McsmPerfCacheEvent event);
void mcsm_perf_cache_state(unsigned records,unsigned bytes,unsigned ram_bytes,int writable,int error);
void mcsm_perf_buffer_event(McsmPerfBufferEvent event);
void mcsm_perf_buffer_pool(unsigned bytes);
void mcsm_perf_gc_queue(unsigned queued);
void mcsm_perf_gc_inline(unsigned freed, unsigned targets);
void mcsm_perf_timing(float step, float actual, float scale, int repaired);
void mcsm_perf_skeletal_ms(float milliseconds);
/* The doomed loose-file probe in front of every packed-asset access.
 * COUNTED, NEVER TIMED: a timed scope costs two sceKernelGetSystemTimeWide
 * syscalls around one memory-card syscall, and a scene load makes these by
 * the thousand -- the instrument would have been a measurable part of what
 * it was measuring. The count alone decides whether removing the probe is
 * worth touching asset resolution, and `found` says how often a loose file
 * is really there (i.e. how often the probe was NOT doomed). */
void mcsm_perf_asset_probe(int found);
/* Time inside our glDraw* wrappers, SAMPLED one call in 64 (the shift is
 * reported with it). Timing every draw would cost two clock syscalls per
 * draw against ~360 draws a frame; sampling costs about ten a frame.
 * Scale mean_us by the draw count to compare against render_inclusive:
 * that is what says whether the ~20ms render is our GL path or engine
 * logic above it, which no counter in the 2026-11-01 log could separate. */
#define MCSM_DRAW_SAMPLE_SHIFT 6u
uint64_t mcsm_perf_draw_begin(void);
void mcsm_perf_draw_end(uint64_t start);
void mcsm_perf_draws(unsigned draws, unsigned vertices);
/* Concurrent production upload counts; no per-buffer clocks or busy tracking. */
void mcsm_perf_uploads(unsigned calls, unsigned bytes);
/* Frame deltas from the GL owner; cumulative session totals are reported. */
void mcsm_perf_uniform_cache(unsigned hits, unsigned misses, unsigned avoided, unsigned bypass);
#else
/* Inline stubs remove calls, clocks and counters from production hot paths. */
static inline uint64_t mcsm_perf_now(void) { return 0; }
static inline void mcsm_perf_start(void) {  }
static inline uint64_t mcsm_perf_begin(McsmPerfKind kind) { (void)kind; return 0; }
static inline void mcsm_perf_end(McsmPerfKind kind,uint64_t start,size_t bytes) { (void)kind; (void)start; (void)bytes; }
static inline void mcsm_perf_submit(void) {  }
static inline void mcsm_perf_renderer(unsigned width,unsigned height,unsigned total,unsigned free_bytes,int valid) { (void)width; (void)height; (void)total; (void)free_bytes; (void)valid; }
static inline void mcsm_perf_vram(unsigned free_bytes,int valid) { (void)free_bytes; (void)valid; }
static inline void mcsm_perf_cache_result(int hit) { (void)hit; }
static inline void mcsm_perf_cache_event(McsmPerfCacheEvent event) { (void)event; }
static inline void mcsm_perf_cache_state(unsigned records,unsigned bytes,unsigned ram_bytes,int writable,int error) { (void)records; (void)bytes; (void)ram_bytes; (void)writable; (void)error; }
static inline void mcsm_perf_buffer_event(McsmPerfBufferEvent event) { (void)event; }
static inline void mcsm_perf_buffer_pool(unsigned bytes) { (void)bytes; }
static inline void mcsm_perf_gc_queue(unsigned queued) { (void)queued; }
static inline void mcsm_perf_gc_inline(unsigned freed, unsigned targets) { (void)freed; (void)targets; }
static inline void mcsm_perf_timing(float step, float actual, float scale, int repaired) { (void)step; (void)actual; (void)scale; (void)repaired; }
static inline void mcsm_perf_skeletal_ms(float milliseconds) { (void)milliseconds; }
static inline void mcsm_perf_asset_probe(int found) { (void)found; }
#define MCSM_DRAW_SAMPLE_SHIFT 6u
static inline uint64_t mcsm_perf_draw_begin(void) { return 0; }
static inline void mcsm_perf_draw_end(uint64_t start) { (void)start; }
static inline void mcsm_perf_draws(unsigned draws, unsigned vertices) { (void)draws; (void)vertices; }
static inline void mcsm_perf_uploads(unsigned calls, unsigned bytes) { (void)calls; (void)bytes; }
static inline void mcsm_perf_uniform_cache(unsigned hits, unsigned misses, unsigned avoided, unsigned bypass) { (void)hits; (void)misses; (void)avoided; (void)bypass; }
#endif
#endif
