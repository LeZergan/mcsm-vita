/* Single GL producer/reaper, one IO consumer. No GPU memory or draw ownership. */
#include "program_writer.h"
#include "lifecycle.h"
#include <psp2/kernel/threadmgr.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define WRITE_SLOTS 16u
#define WRITE_BUDGET (256u * 1024u)
#define WRITE_MAX_BINARY (1024u * 1024u)
enum { WRITE_EMPTY, WRITE_READY, WRITE_DONE };
typedef struct { McsmProgramWrite record; atomic_uint state; } WriteSlot;
static WriteSlot slots[WRITE_SLOTS];
static unsigned produced, reaped, consumed, owned_bytes;
static int active;
static SceUID wake=-1;
static McsmProgramWriteFn write_record;
static McsmProgramFlushFn flush_records;
_Static_assert(ATOMIC_INT_LOCK_FREE==2,"shader queue publication must not block");

static int writer_main(SceSize args,void *argp) {
    (void)args;(void)argp;
    uint64_t last_flush=sceKernelGetSystemTimeWide();
    for (;;) {
        SceUInt timeout=5000000;
        (void)sceKernelWaitSema(wake,1,&timeout);
        mcsm_lifecycle_wait_foreground();
        unsigned done=0;
        for (;;) {
            WriteSlot *slot=&slots[consumed & (WRITE_SLOTS-1u)];
            if(atomic_load_explicit(&slot->state,memory_order_acquire)!=WRITE_READY)break;
            write_record(&slot->record);
            atomic_store_explicit(&slot->state,WRITE_DONE,memory_order_release);
            ++consumed;++done;
        }
        /* One wake credit per accepted record. Drain this batch's spare credits,
         * never a later producer's credit. A late signal is simply a harmless wake. */
        while(done>1u && sceKernelPollSema(wake,1)>=0)--done;
        uint64_t now=sceKernelGetSystemTimeWide();
        if(now-last_flush>=5000000u) {
            flush_records();last_flush=now;
        }
    }
    return 0;
}
int mcsm_program_writer_start(McsmProgramWriteFn write,McsmProgramFlushFn flush) {
    if(active)return 1;
    if(!write || !flush)return 0;
    wake=sceKernelCreateSema("mcsm_shader_write",0,0,0x7fffffff,NULL);
    if(wake<0)return 0;
    write_record=write;flush_records=flush;
    SceUID thread=sceKernelCreateThread("mcsm_cache_io",writer_main,0x10000100,0x10000,0,0,NULL);
    if(thread<0 || sceKernelStartThread(thread,0,NULL)<0) {
        if(thread>=0)sceKernelDeleteThread(thread);
        sceKernelDeleteSema(wake);wake=-1;return 0;
    }
    active=1;return 1;
}
int mcsm_program_writer_active(void) { return active; }
int mcsm_program_writer_enqueue(uint64_t key,uint32_t format,const void *data,uint32_t size) {
    if(!active || !key || !data || !size || size>WRITE_MAX_BINARY)return 0;
    /* Duplicate queued binaries need neither another copy nor another disk record.
     * Only this producer frees records, so worker completion cannot retire data. */
    for(unsigned n=produced;n!=reaped;) {
        const McsmProgramWrite *r=&slots[(--n)&(WRITE_SLOTS-1u)].record;
        if(r->key==key) {
            if(r->format==format && r->size==size && !memcmp(r->data,data,size))return 1;
            break; /* a newer value supersedes earlier equal values of the same key */
        }
    }
    /* A valid large driver binary must not be permanently excluded by the
     * ordinary queue budget. Admit one oversized record only to an empty
     * queue; it owns the queue until reaped. No extra resident reservation,
     * synchronous render-thread write, or unsigned budget underflow. */
    if(produced-reaped==WRITE_SLOTS ||
       (size>WRITE_BUDGET ? produced!=reaped :
        (owned_bytes>WRITE_BUDGET || size>WRITE_BUDGET-owned_bytes)))return 0;
    unsigned char *copy=malloc(size);if(!copy)return 0;
    memcpy(copy,data,size);
    WriteSlot *slot=&slots[produced&(WRITE_SLOTS-1u)];
    slot->record=(McsmProgramWrite){.key=key,.format=format,.size=size,.data=copy};
    owned_bytes+=size;++produced;
    atomic_store_explicit(&slot->state,WRITE_READY,memory_order_release);
    (void)sceKernelSignalSema(wake,1);
    return 1;
}
int mcsm_program_writer_pending(uint64_t key) {
    for(unsigned n=produced;n!=reaped;)
        if(slots[(--n)&(WRITE_SLOTS-1u)].record.key==key)return 1;
    return 0;
}
int mcsm_program_writer_lookup(uint64_t key,uint32_t *format,void **data,uint32_t *size) {
    for(unsigned n=produced;n!=reaped;) {
        const McsmProgramWrite *r=&slots[(--n)&(WRITE_SLOTS-1u)].record;
        if(r->key!=key)continue;
        void *copy=malloc(r->size);if(!copy)return -1;
        memcpy(copy,r->data,r->size);*format=r->format;*size=r->size;*data=copy;return 1;
    }
    return 0;
}
void mcsm_program_writer_reap(McsmProgramPublishFn publish) {
    while(reaped!=produced) {
        WriteSlot *slot=&slots[reaped&(WRITE_SLOTS-1u)];
        if(atomic_load_explicit(&slot->state,memory_order_acquire)!=WRITE_DONE)break;
        if(publish)publish(&slot->record);
        owned_bytes-=slot->record.size;free(slot->record.data);
        ++reaped;atomic_store_explicit(&slot->state,WRITE_EMPTY,memory_order_release);
    }
}
