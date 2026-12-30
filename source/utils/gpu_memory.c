#include "gpu_memory.h"
#include <stdint.h>
#include <stddef.h>

#ifndef USE_PVR_PSP2
#include <vitaGL.h>
#include <psp2/kernel/clib.h>
/* Read-only handles from the exact pinned archive. CMake exposes this metadata
 * in its build-local copy, just like the existing collector index. Never alter
 * a heap, allocation or native allocator through this array. The final ELF
 * regression binds its 20-byte symbol and the native query's 4-byte indexing. */
extern SceClibMspace mempool_mspace[5];
_Static_assert(VGL_MEM_VRAM==0 && VGL_MEM_RAM==1 && VGL_MEM_SLOW==2,
               "pinned mapped heap indices");
_Static_assert(sizeof(SceClibMspace)==4 && sizeof(mempool_mspace)==20,
               "pinned mapped heap handle array");
_Static_assert(sizeof(SceClibMspaceStats)==16 &&
               offsetof(SceClibMspaceStats,capacity)==0 &&
               offsetof(SceClibMspaceStats,current_in_use)==12,
               "pinned clib heap statistics layout");
#endif

int mcsm_gpu_memory_free(unsigned pool, size_t *free_bytes) {
    if(!free_bytes)return 0;
    *free_bytes=SIZE_MAX;
#ifndef USE_PVR_PSP2
    if(pool>2u)return 0;
    const size_t total=vglMemTotal(pool);
    const SceClibMspace heap=mempool_mspace[(unsigned)pool];
    if(!total && !heap) {*free_bytes=0;return 1;}
    if(!total || !heap)return 0;
    /* This API is void. Unsupported implementations can leave output wholly
     * untouched, so checking the driver's derived free value cannot detect
     * even plausible stale stack bytes. Initialize the actual output first. */
    SceClibMspaceStats stats={UINT32_MAX,UINT32_MAX,UINT32_MAX,UINT32_MAX};
    sceClibMspaceMallocStats(heap,&stats);
    if(!stats.capacity || stats.capacity==UINT32_MAX ||
       stats.current_in_use==UINT32_MAX || stats.capacity>total ||
       stats.current_in_use>stats.capacity)return 0;
    *free_bytes=(size_t)stats.capacity-stats.current_in_use;
    return 1;
#else
    (void)pool;
    return 0;
#endif
}

/* ---- room for the pictures the game draws into ------------------------------
 *
 * The game makes a new scene picture and depth picture for many scenes, after it
 * has loaded the scene's models and textures. Once those fill the video memory,
 * the new pictures ended up in main memory, and every pixel of every frame went
 * through it: the Episode 4 recap lost about 25 ms per frame while 32 MB of video
 * memory held textures nobody was looking at.
 *
 * So one spare block per kind is kept. It is given back right before a picture is
 * made. When an old picture is freed, its block becomes the new spare at once:
 * left to the heap, small textures would cut it up, and 20 MB free in small holes
 * do not hold a 4 MB picture. A picture that still landed in main memory moves
 * into the spare block later (targets_home in glutil.c). Everything else that does
 * not fit goes to the third pool, which nothing used before. */
#ifndef USE_PVR_PSP2
extern void *__real_vgl_memalign(size_t alignment, size_t size, vglMemType type);
extern void __real_vgl_free(void *ptr);
extern vglMemType vgl_mem_get_type_by_addr(void *);
extern size_t vgl_malloc_usable_size(void *);
static struct { void *block; size_t size; } spare[MCSM_TARGET_KINDS];
static int making, missing;

void mcsm_targets_start(unsigned width, unsigned height) {
    const size_t pixels=(size_t)((width+31u)&~31u)*((height+31u)&~31u);
    spare[MCSM_TARGET_COLOR].size=pixels*8u;  /* half-float colour */
    spare[MCSM_TARGET_DEPTH].size=pixels*4u;
    spare[MCSM_TARGET_STENCIL].size=pixels;
    for(unsigned i=0;i<MCSM_TARGET_KINDS;++i) {
        spare[i].block=__real_vgl_memalign(4096,spare[i].size,VGL_MEM_VRAM);
        if(!spare[i].block)++missing;
    }
}
void mcsm_target_begin(unsigned kind) {
    making=1;
    /* Stencil belongs to depth: both are allocated by one call. */
    for(unsigned i=kind;i<MCSM_TARGET_KINDS && (i==kind || kind==MCSM_TARGET_DEPTH);++i)
        if(spare[i].block) {__real_vgl_free(spare[i].block);spare[i].block=NULL;++missing;}
}
void mcsm_target_end(void) { making=0; }
int mcsm_target_spare(unsigned kind) { return spare[kind].block!=NULL; }
/* Once per frame on the GL thread: an empty place is filled while there is room. */
void mcsm_targets_frame(void) {
    static unsigned asked;
    if(!missing || ++asked%32u)return;
    for(unsigned i=0;i<MCSM_TARGET_KINDS;++i)
        if(!spare[i].block && spare[i].size && (spare[i].block=__real_vgl_memalign(4096,spare[i].size,VGL_MEM_VRAM)))--missing;
}
void *mcsm_target_take(unsigned kind, size_t size) {
    void *const block=spare[kind].block;
    if(!block || size>vgl_malloc_usable_size(block))return NULL;
    spare[kind].block=NULL;++missing;
    return block;
}
void __wrap_vgl_free(void *ptr) {
    if(missing && !making && ptr && vgl_mem_get_type_by_addr(ptr)==VGL_MEM_VRAM) {
        const size_t size=vgl_malloc_usable_size(ptr);
        for(unsigned i=0;i<MCSM_TARGET_KINDS;++i)
            if(!spare[i].block && spare[i].size && size>=spare[i].size && size<=spare[i].size+65536u) {
                spare[i].block=ptr;--missing;
                return;
            }
    }
    __real_vgl_free(ptr);
}
void *__wrap_vgl_memalign(size_t alignment, size_t size, vglMemType type) {
    void *block=__real_vgl_memalign(alignment,size,type);
    /* The caller goes on with main memory when this pool is full as well. */
    if(!block && type==VGL_MEM_VRAM && !making)block=__real_vgl_memalign(alignment,size,VGL_MEM_SLOW);
    return block;
}
#else
void mcsm_targets_start(unsigned width, unsigned height) { (void)width;(void)height; }
void mcsm_target_begin(unsigned kind) { (void)kind; }
void mcsm_target_end(void) {}
int mcsm_target_spare(unsigned kind) { (void)kind;return 0; }
void mcsm_targets_frame(void) {}
void *mcsm_target_take(unsigned kind, size_t size) { (void)kind;(void)size;return NULL; }
#endif
