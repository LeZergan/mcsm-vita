/* Boot-only producer/two-consumer verification. Each byte belongs to one pinned
 * SHA256 chunk, including the short last chunk. No sampled checks, source writes,
 * gameplay workers or persistent thread/heap ownership. */
#include "utils/obb_verify.h"
#include "utils/setup_screen.h"
#include "utils/dialog.h"
#include <psp2/io/fcntl.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/error.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/dmac5.h>
#include <sodium/crypto_hash_sha256.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <malloc.h>
#include <string.h>
#include "main_obb_hashes.h"

enum { SLOTS=3, WORKERS=2, IDLE_POLL_US=100000 };
typedef struct {
    unsigned char *data;
    unsigned size,index;
    SceUID done;
    atomic_int result;
    int busy; /* Producer only. */
} VerifySlot;
typedef struct {
    VerifySlot slots[SLOTS];
    SceUID ready,threads[WORKERS];
    unsigned started;
    atomic_uint next;
    atomic_int stop;
    atomic_int failure;
    atomic_int native_hash;
} VerifyQueue;

static void queue_failure(VerifyQueue *q,int error) {
    int expected=0;
    atomic_compare_exchange_strong_explicit(&q->failure,&expected,error,
        memory_order_release,memory_order_relaxed);
}

static int verify_chunk(VerifyQueue *q,VerifySlot *s) {
    unsigned char digest[32] __attribute__((aligned(64)));
    if(s->index>=MAIN_OBB_CHUNKS)return 0;
    /* User-mode SDK service, boot only. Success is accepted ONLY against the
     * pinned digest, including the partial final chunk. If the firmware rejects
     * this buffer/length or gives another result, rehash these same bytes with
     * libsodium and keep subsequent chunks on the software path this boot. */
    if(atomic_load_explicit(&q->native_hash,memory_order_relaxed)) {
        if(sceSblDmac5Sha256Digest(s->data,digest,s->size)>=0 &&
           !memcmp(digest,main_obb_hashes[s->index],sizeof(digest)))return 1;
        atomic_store_explicit(&q->native_hash,0,memory_order_relaxed);
    }
    return crypto_hash_sha256(digest,s->data,s->size)==0 &&
           !memcmp(digest,main_obb_hashes[s->index],sizeof(digest));
}

static int verify_worker(SceSize args,void *argp) {
    (void)args;VerifyQueue *q=*(VerifyQueue **)argp;
    for(;;) {
        if(atomic_load_explicit(&q->stop,memory_order_acquire) ||
           atomic_load_explicit(&q->failure,memory_order_acquire))return 0;
        /* Only idle waits have a polling interval. Hashing a large chunk has
         * no deadline; a lost wake cannot prevent this worker seeing stop. */
        SceUInt timeout=IDLE_POLL_US;
        int rc=sceKernelWaitSema(q->ready,1,&timeout);
        if(rc==(int)SCE_KERNEL_ERROR_WAIT_TIMEOUT)continue;
        if(rc<0){queue_failure(q,rc);return -1;}
        if(atomic_load_explicit(&q->stop,memory_order_acquire))return 0;
        unsigned ticket=atomic_fetch_add_explicit(&q->next,1,memory_order_relaxed);
        VerifySlot *s=&q->slots[ticket%SLOTS];
        int ok=atomic_load_explicit(&s->result,memory_order_acquire)==-1 &&
            verify_chunk(q,s);
        atomic_store_explicit(&s->result,ok,memory_order_release);
        rc=sceKernelSignalSema(s->done,1);
        if(rc<0){queue_failure(q,rc);return -1;}
    }
}
static int collect(VerifyQueue *q,VerifySlot *s) {
    if(atomic_load_explicit(&q->failure,memory_order_acquire))return -1;
    if(!s->busy)return 1;
    /* Owned semaphores are never cancelled or deleted until both workers join. */
    for(;;) {
        SceUInt timeout=IDLE_POLL_US;
        int rc=sceKernelWaitSema(s->done,1,&timeout);
        if(rc>=0)break;
        if(rc!=(int)SCE_KERNEL_ERROR_WAIT_TIMEOUT)queue_failure(q,rc);
        if(atomic_load_explicit(&q->failure,memory_order_acquire))return -1;
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
    }
    s->busy=0;
    return atomic_load_explicit(&s->result,memory_order_acquire)==1;
}
static int destroy_queue(VerifyQueue *q) {
    /* Stop before draining: an SDK error may have lost a job or completion
     * signal. In-flight hashes finish before joining, without a hash deadline. */
    atomic_store_explicit(&q->stop,1,memory_order_release);
    if(q->started) {
        int rc=sceKernelSignalSema(q->ready,(int)q->started);
        if(rc<0)queue_failure(q,rc); /* Idle polling still observes stop. */
    }
    for(unsigned i=0;i<WORKERS;i++)if(q->threads[i]>=0) {
        if(i<q->started) {
            int status=0;
            int rc=sceKernelWaitThreadEnd(q->threads[i],&status,NULL);
            /* Do not unwind the stack queue or release any worker-owned state
             * unless the SDK confirms exit. This loader-owned error is noreturn. */
            if(rc<0)fatal_loader_error("MAIN OBB CHECK COULD NOT STOP SAFELY.\nWORKER JOIN ERROR 0x%08X.\nCLOSE AND REOPEN THE GAME.\nYOUR FILES AND SAVES WERE KEPT.",(unsigned)rc);
            if(status<0)queue_failure(q,status);
        }
    }
    for(unsigned i=0;i<WORKERS;i++)if(q->threads[i]>=0) {
        int rc=sceKernelDeleteThread(q->threads[i]);
        if(rc<0)fatal_loader_error("MAIN OBB CHECK COULD NOT RELEASE A WORKER.\nTHREAD DELETE ERROR 0x%08X.\nCLOSE AND REOPEN THE GAME.",(unsigned)rc);
    }
    for(unsigned i=0;i<SLOTS;i++) {
        if(q->slots[i].done>=0) {
            int rc=sceKernelDeleteSema(q->slots[i].done);
            if(rc<0)fatal_loader_error("MAIN OBB CHECK COULD NOT RELEASE A SIGNAL.\nSEMAPHORE DELETE ERROR 0x%08X.\nCLOSE AND REOPEN THE GAME.",(unsigned)rc);
        }
        free(q->slots[i].data);
    }
    if(q->ready>=0) {
        int rc=sceKernelDeleteSema(q->ready);
        if(rc<0)fatal_loader_error("MAIN OBB CHECK COULD NOT RELEASE ITS QUEUE.\nSEMAPHORE DELETE ERROR 0x%08X.\nCLOSE AND REOPEN THE GAME.",(unsigned)rc);
    }
    return atomic_load_explicit(&q->failure,memory_order_acquire);
}
int mcsm_verify_main_obb(const char *path) {
    VerifyQueue q={0};q.ready=-1;
    for(unsigned i=0;i<WORKERS;i++)q.threads[i]=-1;
    for(unsigned i=0;i<SLOTS;i++)q.slots[i].done=-1;
    atomic_init(&q.next,0);atomic_init(&q.stop,0);atomic_init(&q.failure,0);atomic_init(&q.native_hash,1);
    int ret=-1;
    q.ready=sceKernelCreateSema("mcsm_obb_jobs",0,0,SLOTS,NULL);
    if(q.ready<0)goto finish;
    for(unsigned i=0;i<SLOTS;i++) {
        VerifySlot *s=&q.slots[i];atomic_init(&s->result,0);
        s->data=memalign(4096,MAIN_OBB_CHUNK_BYTES);
        s->done=sceKernelCreateSema("mcsm_obb_done",0,0,1,NULL);
        if(!s->data || s->done<0)goto finish;
    }
    for(unsigned i=0;i<WORKERS;i++) {
        q.threads[i]=sceKernelCreateThread("mcsm_obb_hash",verify_worker,0x10000100,0x10000,0,0x00070000,NULL);
        if(q.threads[i]<0)goto finish;
        VerifyQueue *ptr=&q;
        if(sceKernelStartThread(q.threads[i],sizeof(ptr),&ptr)<0)goto finish;
        q.started++;
    }
    SceUID fd=sceIoOpen(path,SCE_O_RDONLY,0);
    if(fd<0){ret=0;goto finish;}
    ret=1;unsigned submitted=0;
    mcsm_setup_progress("CHECKING MAIN OBB",0,MAIN_OBB_BYTES);
    for(unsigned index=0;index<MAIN_OBB_CHUNKS;index++) {
        VerifySlot *s=&q.slots[index%SLOTS];
        int collected=collect(&q,s);
        if(collected<=0){ret=collected;break;}
        unsigned offset=index*MAIN_OBB_CHUNK_BYTES;
        unsigned size=MAIN_OBB_BYTES-offset;
        if(size>MAIN_OBB_CHUNK_BYTES)size=MAIN_OBB_CHUNK_BYTES;
        unsigned read=0;
        while(read<size) {
            int got=sceIoRead(fd,s->data+read,size-read);
            if(got<=0 || (unsigned)got>size-read){ret=0;break;}
            read+=(unsigned)got;
        }
        if(!ret)break;
        s->size=size;s->index=index;
        atomic_store_explicit(&s->result,-1,memory_order_release);
        s->busy=1;submitted++;
        int signal_rc=sceKernelSignalSema(q.ready,1);
        if(signal_rc<0){queue_failure(&q,signal_rc);ret=-1;break;}
        /* Report only chunks whose hash has completed, not merely read bytes. */
        unsigned verified=index>=SLOTS?index-SLOTS+1:0;
        mcsm_setup_progress("CHECKING MAIN OBB",(uint64_t)verified*MAIN_OBB_CHUNK_BYTES,MAIN_OBB_BYTES);
    }
    for(unsigned i=0;ret==1 && i<SLOTS;i++)ret=collect(&q,&q.slots[i]);
    unsigned char extra;
    if(ret==1 && (submitted!=MAIN_OBB_CHUNKS || sceIoRead(fd,&extra,1)!=0))ret=0;
    if(sceIoClose(fd)<0)ret=0;
    if(ret==1)mcsm_setup_progress("CHECKING MAIN OBB",MAIN_OBB_BYTES,MAIN_OBB_BYTES);
finish:
    if(destroy_queue(&q)<0 && ret!=0)ret=-1;
    return ret;
}
