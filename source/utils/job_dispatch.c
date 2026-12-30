/* Preserve the engine's queues, priorities and dependency handling. Its
 * PlatformSemaphore::Post(n) loops through n Android imports and kernel calls
 * after SubmitBatch has already published every job and released its lock.
 * Vita's counted signal can publish those same n credits in one kernel call.
 * Install once before engine startup; never temporarily unhook worker code. */
#include "utils/job_dispatch.h"
#include "utils/logger.h"
#include "reimpl/pthr.h"
#include <psp2/kernel/threadmgr.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <kubridge/kubridge.h>

static atomic_uint installed;
#ifdef DEBUG_SOLOADER
static atomic_uint batches, avoided, failures;
#define JOB_STAT(counter,value) atomic_fetch_add_explicit(&(counter),(value),memory_order_relaxed)
#else
#define JOB_STAT(counter,value) ((void)0)
#endif
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "dispatch counters must not lock");

/* Generic jobs have an exact 88-byte native layout and deleting destructor.
 * Pool AsyncExecute/AfterSuccess allocations and D0's final delete call. Native
 * construction, enqueue, references, dependencies and destruction still run. */
static unsigned char generic_jobs[64][96] __attribute__((aligned(16)));
static atomic_uint generic_used[2];
static atomic_uint generic_oom;
static void *(*generic_native_new)(unsigned);
static void (*generic_native_delete)(void *);
extern uintptr_t so_alloc_arena(so_module *,uintptr_t,uintptr_t,size_t);

static void *generic_job_allocate(unsigned size) {
    if (size==88) {
        for (unsigned word=0;word<2;++word) {
            unsigned bits=atomic_load_explicit(&generic_used[word],memory_order_relaxed);
            for (unsigned tries=0;tries<8 && bits!=UINT32_MAX;++tries) {
                unsigned bit=(unsigned)__builtin_ctz(~bits),next=bits|(1u<<bit);
                if (atomic_compare_exchange_weak_explicit(&generic_used[word],&bits,next,
                    memory_order_acquire,memory_order_relaxed)) return generic_jobs[word*32u+bit];
            }
        }
    }
    return generic_native_new(size); /* bounded contention/full pool */
}
static void generic_job_delete(void *job) {
    uintptr_t offset=(uintptr_t)job-(uintptr_t)generic_jobs;
    if (offset<sizeof(generic_jobs) && offset%96u==0) {
        unsigned index=(unsigned)(offset/96u);
        /* Native D0 has already released every dependency before this publish. */
        atomic_fetch_and_explicit(&generic_used[index/32u],~(1u<<(index&31u)),memory_order_release);
        return;
    }
    generic_native_delete(job);
}
/* An empty native JobHandle is the failure result. Never construct or enqueue
 * address zero; do not invent synchronous callback execution on another thread. */
static unsigned generic_job_failed(void) {
    unsigned n=atomic_fetch_add_explicit(&generic_oom,1,memory_order_relaxed);
    if(n<8u)_log_print(LT_ERROR,"JOBPOOL: allocation failed; returning an empty job handle without construction/enqueue");
    return 0;
}
static int generic_job_fingerprint(so_module *m,uintptr_t p,unsigned n,uint32_t want) {
    if (!so_text_range_valid(m,p,n)) return 0;
    uint32_t h=2166136261u;
    for (unsigned i=0;i<n;++i) h=(h^((const unsigned char *)p)[i])*16777619u;
    return h==want;
}
void mcsm_job_pool_patch(so_module *m) {
    static unsigned active;
    if (!m || active) return;
    uintptr_t async=so_symbol(m,"_ZN12JobScheduler12AsyncExecuteEPFvPvP9JobThreadES0_NS_7JobTypeE14JobPriorityKeyi");
    uintptr_t after=so_symbol(m,"_ZN12JobScheduler17AsyncExecuteAfterERK13JobHandleBasePFvPvP9JobThreadES3_NS_7JobTypeE14JobPriorityKeyi");
    const char *success_name="_ZN12JobScheduler24AsyncExecuteAfterSuccessERK13JobHandleBasePFvPvP9JobThreadES3_NS_7JobTypeE14JobPriorityKeyi";
    uintptr_t success=so_symbol(m,success_name);
    uintptr_t destroy=so_symbol(m,"_ZN10GenericJobD0Ev");
    uintptr_t ctor=so_symbol(m,"_ZN10GenericJobC1Ev");
    uintptr_t alloc=so_symbol(m,"_Znwj"),release=so_symbol(m,"_ZdlPv");
    if (async-m->text_base!=0x56d478u || after-m->text_base!=0x56d52cu || success-m->text_base!=0x56d8ccu ||
        so_symbol_size(m,success_name)!=112u || destroy-m->text_base!=0x569a24u ||
        ctor-m->text_base!=0x569ac4u || alloc-m->text_base!=0xc7c8c4u ||
        release-m->text_base!=0xc7c9e4u ||
        !generic_job_fingerprint(m,async,192,0x07e2295fu) ||
        !generic_job_fingerprint(m,after,112,0xf1fb1779u) ||
        !generic_job_fingerprint(m,success,112,0xe1e79676u) ||
        !generic_job_fingerprint(m,destroy,160,0x9b2b16d1u) ||
        !generic_job_fingerprint(m,ctor,120,0x9a516521u) ||
        !so_text_range_valid(m,alloc,4) || !so_text_range_valid(m,release,4)) {
        _log_print(LT_WARN,"JOBPOOL: native layout mismatch; original allocation retained");return;
    }
    /* Success continuations retain their native caller counters, constructors,
     * dependency dispatch and failure behavior. Only their new(88) call changes;
     * returning an empty handle here would not finish those continuations. */
    uintptr_t sites[3]={async+0x20,success+0x24,destroy+0x38};
    uintptr_t entries[3];uint32_t branches[3];
    uintptr_t helpers[3]={(uintptr_t)generic_job_allocate,(uintptr_t)generic_job_allocate,(uintptr_t)generic_job_delete};
    for (unsigned i=0;i<3;++i) {
        entries[i]=so_alloc_arena(m,0,sites[i],8);
        intptr_t delta=(intptr_t)entries[i]-(intptr_t)sites[i]-8;
        if (!entries[i] || (entries[i]&3u) || delta < -33554432 || delta > 33554428) return;
        branches[i]=0xeb000000u|(((uint32_t)delta>>2)&0xffffffu);
    }
    uintptr_t guard_sites[2]={async+0x24u,after+0x28u},guards[2];
    uint32_t guard_branches[2];
    for(unsigned i=0;i<2;++i) {
        guards[i]=so_alloc_arena(m,0,guard_sites[i],44);
        intptr_t delta=(intptr_t)guards[i]-(intptr_t)guard_sites[i]-8;
        if(!guards[i] || (guards[i]&3u) || delta < -33554432 || delta > 33554428)return;
        guard_branches[i]=0xea000000u|(((uint32_t)delta>>2)&0xffffffu);
        const uint32_t code[]={0xe3500000u,0x1a000004u,0xe59fc018u,0xe12fff3cu,
            0xe5850000u,0xe1a00005u,i?0xe8bd8ff8u:0xe8bd87f0u,
            0xe1a04000u,0xe51ff004u,(uint32_t)(guard_sites[i]+4u),(uint32_t)(uintptr_t)generic_job_failed};
        kuKernelCpuUnrestrictedMemcpy((void *)guards[i],code,sizeof(code));
        kuKernelFlushCaches((void *)guards[i],sizeof(code));
    }
    generic_native_new=(void *)alloc;generic_native_delete=(void *)release;
    for (unsigned i=0;i<3;++i) {
        uint32_t code[2]={0xe51ff004u,(uint32_t)helpers[i]};
        kuKernelCpuUnrestrictedMemcpy((void *)entries[i],code,sizeof(code));
        kuKernelFlushCaches((void *)entries[i],sizeof(code));
    }
    for (unsigned i=0;i<3;++i) {
        kuKernelCpuUnrestrictedMemcpy((void *)sites[i],&branches[i],4);
        kuKernelFlushCaches((void *)sites[i],4);
    }
    for (unsigned i=0;i<2;++i) {
        kuKernelCpuUnrestrictedMemcpy((void *)guard_sites[i],&guard_branches[i],4);
        kuKernelFlushCaches((void *)guard_sites[i],4);
    }
    active=1;
    _log_print(LT_INFO,"JOBPOOL: 64 bounded native generic-job slots shared by AsyncExecute/AfterSuccess; native queues/references retained");
}

static void mcsm_job_post(void *self, int count) {
    if (count <= 0) return; /* native signed-count semantics */
    int *uid = *(int **)self; /* native PlatformSemaphore owns a sem_t pointer */
    if (count > 1) {
        if (sceKernelSignalSema(*uid, count) >= 0) {
            JOB_STAT(batches,1);
            JOB_STAT(avoided,(unsigned)count-1u);
            return;
        }
        /* A rejected counted signal contributes no credits. Preserve the old
         * individual attempts, including its partial progress on overflow. */
        JOB_STAT(failures,1);
    }
    do { (void)sem_post_soloader(uid); } while (--count > 0);
}

void mcsm_job_dispatch_snapshot(unsigned values[4]) {
    values[0] = atomic_load_explicit(&installed, memory_order_relaxed);
#ifdef DEBUG_SOLOADER
    values[1] = atomic_load_explicit(&batches, memory_order_relaxed);
    values[2] = atomic_load_explicit(&avoided, memory_order_relaxed);
    values[3] = atomic_load_explicit(&failures, memory_order_relaxed);
#else
    values[1]=values[2]=values[3]=0;
#endif
}

void mcsm_job_dispatch_patch(so_module *engine) {
    if (!engine || atomic_load_explicit(&installed, memory_order_relaxed)) return;
    const char *name = "_ZN17PlatformSemaphore4PostEi";
    const uintptr_t address = so_symbol(engine, name);
    static const uint32_t original[] = {
        0xe3510000,0xd12fff1e,0xe92d4070,0xe1a06000,0xe1a05001,0xe3a04000,
        0xe2844001,0xe5960000,0xebfec683,0xe1540005,0x1afffffa,0xe8bd8070
    };
    if (!address || address - engine->text_base != 0x58544cu ||
        !so_text_range_valid(engine,address,sizeof(original)) ||
        so_symbol_size(engine, name) != sizeof(original) ||
        memcmp((const void *)address, original, sizeof(original))) {
        _log_print(LT_WARN, "JOBDISPATCH: semaphore ABI mismatch; native posting retained");
        return;
    }
    (void)hook_addr(address, (uintptr_t)mcsm_job_post);
    atomic_store_explicit(&installed, 1, memory_order_relaxed);
    _log_print(LT_INFO, "JOBDISPATCH: counted worker wakeups; native queues and dependencies retained");
}
