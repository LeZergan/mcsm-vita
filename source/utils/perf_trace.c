/* Targeted performance capture. Measured scopes update counters; a reporter
 * writes summaries every five seconds. No verbose engine/IO tracing. */
#include "utils/perf_trace.h"
#ifdef DEBUG_SOLOADER
#include "utils/config.h"
#include "utils/utils.h"
#include "utils/logger.h"
#include "utils/program_cache.h"
#include "utils/uniform_pack.h"
#include "utils/animation_clock.h"
#include "utils/buffer_guard.h"
#include "utils/texture_update.h"
#include "utils/texture_storage.h"
#include "utils/glutil.h"
#include "utils/lifecycle.h"
#include "utils/gpu_completion.h"
#include "utils/gxm_state.h"
#include "utils/job_dispatch.h"
#include "utils/asset_decompress.h"
#include "utils/pack_read_cache.h"
#include "utils/archive_read_cache.h"
#include "reimpl/pthr.h"
#include "reimpl/fmod_file_io.h"
#include "reimpl/io.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdarg.h>
#include <limits.h>
#include <string.h>
#include <psp2/gxm.h>
#include <psp2/common_dialog.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/io/fcntl.h>
#include <psp2/power.h>

#define PERF_PATH DATA_PATH "logging/performance.log"
_Static_assert(ATOMIC_INT_LOCK_FREE==2,"performance counters must not use hidden locks");
typedef struct {
    atomic_uint calls,total_us,max_us,window_max_us,bytes,busy,started_ms;
} PerfStats;
static PerfStats stats[PERF_COUNT];
static atomic_uint enabled,renderer_ready,render_w,render_h,vram_total,vram_free,vram_ms,vram_valid;
static atomic_uint cache_hits,cache_misses;
static atomic_uint cache_events[PERF_CACHE_EVENT_COUNT];
static atomic_uint cache_records,cache_bytes,cache_ram_bytes,cache_writable,cache_error;
static atomic_uint buffer_events[PERF_VB_EVENT_COUNT],buffer_pool_bytes;
static atomic_uint gc_max_queued;
static atomic_uint gc_inline_calls,gc_inline_freed,gc_inline_targets,gc_inline_empty;
static atomic_uint timing_frames,timing_step_us,timing_actual_us,timing_clamped,timing_repaired;
static atomic_uint timing_step_bits,timing_actual_bits,timing_scale_bits,draw_calls,draw_vertices;
static atomic_uint uniform_pack_hits,uniform_pack_misses,uniform_pack_avoided,uniform_pack_bypass;
static unsigned configured_w,configured_h,configured_cap;
_Static_assert(PERF_DRAW_SUBMIT+1u==PERF_COUNT,"names[] covers every scope");
static const char *names[PERF_COUNT]={"submit_interval","simulation","render_inclusive",
    "swap","setup_handoff","buffer_upload","vram_heap_query","buffer_gpu_fence",
    "asset_read","cache_load","cache_store","program_link","shader_compile","language_save","gc_queue_wait",
    "gpu_display_queue","common_dialog","script_gc","stream_update","object_memory","present_pacing",
    "gpu_begin_scene","native_skeletal","asset_decompress","draw_submit_s64"};

/* Scene/dialog wrappers live in gxm_state.c; only diagnostics time them. */
extern int __real_sceGxmDisplayQueueAddEntry(SceGxmSyncObject *,SceGxmSyncObject *,const void *);
int __wrap_sceGxmDisplayQueueAddEntry(SceGxmSyncObject *old,SceGxmSyncObject *next,const void *data) {
    uint64_t start=mcsm_perf_begin(PERF_GPU_QUEUE);
    int rc=__real_sceGxmDisplayQueueAddEntry(old,next,data);
    mcsm_perf_end(PERF_GPU_QUEUE,start,0);return rc;
}

static unsigned seconds_us(float value) {
    uint32_t bits;memcpy(&bits,&value,sizeof(bits));
    if ((bits&0x7f800000u)==0x7f800000u || value<=0) return 0;
    return value<3600.0f?(unsigned)(value*1000000.0f):3600000000u;
}
void mcsm_perf_timing(float step,float actual,float scale,int repaired) {
    if(!mcsm_logging_enabled())return;
    uint32_t sb,ab,scale_b;
    memcpy(&sb,&step,4);memcpy(&ab,&actual,4);memcpy(&scale_b,&scale,4);
    unsigned su=seconds_us(step),au=seconds_us(actual);
    atomic_fetch_add_explicit(&timing_frames,1,memory_order_relaxed);
    atomic_fetch_add_explicit(&timing_step_us,su,memory_order_relaxed);
    atomic_fetch_add_explicit(&timing_actual_us,au,memory_order_relaxed);
    if(au>su && au-su>500)atomic_fetch_add_explicit(&timing_clamped,1,memory_order_relaxed);
    if(repaired)atomic_fetch_add_explicit(&timing_repaired,1,memory_order_relaxed);
    atomic_store_explicit(&timing_step_bits,sb,memory_order_relaxed);
    atomic_store_explicit(&timing_actual_bits,ab,memory_order_relaxed);
    atomic_store_explicit(&timing_scale_bits,scale_b,memory_order_relaxed);
}
void mcsm_perf_draws(unsigned draws,unsigned vertices) {
    if(!mcsm_logging_enabled())return;
    atomic_fetch_add_explicit(&draw_calls,draws,memory_order_relaxed);
    atomic_fetch_add_explicit(&draw_vertices,vertices,memory_order_relaxed);
}
void mcsm_perf_uploads(unsigned calls,unsigned bytes) {
    if(!mcsm_logging_enabled())return;
    atomic_fetch_add_explicit(&stats[PERF_UPLOAD].bytes,bytes,memory_order_relaxed);
    atomic_fetch_add_explicit(&stats[PERF_UPLOAD].calls,calls,memory_order_relaxed);
}
void mcsm_perf_uniform_cache(unsigned hits,unsigned misses,unsigned avoided,unsigned bypass) {
    if(!mcsm_logging_enabled())return;
    atomic_fetch_add_explicit(&uniform_pack_hits,hits,memory_order_relaxed);
    atomic_fetch_add_explicit(&uniform_pack_misses,misses,memory_order_relaxed);
    atomic_fetch_add_explicit(&uniform_pack_avoided,avoided,memory_order_relaxed);
    atomic_fetch_add_explicit(&uniform_pack_bypass,bypass,memory_order_relaxed);
}

void mcsm_perf_gc_inline(unsigned freed,unsigned targets) {
    if(!mcsm_logging_enabled())return;
    atomic_fetch_add_explicit(&gc_inline_calls,1,memory_order_relaxed);
    if(freed)atomic_fetch_add_explicit(&gc_inline_freed,freed,memory_order_relaxed);
    if(targets)atomic_fetch_add_explicit(&gc_inline_targets,targets,memory_order_relaxed);
    if(!freed && !targets)atomic_fetch_add_explicit(&gc_inline_empty,1,memory_order_relaxed);
}

static unsigned now_ms(void) { return (unsigned)(sceKernelGetSystemTimeWide()/1000); }
static void add(McsmPerfKind kind,unsigned us,size_t bytes) {
    PerfStats *s=&stats[kind];
    atomic_fetch_add_explicit(&s->total_us,us,memory_order_relaxed);
    atomic_fetch_add_explicit(&s->bytes,(unsigned)bytes,memory_order_relaxed);
    unsigned old=atomic_load_explicit(&s->max_us,memory_order_relaxed);
    while(old<us && !atomic_compare_exchange_weak_explicit(&s->max_us,&old,us,
          memory_order_relaxed,memory_order_relaxed)){}
    old=atomic_load_explicit(&s->window_max_us,memory_order_relaxed);
    while(old<us && !atomic_compare_exchange_weak_explicit(&s->window_max_us,&old,us,
          memory_order_relaxed,memory_order_relaxed)){}
    atomic_fetch_add_explicit(&s->calls,1,memory_order_relaxed);
}
/* [3]: time with at least one such operation going on, whatever the number of threads. */
static unsigned any_since[PERF_COUNT];
uint64_t mcsm_perf_begin(McsmPerfKind kind) {
    if(!atomic_load_explicit(&enabled,memory_order_relaxed))return 0;
    uint64_t t=sceKernelGetSystemTimeWide();
    if(!atomic_fetch_add_explicit(&stats[kind].busy,1,memory_order_relaxed)) {
        atomic_store_explicit(&stats[kind].started_ms,(unsigned)(t/1000),memory_order_relaxed);
        __atomic_store_n(&any_since[kind],(unsigned)t,__ATOMIC_RELAXED);
    }
    return t;
}
uint64_t mcsm_perf_now(void) { return sceKernelGetSystemTimeWide(); }
/* Never reset, so the load timeline can difference them at any instant. */
unsigned mcsm_perf_total[PERF_COUNT][4];
void mcsm_perf_end(McsmPerfKind kind,uint64_t start,size_t bytes) {
    if(!start)return;
    uint64_t dt=sceKernelGetSystemTimeWide()-start;
    __atomic_fetch_add(&mcsm_perf_total[kind][0],1u,__ATOMIC_RELAXED);
    __atomic_fetch_add(&mcsm_perf_total[kind][1],(unsigned)dt,__ATOMIC_RELAXED);
    __atomic_fetch_add(&mcsm_perf_total[kind][2],(unsigned)bytes,__ATOMIC_RELAXED);
    add(kind,dt>UINT_MAX?UINT_MAX:(unsigned)dt,bytes);
    if(atomic_fetch_sub_explicit(&stats[kind].busy,1,memory_order_relaxed)==1)
        __atomic_fetch_add(&mcsm_perf_total[kind][3],(unsigned)(start+dt)-__atomic_load_n(&any_since[kind],__ATOMIC_RELAXED),__ATOMIC_RELAXED);
}
/* Native Metrics already times skeleton work in milliseconds. Reuse its
 * completed slot once per game frame, with no per-mesh hooks or extra clocks. */
static void perf_engine_ms(McsmPerfKind kind,float milliseconds) {
    if(!mcsm_logging_enabled())return;
    unsigned bits;memcpy(&bits,&milliseconds,4);
    if ((bits & 0x7f800000u)==0x7f800000u || milliseconds<0.0f || milliseconds>3600000.0f) return;
    add(kind,(unsigned)(milliseconds*1000.0f),0);
}
/* ☠ THERE IS NO SECOND SKELETAL TIMER. Metrics::mSoftwareSkinningTime (0x1084e70)
 * was going to be reported here beside native_skeletal, to split pose evaluation
 * from vertex transform. A GOT cross-reference of the engine then showed the
 * symbol has NO reference anywhere in .text: it is exported and never written,
 * so the scope could only ever have reported 0.0 while looking like a
 * measurement. Removed rather than shipped, because a number that cannot move is
 * worse than no number. native_skeletal (Metrics::mSkelAnimFrameTime, written
 * only by RenderObject_Mesh::UpdateSkeletonAnimation @0xabddd8) covers that whole
 * subtree and is the only skeletal timer the engine actually keeps. */
void mcsm_perf_skeletal_ms(float milliseconds) { perf_engine_ms(PERF_SKELETAL,milliseconds); }
static atomic_uint draw_sample_seq;
uint64_t mcsm_perf_draw_begin(void) {
    /* One in 64. The counter is relaxed and render is single-threaded, so
     * this is an add and a test on the draw path and nothing more. */
    if(atomic_fetch_add_explicit(&draw_sample_seq,1u,memory_order_relaxed)
       &((1u<<MCSM_DRAW_SAMPLE_SHIFT)-1u))return 0;
    return mcsm_perf_begin(PERF_DRAW_SUBMIT);
}
void mcsm_perf_draw_end(uint64_t start) { mcsm_perf_end(PERF_DRAW_SUBMIT,start,0); }
static atomic_uint asset_probes, asset_probes_found;
void mcsm_perf_asset_probe(int found) {
    if(!mcsm_logging_enabled())return;
    atomic_fetch_add_explicit(&asset_probes,1u,memory_order_relaxed);
    if(found)atomic_fetch_add_explicit(&asset_probes_found,1u,memory_order_relaxed);
}
void mcsm_perf_submit(void) {
    if(!mcsm_logging_enabled())return;
    static uint64_t previous;
    uint64_t t=sceKernelGetSystemTimeWide();
    if(previous) {
        uint64_t dt=t-previous;
        add(PERF_SUBMIT_INTERVAL,dt>UINT_MAX?UINT_MAX:(unsigned)dt,0);
    }
    previous=t;
}
void mcsm_perf_vram(unsigned free_bytes,int valid) {
    if(!mcsm_logging_enabled())return;
    atomic_store_explicit(&vram_free,free_bytes,memory_order_relaxed);
    atomic_store_explicit(&vram_ms,now_ms(),memory_order_relaxed);
    atomic_store_explicit(&vram_valid,valid!=0,memory_order_relaxed);
}
void mcsm_perf_renderer(unsigned width,unsigned height,unsigned total,unsigned free_bytes,int valid) {
    if(!mcsm_logging_enabled())return;
    atomic_store_explicit(&render_w,width,memory_order_relaxed);
    atomic_store_explicit(&render_h,height,memory_order_relaxed);
    atomic_store_explicit(&vram_total,total,memory_order_relaxed);
    mcsm_perf_vram(free_bytes,valid);
    atomic_store_explicit(&renderer_ready,1,memory_order_release);
}
void mcsm_perf_cache_result(int hit) {
    if(!mcsm_logging_enabled())return;
    atomic_fetch_add_explicit(hit?&cache_hits:&cache_misses,1,memory_order_relaxed);
}
void mcsm_perf_cache_event(McsmPerfCacheEvent event) {
    if(!mcsm_logging_enabled())return;
    atomic_fetch_add_explicit(&cache_events[event],1,memory_order_relaxed);
}
void mcsm_perf_cache_state(unsigned records,unsigned bytes,unsigned ram_bytes,int writable,int error) {
    if(!mcsm_logging_enabled())return;
    atomic_store_explicit(&cache_records,records,memory_order_relaxed);
    atomic_store_explicit(&cache_bytes,bytes,memory_order_relaxed);
    atomic_store_explicit(&cache_ram_bytes,ram_bytes,memory_order_relaxed);
    atomic_store_explicit(&cache_writable,(unsigned)writable,memory_order_relaxed);
    atomic_store_explicit(&cache_error,(unsigned)error,memory_order_relaxed);
}
/* ☠ THIS HAD NO format ATTRIBUTE, so -Wall checked nothing about any of the
 * ~60 telemetry lines below: a wrong specifier, a missing argument or a
 * surplus one all compiled clean in both builds. A surplus argument is how
 * this very function got called with nine values under seven specifiers while
 * adding request_bytes. With the attribute, gcc catches it at the call site. */
__attribute__((format(printf,4,5)))
static void line(char *buf,size_t cap,size_t *used,const char *fmt,...) {
    if(*used>=cap-1)return;
    va_list args;va_start(args,fmt);
    int n=vsnprintf(buf+*used,cap-*used,fmt,args);va_end(args);
    if(n>0)*used+=(size_t)n<cap-*used?(size_t)n:cap-*used-1;
}
void mcsm_perf_buffer_event(McsmPerfBufferEvent event) {
    if(!mcsm_logging_enabled())return;
    atomic_fetch_add_explicit(&buffer_events[event],1,memory_order_relaxed);
}
void mcsm_perf_buffer_pool(unsigned bytes) {
    if(!mcsm_logging_enabled())return;
    atomic_store_explicit(&buffer_pool_bytes,bytes,memory_order_relaxed);
}
void mcsm_perf_gc_queue(unsigned queued) {
    if(!mcsm_logging_enabled())return;
    unsigned old=atomic_load_explicit(&gc_max_queued,memory_order_relaxed);
    while(old<queued && !atomic_compare_exchange_weak_explicit(&gc_max_queued,&old,queued,
          memory_order_relaxed,memory_order_relaxed)){}
}
static int write_packet(const char *buf,size_t size) {
    static int reported_error;
    static SceUID fd=-1;
    /* Native writes have no stdio buffer to flush. Keep the handle across
     * packets: r183's reopen/append/close cost reached 35 ms every five seconds
     * while the same device was serving game assets. Startup writes finish
     * before the reporter starts, so there is only one writer at a time. */
    if(fd<0)fd=sceIoOpen(PERF_PATH,SCE_O_WRONLY|SCE_O_CREAT|SCE_O_APPEND,0666);
    int error=fd<0?fd:0;
    if(fd<0)goto failed;
    while(size) {
        int n=sceIoWrite(fd,buf,(unsigned)size);
        if(n<=0){error=n?n:-1;sceIoClose(fd);fd=-1;goto failed;}
        buf+=n;size-=(unsigned)n;
    }
    reported_error=0;return 1;
failed:
    if(error!=reported_error)l_error("PERFLOG: write failed for %s (0x%08X)",PERF_PATH,(unsigned)error);
    reported_error=error;return 0;
}
static int reporter(SceSize args,void *argp) {
    (void)args;(void)argp;
    char packet[8192];size_t used=0;
    const uint64_t boot=sceKernelGetSystemTimeWide();uint64_t previous=boot;
    unsigned last_calls[PERF_COUNT]={0},last_us[PERF_COUNT]={0},last_bytes[PERF_COUNT]={0};
    unsigned last_hits=0,last_misses=0,previous_write_us=0;
    unsigned last_tf=0,last_ts=0,last_ta=0,last_tc=0,last_tr=0,last_draws=0,last_vertices=0;
    line(packet,sizeof(packet),&used,"reporter=running priority=0x10000100 config=%ux%u cap=%u\n",
         configured_w,configured_h,configured_cap);
    line(packet,sizeof(packet),&used,"units=us; scopes overlap; window deltas approximate at concurrent boundaries; max_us=session maximum; window_max_us=recent maximum\n");
    line(packet,sizeof(packet),&used,"submit_interval measures CPU present submissions, not hardware scanout; busy/age_ms identify in-flight scopes\n");
    line(packet,sizeof(packet),&used,"timer/atomic instrumentation adds overhead; verbose loader tracing remains OFF\n");
#ifndef DEBUG_SOLOADER
    line(packet,sizeof(packet),&used,"buffer_upload records concurrent calls/bytes only; upload timing/busy fields are unavailable (zero); buffer_gpu_fence remains fully timed\n");
#endif
    line(packet,sizeof(packet),&used,"gc_queue_wait=r189 inline retirement time (no worker wait); bytes=queued pointers; GC_SESSION=cumulative actual retired objects\n");
    line(packet,sizeof(packet),&used,"UNIFORM_PACK_SESSION=cumulative packed-stage hits/misses, avoided GXM setters, bypassed stages; published once per frame\n");
    line(packet,sizeof(packet),&used,"AUDIO_IO_SESSION=cumulative; short=positive short transfers, recovered_full=callbacks filled after retry, corrected=native cursor corrections; full reads add no counters\n");
    write_packet(packet,used);
    for(;;) {
        sceKernelDelayThread(5000000);
        mcsm_lifecycle_wait_foreground();
        uint64_t t=sceKernelGetSystemTimeWide();unsigned ms=(unsigned)(t/1000);
        SceKernelFreeMemorySizeInfo mem={0};mem.size=sizeof(mem);
        int mem_rc=sceKernelGetFreeMemorySize(&mem);
        used=0;
        line(packet,sizeof(packet),&used,"\nPERF t_ms=%u window_ms=%u previous_write_us=%u clocks arm=%d gpu=%d bus=%d xbar=%d\n",
             (unsigned)((t-boot)/1000),(unsigned)((t-previous)/1000),previous_write_us,
             scePowerGetArmClockFrequency(),scePowerGetGpuClockFrequency(),
             scePowerGetBusClockFrequency(),scePowerGetGpuXbarClockFrequency());
        line(packet,sizeof(packet),&used,"MEM rc=%d user_kb=%d cdram_kb=%d phycont_kb=%d\n",
             mem_rc,mem.size_user/1024,mem.size_cdram/1024,mem.size_phycont/1024);
        if(atomic_load_explicit(&renderer_ready,memory_order_acquire)) {
            if(atomic_load_explicit(&vram_valid,memory_order_relaxed))
            line(packet,sizeof(packet),&used,"GPU res=%ux%u total_kb=%u observed_free_kb=%u observation_age_ms=%u\n",
                 atomic_load_explicit(&render_w,memory_order_relaxed),atomic_load_explicit(&render_h,memory_order_relaxed),
                 atomic_load_explicit(&vram_total,memory_order_relaxed)/1024,
                 atomic_load_explicit(&vram_free,memory_order_relaxed)/1024,
                 ms-atomic_load_explicit(&vram_ms,memory_order_relaxed));
            else line(packet,sizeof(packet),&used,"GPU res=%ux%u total_kb=%u observed_free_kb=unknown observation_age_ms=%u\n",
                 atomic_load_explicit(&render_w,memory_order_relaxed),atomic_load_explicit(&render_h,memory_order_relaxed),
                 atomic_load_explicit(&vram_total,memory_order_relaxed)/1024,
                 ms-atomic_load_explicit(&vram_ms,memory_order_relaxed));
        }
        for(unsigned i=0;i<PERF_COUNT;i++) {
            PerfStats *s=&stats[i];
            unsigned n=atomic_load_explicit(&s->calls,memory_order_relaxed);
            unsigned us=atomic_load_explicit(&s->total_us,memory_order_relaxed);
            unsigned bytes=atomic_load_explicit(&s->bytes,memory_order_relaxed);
            unsigned dn=n-last_calls[i],dt=us-last_us[i],db=bytes-last_bytes[i];
            unsigned busy=atomic_load_explicit(&s->busy,memory_order_relaxed);
            int age=(int)(ms-atomic_load_explicit(&s->started_ms,memory_order_relaxed));
            line(packet,sizeof(packet),&used,"%s calls=%u total_us=%u mean_us=%u max_us=%u bytes=%u busy=%u age_ms=%u window_max_us=%u\n",
                 names[i],dn,dt,dn?dt/dn:0,atomic_load_explicit(&s->max_us,memory_order_relaxed),db,busy,
                 busy && age>0?(unsigned)age:0,
                 atomic_exchange_explicit(&s->window_max_us,0,memory_order_relaxed));
            last_calls[i]=n;last_us[i]=us;last_bytes[i]=bytes;
        }
        unsigned hits=atomic_load_explicit(&cache_hits,memory_order_relaxed);
        unsigned misses=atomic_load_explicit(&cache_misses,memory_order_relaxed);
        line(packet,sizeof(packet),&used,"CACHE hits=%u misses=%u\n",hits-last_hits,misses-last_misses);
        line(packet,sizeof(packet),&used,"CACHE_STATE records=%u bytes=%u ram_bytes=%u writable=%u last_io_error=0x%08X\n",
             atomic_load_explicit(&cache_records,memory_order_relaxed),atomic_load_explicit(&cache_bytes,memory_order_relaxed),
             atomic_load_explicit(&cache_ram_bytes,memory_order_relaxed),atomic_load_explicit(&cache_writable,memory_order_relaxed),
             atomic_load_explicit(&cache_error,memory_order_relaxed));
        unsigned cache_write[7];mcsm_program_cache_write_snapshot(cache_write);
        unsigned starter[2];mcsm_program_cache_starter_snapshot(starter);
        unsigned saves[7];mcsm_save_io_snapshot(saves);
        line(packet,sizeof(packet),&used,"SAVE_IO_SESSION syncs=%u sync_failed=%u close_failed=%u rename_failed=%u short_writes=%u last_errno=%u max_sync_us=%u\n",
             saves[0],saves[1],saves[2],saves[3],saves[4],saves[5],saves[6]);
        line(packet,sizeof(packet),&used,"CACHE_STARTER_SESSION records=%u hits=%u\n",starter[0],starter[1]);
        line(packet,sizeof(packet),&used,"CACHE_WRITE_SESSION appended=%u duplicate=%u flushed=%u flush_failed=%u flush_error=0x%08X repaired_tails=%u dirty=%u\n",
             cache_write[0],cache_write[1],cache_write[2],cache_write[3],cache_write[4],cache_write[5],cache_write[6]);
        static const char *event_names[PERF_CACHE_EVENT_COUNT]={"ram_hit","disk_hit","legacy_hit","read_failed",
            "restored","rejected","compiled","keyless","saved","save_failed","no_binary"};
        line(packet,sizeof(packet),&used,"CACHE_SESSION lookup_hits=%u lookup_misses=%u",hits,misses);
        for(unsigned i=0;i<PERF_CACHE_EVENT_COUNT;i++)
            line(packet,sizeof(packet),&used," %s=%u",event_names[i],atomic_load_explicit(&cache_events[i],memory_order_relaxed));
        line(packet,sizeof(packet),&used,"\n");
        unsigned tf=atomic_load_explicit(&timing_frames,memory_order_relaxed);
        unsigned ts=atomic_load_explicit(&timing_step_us,memory_order_relaxed);
        unsigned ta=atomic_load_explicit(&timing_actual_us,memory_order_relaxed);
        unsigned tc=atomic_load_explicit(&timing_clamped,memory_order_relaxed);
        unsigned tr=atomic_load_explicit(&timing_repaired,memory_order_relaxed);
        line(packet,sizeof(packet),&used,"TIMING frames=%u step_us=%u actual_us=%u different=%u repaired=%u last_step_bits=%08X last_actual_bits=%08X scale_bits=%08X\n",
             tf-last_tf,ts-last_ts,ta-last_ta,tc-last_tc,tr-last_tr,
             atomic_load_explicit(&timing_step_bits,memory_order_relaxed),
             atomic_load_explicit(&timing_actual_bits,memory_order_relaxed),
             atomic_load_explicit(&timing_scale_bits,memory_order_relaxed));
        last_tf=tf;last_ts=ts;last_ta=ta;last_tc=tc;last_tr=tr;
        unsigned draws=atomic_load_explicit(&draw_calls,memory_order_relaxed);
        unsigned vertices=atomic_load_explicit(&draw_vertices,memory_order_relaxed);
        line(packet,sizeof(packet),&used,"DRAW calls=%u vertices=%u\n",draws-last_draws,vertices-last_vertices);
        last_draws=draws;last_vertices=vertices;
        line(packet,sizeof(packet),&used,"UNIFORM_PACK_SESSION hits=%u misses=%u avoided=%u bypass=%u\n",
             atomic_load_explicit(&uniform_pack_hits,memory_order_relaxed),
             atomic_load_explicit(&uniform_pack_misses,memory_order_relaxed),
             atomic_load_explicit(&uniform_pack_avoided,memory_order_relaxed),
             atomic_load_explicit(&uniform_pack_bypass,memory_order_relaxed));
        unsigned pack_detail[4];mcsm_uniform_pack_detail_snapshot(pack_detail);
        unsigned baseline[2];mcsm_uniform_baseline_snapshot(baseline);
        line(packet,sizeof(packet),&used,"UNIFORM_BASELINE_SESSION reused=%u copy_bytes_avoided=%u\n",baseline[0],baseline[1]);
        unsigned capture[2];mcsm_uniform_capture_snapshot(capture);
        line(packet,sizeof(packet),&used,"UNIFORM_CAPTURE_SESSION copies_avoided=%u bytes_avoided=%u\n",capture[0],capture[1]);
        line(packet,sizeof(packet),&used,"UNIFORM_DETAIL_SESSION partial=%u metadata_evict=%u payload_evict=%u cpu_bytes=%u\n",
             pack_detail[0],pack_detail[1],pack_detail[2],pack_detail[3]);
        extern void mcsm_audio_perf_snapshot(unsigned values[7]);
        unsigned audio[7];mcsm_audio_perf_snapshot(audio);
        line(packet,sizeof(packet),&used,"AUDIO_SESSION rate=%u grain=%u grains=%u mixer_failed=%u output_failed=%u late=%u worst_late_us=%u\n",
             audio[0],audio[1],audio[2],audio[3],audio[4],audio[5],audio[6]);
        extern void mcsm_animation_clock_snapshot(unsigned values[7]);
        unsigned policy[5];mcsm_audio_policy_snapshot(policy);
        line(packet,sizeof(packet),&used,"AUDIO_POLICY_SESSION installed=%u threshold_us=%u samples=%u overridden_samples=%u invalid=%u\n",
             policy[0],policy[1],policy[2],policy[3],policy[4]);
        unsigned heartbeat[7];mcsm_audio_heartbeat_snapshot(heartbeat);
        line(packet,sizeof(packet),&used,"AUDIO_WATCHDOG_SESSION paused_heartbeats=%u\n",mcsm_audio_watchdog_paused_heartbeats());
        line(packet,sizeof(packet),&used,"AUDIO_HEARTBEAT_SESSION installed=%u calls=%u frame_observed=%u startup=%u invalid=%u last_dispatch_us=%u max_dispatch_us=%u\n",
             heartbeat[0],heartbeat[1],heartbeat[2],heartbeat[3],heartbeat[4],heartbeat[5],heartbeat[6]);
        extern void mcsm_pose_sample_snapshot(unsigned values[5]);
        unsigned pose[5];mcsm_pose_sample_snapshot(pose);
        line(packet,sizeof(packet),&used,"POSE_SAMPLE_SESSION misses=%u ineligible=%u epoch_aborts=%u denied_bones=%u max_bones=%u\n",
             pose[0],pose[1],pose[2],pose[3],pose[4]);
        unsigned anim[7];mcsm_animation_clock_snapshot(anim);
        line(packet,sizeof(packet),&used,"ANIM_CLOCK_SESSION installed=%u edges=%u corrected=%u restored_ms=%u audio_paused_ms=%u read_conflicts=%u invalid=%u\n",
             anim[0],anim[1],anim[2],anim[3],anim[4],anim[5],anim[6]);
        extern void mcsm_animation_recovery_snapshot(unsigned values[2]);
        unsigned recovery[2];mcsm_animation_recovery_snapshot(recovery);
        line(packet,sizeof(packet),&used,"ANIM_RECOVERY_SESSION bounded=%u pending_ms=%u\n",recovery[0],recovery[1]);
        unsigned timer_now[TIMER_COUNTERS];mcsm_game_timer_snapshot(timer_now);
        static unsigned timer_last[5];
        line(packet,sizeof(packet),&used,"TIMER_WINDOW frames=%u wall_us=%u advanced_us=%u paused_us=%u pause_returned_us=%u\n",
             timer_now[TIMER_FRAMES]-timer_last[TIMER_FRAMES],timer_now[TIMER_WALL_US]-timer_last[TIMER_WALL_US],
             timer_now[TIMER_STEP_US]-timer_last[TIMER_STEP_US],timer_now[TIMER_PAUSE_US]-timer_last[TIMER_PAUSE_US],
             timer_now[TIMER_PAUSE_RETURNED_US]-timer_last[TIMER_PAUSE_RETURNED_US]);
        for (unsigned i=0;i<5;++i) timer_last[i]=timer_now[i];
        line(packet,sizeof(packet),&used,"TIMER_SESSION hitches=%u rebases=%u discontinuities=%u late_pause_holds=%u max_step_us=%u hitch_dropped_us=%u\n",
             timer_now[TIMER_HITCHES],timer_now[TIMER_REBASES],timer_now[TIMER_DISCONTINUITIES],
             timer_now[TIMER_HOLD_FRAMES],timer_now[TIMER_MAX_STEP_US],timer_now[TIMER_HITCH_DROPPED_US]);
        unsigned buffer_guard[4];mcsm_buffer_guard_snapshot(buffer_guard);
        line(packet,sizeof(packet),&used,"BUFFER_GUARD_SESSION rejected_copy=%u rejected_map=%u rejected_storage=%u allocation_failed=%u\n",
             buffer_guard[0],buffer_guard[1],buffer_guard[2],buffer_guard[3]);
        unsigned texture_conversion[3];mcsm_texture_conversion_snapshot(texture_conversion);
        line(packet,sizeof(packet),&used,"TEXTURE_CONVERT_SESSION fused_subupdates=%u avoided_temp_bytes=%u downsample_failed=%u\n",
             texture_conversion[0],texture_conversion[1],texture_conversion[2]);
        unsigned texture_safe[3];mcsm_texture_safety_snapshot(texture_safe);
        line(packet,sizeof(packet),&used,"TEXTURE_UPLOAD_SESSION rejected=%u fused_images=%u avoided_temp_bytes=%u\n",
             texture_safe[0],texture_safe[1],texture_safe[2]);
        unsigned texture_write[6];mcsm_texture_update_snapshot(texture_write);
        line(packet,sizeof(packet),&used,"TEXTURE_WRITE_SESSION installed=%u allocation_failed=%u\n",
             texture_write[0],texture_write[1]);
        line(packet,sizeof(packet),&used,"TEXTURE_MIP_SESSION installed=%u realloc_skipped=%u allocation_failed=%u dma_failed=%u\n",
             texture_write[2],texture_write[3],texture_write[4],texture_write[5]);
        unsigned texture_storage[2];mcsm_texture_storage_snapshot(texture_storage);
        unsigned scalar_state[3];mcsm_gxm_state_snapshot(scalar_state);
        line(packet,sizeof(packet),&used,"GXM_STATE_SESSION emitted=%u avoided=%u invalidations=%u\n",
             scalar_state[0],scalar_state[1],scalar_state[2]);
        line(packet,sizeof(packet),&used,"TEXTURE_STORAGE_SESSION installed=%u image_calls_skipped=%u\n",
             texture_storage[0],texture_storage[1]);
        unsigned cache_recovery[2];mcsm_program_cache_recovery_snapshot(cache_recovery);
        line(packet,sizeof(packet),&used,"CACHE_REOPEN_SESSION reopened=%u failed=%u\n",
             cache_recovery[0],cache_recovery[1]);
        extern void mcsm_pack_read_snapshot(unsigned values[9]);
        unsigned reads[9];mcsm_pack_read_snapshot(reads);
        extern void mcsm_pack_read_detail_snapshot(unsigned values[3]);
        unsigned detail[3];mcsm_pack_read_detail_snapshot(detail);
        line(packet,sizeof(packet),&used,"STREAM_READ_SESSION hits=%u fills=%u read_ahead=%u bypass=%u native_reads=%u native_bytes=%u hit_bytes=%u request_calls=%u request_bytes=%u\n",
             reads[0],reads[1],reads[2],reads[3],reads[4],reads[5],reads[6],reads[7],reads[8]);
        line(packet,sizeof(packet),&used,"STREAM_REUSE_SESSION overlap_reads=%u overlap_bytes=%u header_gap_reads=%u\n",
             detail[0],detail[1],detail[2]);
        unsigned async_read[4];mcsm_pack_read_async_snapshot(async_read);
        unsigned archive_read[4];mcsm_archive_read_snapshot(archive_read);
        line(packet,sizeof(packet),&used,"ARCHIVE_READ_SESSION hits=%u fills=%u delivered_bytes=%u bypass=%u\n",
             archive_read[0],archive_read[1],archive_read[2],archive_read[3]);
        line(packet,sizeof(packet),&used,"STREAM_AHEAD_SESSION queued=%u filled=%u used=%u skipped=%u\n",
             async_read[0],async_read[1],async_read[2],async_read[3]);
        extern void mcsm_data_recovery_snapshot(unsigned values[3]);
        unsigned recovery_io[3];mcsm_data_recovery_snapshot(recovery_io);
        line(packet,sizeof(packet),&used,"PACK_RECOVERY_SESSION read_errors=%u reopened=%u failed=%u\n",
             recovery_io[0],recovery_io[1],recovery_io[2]);
        unsigned life[4];mcsm_lifecycle_snapshot(life);
        line(packet,sizeof(packet),&used,"LIFECYCLE_SESSION pauses=%u resumes=%u background=%u flags=0x%08X\n",
             life[0],life[1],life[2],life[3]);
        unsigned audio_io[6];mcsm_fmod_file_io_snapshot(audio_io);
        line(packet,sizeof(packet),&used,"AUDIO_IO_SESSION installed=%u short=%u recovered_full=%u corrected=%u eof=%u errors=%u\n",
             audio_io[0],audio_io[1],audio_io[2],audio_io[3],audio_io[4],audio_io[5]);
        line(packet,sizeof(packet),&used,"ASSET_PROBE_SESSION probes=%u found=%u\n",
             atomic_load_explicit(&asset_probes,memory_order_relaxed),
             atomic_load_explicit(&asset_probes_found,memory_order_relaxed));
        line(packet,sizeof(packet),&used,"BUFFER_SESSION pool_bytes=%u gc_max_queued=%u",
             atomic_load_explicit(&buffer_pool_bytes,memory_order_relaxed),
             atomic_load_explicit(&gc_max_queued,memory_order_relaxed));
        static const char *buffer_names[PERF_VB_EVENT_COUNT]={"rotated","allocated","budget_denied",
            "size_denied","busy","alloc_failed","backoff","direct_vertices","cpu_refresh",
            "entry_fallback","entry_failed","cpu_reclaimed","heap_recovered","cold_reclaimed","gpu_completed","spares_shared","surplus_shared","surplus_scans",
            "mirror_hits","compares_skipped"};
        _Static_assert(PERF_VB_MIRROR_HIT+2u==PERF_VB_EVENT_COUNT,"buffer_names covers every event");
        for(unsigned i=0;i<PERF_VB_EVENT_COUNT;i++)
            line(packet,sizeof(packet),&used," %s=%u",buffer_names[i],atomic_load_explicit(&buffer_events[i],memory_order_relaxed));
        line(packet,sizeof(packet),&used,"\n");
        extern unsigned mcsm_gc_recovery_sleeps_avoided(void);
        extern unsigned mcsm_gc_duplicate_framebuffer_deletes(void);
        line(packet,sizeof(packet),&used,"GPU_LIFETIME_SESSION uniform_mode=native duplicate_fbo_deletes=%u\n",
             mcsm_gc_duplicate_framebuffer_deletes());
        unsigned completed[2];mcsm_gpu_completion_snapshot(completed);
        line(packet,sizeof(packet),&used,"GPU_COMPLETION_SESSION submitted=%u epochs=%u\n",completed[0],completed[1]);
        extern void mcsm_texture_mips_snapshot(unsigned values[6]);
        unsigned mips[6];mcsm_texture_mips_snapshot(mips);
        extern void mcsm_material_budget_snapshot(unsigned values[5]);
        unsigned materials[5];mcsm_material_budget_snapshot(materials);
        line(packet,sizeof(packet),&used,"MATERIAL_BUDGET_SESSION installed=%u selected=%u missing_bucket=%u missing_program=%u key_misses=%u\n",materials[0],materials[1],materials[2],materials[3],materials[4]);
        extern unsigned mcsm_gl_blend_identity_elisions(void);
        extern unsigned mcsm_post_dof_disabled(void);
        line(packet,sizeof(packet),&used,"POST_BUDGET_SESSION dof_disabled=%u\n",mcsm_post_dof_disabled());
        line(packet,sizeof(packet),&used,"OPAQUE_BLEND_SESSION identity_elisions=%u\n",mcsm_gl_blend_identity_elisions());
        line(packet,sizeof(packet),&used,"AUTHORED_MIPS_SESSION uploads=%u sequence_denied=%u used_denied=%u allocation_denied=%u extra_bytes=%u budget=%u\n",mips[0],mips[1],mips[2],mips[3],mips[4],mips[5]);
        unsigned jobs[4];mcsm_job_dispatch_snapshot(jobs);
        unsigned decode[5];mcsm_asset_decompress_snapshot(decode);
        line(packet,sizeof(packet),&used,"DECOMPRESS_SESSION installed=%u fast=%u native=%u rejected=%u busy=%u\n",
             decode[0],decode[1],decode[2],decode[3],decode[4]);
        line(packet,sizeof(packet),&used,"JOB_DISPATCH_SESSION installed=%u batches=%u kernel_calls_avoided=%u bulk_failures=%u available_cores=%d\n",
             jobs[0],jobs[1],jobs[2],jobs[3],mcsm_available_cpu_count());
        line(packet,sizeof(packet),&used,"GC_SESSION inline=%u freed=%u render_targets=%u empty=%u recovery_sleeps_avoided=%u\n",
             atomic_load_explicit(&gc_inline_calls,memory_order_relaxed),
             atomic_load_explicit(&gc_inline_freed,memory_order_relaxed),
             atomic_load_explicit(&gc_inline_targets,memory_order_relaxed),
             atomic_load_explicit(&gc_inline_empty,memory_order_relaxed),
             mcsm_gc_recovery_sleeps_avoided());
        last_hits=hits;last_misses=misses;previous=t;
        uint64_t w=sceKernelGetSystemTimeWide();write_packet(packet,used);
        previous_write_us=(unsigned)(sceKernelGetSystemTimeWide()-w);
    }
    return 0;
}
void mcsm_perf_start(void) {
    if(!mcsm_logging_enabled())return;
    static int attempted;if(attempted)return;attempted=1;
    const McsmCfg *cfg=mcsm_cfg();
    configured_w=cfg->render_w;configured_h=cfg->render_h;configured_cap=cfg->fps_cap;
    /* The user-created logging directory is the switch. Never recreate it. */
    /* r182 requested an illegal priority (device: 0x80028023). Use the same
     * SDK-documented priority as the existing boot/trophy worker. Write the
     * session header BEFORE creation, so failures no longer leave an empty file. */
    static const char header[]="\n=== r364 / 2.0 local; diagnostic timing session; reporter startup pending ==\n";
    if(!write_packet(header,sizeof(header)-1))return;
    SceUID thread=sceKernelCreateThread("mcsm_perf_log",reporter,0x10000100,0x10000,0,0,NULL);
    if(thread<0){l_error("PERFLOG: could not create reporter thread (0x%08X)",(unsigned)thread);return;}
    atomic_store_explicit(&enabled,1,memory_order_relaxed);
    int rc=sceKernelStartThread(thread,0,NULL);
    if(rc<0){
        atomic_store_explicit(&enabled,0,memory_order_relaxed);sceKernelDeleteThread(thread);
        l_error("PERFLOG: could not start reporter thread (0x%08X)",(unsigned)rc);
    } else {
        _log_print(LT_INFO,"PERFLOG: reporter started; %s (5-second summaries)",PERF_PATH);
    }
}
#endif /* Diagnostic instrumentation never enters production. */
