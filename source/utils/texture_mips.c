#include "texture_mips.h"
#include "compressed_upload.h"
#include "gpu_memory.h"
#include <psp2/gxm.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdatomic.h>
#include "utils/logger.h"

#ifndef USE_PVR_PSP2
/* Exact pinned driver ABI; no private shader or GC ownership is changed. */
typedef struct {
    uint32_t last_frame;
    uint8_t status,mip_count,refs,faces,use_mips,dirty,overridden,pad;
    SceGxmTexture gxm;
    void *data,*palette,*write;
    uint32_t format;
    uint8_t min_filter,mag_filter,u,v,mip_filter,padding[3];
    uint32_t lod_bias;
} NativeTexture;
_Static_assert(sizeof(NativeTexture)==56 && offsetof(NativeTexture,data)==28 &&
               offsetof(NativeTexture,gxm)==12,"pinned texture layout");
extern unsigned char texture_slots[];
extern GLenum vgl_error;
extern void *vgl_memalign(size_t,size_t,vglMemType);
extern void vgl_free(void *);
#define MIP_SLOTS 16384u
#define MIP_BUDGET (16u*1024u*1024u)
#define MIP_RESERVE (48u*1024u*1024u)
typedef struct {
    void *data;
    uint32_t bytes,extra;
    uint16_t width,height,wanted;
    uint8_t expected,loaded;
} MipState;
static MipState states[MIP_SLOTS];
static struct {void *data;uint16_t width,height;} empty_images[MIP_SLOTS];
static uint16_t empty_levels[MIP_SLOTS];
static atomic_uint extra_bytes;
static atomic_uint uploads,denied,used_denied,allocation_denied;
extern uint32_t vgl_framecount;
extern int frame_purge_idx,frame_elem_purge_idx;
extern void *frame_purge_list[4][16384];

void mcsm_texture_empty_reset(GLuint id) {
    if(id && id<MIP_SLOTS) {empty_images[id].data=NULL;empty_levels[id]=0;}
}
void mcsm_texture_empty_level(GLuint id,unsigned level,int empty) {
    if(!id || id>=MIP_SLOTS || !level || level>12)return;
    const uint16_t bit=(uint16_t)(1u<<level);
    if(empty)empty_levels[id]|=bit;
    else empty_levels[id]&=(uint16_t)~bit;
}
int mcsm_texture_level_empty(GLuint id,unsigned level) {
    return id && id<MIP_SLOTS && level<13 && (empty_levels[id]&(1u<<level));
}
void mcsm_texture_levels_generated(GLuint id) {
    if(id && id<MIP_SLOTS)empty_levels[id]=0;
}
int mcsm_texture_empty_dimensions(GLuint id,unsigned *width,unsigned *height) {
    if(!id || id>=MIP_SLOTS)return 0;
    NativeTexture *tex=(NativeTexture *)(texture_slots+56u*id);
    if(tex->status!=2 || !empty_images[id].data || tex->data!=empty_images[id].data)return 0;
    if(width)*width=empty_images[id].width;
    if(height)*height=empty_images[id].height;
    return 1;
}
/* Empty level-zero images are legal but incomplete. GXM cannot encode a zero
 * dimension: native width-1 turns it into4096. Keep logical dimensions separate
 * and provide its specified black/opaque sample in a real one-texel descriptor.
 * Linear GXM storage still needs the minimum eight-pixel row (32 bytes).
 * This path is only for explicitly empty images, never failed authored uploads. */
static int texture_empty_define(GLuint id,int width,int height,int cube) {
    if(!id || id>=MIP_SLOTS) {vgl_error=GL_INVALID_OPERATION;return 0;}
    NativeTexture *tex=(NativeTexture *)(texture_slots+56u*id);
    if(!tex->status || width<0 || height<0 || width>4096 || height>4096 || (width && height)) {
        vgl_error=GL_INVALID_VALUE;return 0;
    }
    /* Six minimum eight-pixel rows also cover the small-cube face padding used
     * by the pinned driver. Every potential sampler address returns opaque black. */
    const unsigned bytes=cube?192u:32u;
    uint32_t *pixels=vgl_memalign(16,bytes,VGL_MEM_VRAM);
    if(!pixels)pixels=vgl_memalign(16,bytes,VGL_MEM_RAM);
    if(!pixels) {vgl_error=GL_OUT_OF_MEMORY;return 0;}
    for(unsigned i=0;i<bytes/4u;++i)pixels[i]=0xff000000u;
    SceGxmTexture candidate;
    int result=cube?sceGxmTextureInitCube(&candidate,pixels,SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR,1,1,1):
                    sceGxmTextureInitLinear(&candidate,pixels,SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR,1,1,1);
    if(result<0) {
        vgl_free(pixels);vgl_error=GL_INVALID_OPERATION;return 0;
    }
    void *old=tex->status==2?tex->data:NULL,*palette=tex->status==2?tex->palette:NULL;
    const int busy=tex->status==2 && vgl_framecount-tex->last_frame<=4u;
    const unsigned needed=!!old+!!palette;
    const unsigned bucket=(unsigned)frame_purge_idx,queued=(unsigned)frame_elem_purge_idx;
    if(busy && (bucket>=4 || queued>16384u || needed>16384u-queued)) {
        vgl_free(pixels);vgl_error=GL_OUT_OF_MEMORY;return 0;
    }
    if(busy) {
        unsigned next=queued;
        if(old)frame_purge_list[bucket][next++]=old;
        if(palette)frame_purge_list[bucket][next++]=palette;
        frame_elem_purge_idx=(int)next;
    } else {
        if(old)vgl_free(old);
        if(palette)vgl_free(palette);
    }
    mcsm_texture_mips_invalidate(id);
    empty_levels[id]=0;
    tex->gxm=candidate;tex->data=pixels;tex->palette=NULL;
    /* Native +36 records the internal format used by readback/conversion. */
    tex->write=(void *)(uintptr_t)GL_RGBA;
    tex->status=2;tex->mip_count=1;tex->faces=0;tex->use_mips=0;tex->last_frame=UINT32_MAX;
    empty_images[id].data=pixels;empty_images[id].width=(uint16_t)width;empty_images[id].height=(uint16_t)height;
    return 1;
}
int mcsm_texture_empty_define(GLuint id,int width,int height) {
    return texture_empty_define(id,width,height,0);
}
int mcsm_texture_empty_cube_define(GLuint id) {
    return texture_empty_define(id,0,0,1);
}
void mcsm_texture_depth_shadow(GLuint id,int width,int height) {
    if(!id || id>=MIP_SLOTS)return;
    NativeTexture *tex=(NativeTexture *)(texture_slots+56u*id);
    /* Depth lives in the shadow renderbuffer. Any earlier native color storage
     * retains its original lifetime/owner, but is no longer a legal color image
     * or subimage destination. Sampling depth remains unsupported by this ABI. */
    empty_images[id].data=tex->status==2?tex->data:NULL;
    empty_images[id].width=(uint16_t)width;empty_images[id].height=(uint16_t)height;
    empty_levels[id]=0;mcsm_texture_mips_invalidate(id);
}

static NativeTexture *native_texture(GLuint id) {
    if (!id || id>=MIP_SLOTS) return NULL;
    NativeTexture *tex=(NativeTexture *)(texture_slots+56u*id);
    if (tex->status!=2 || !tex->data || tex->refs || tex->overridden || tex->palette) return NULL;
    return tex;
}
static unsigned level_bytes(unsigned format,unsigned width,unsigned height) {
    const unsigned two=format&1u;
    if(width<(two?16u:8u)) width=two?16u:8u;
    if(height<8u) height=8u;
    return width*height/(two?4u:2u);
}
static unsigned full_levels(unsigned width,unsigned height) {
    unsigned n=1;while(width>1 || height>1){if(width>1)width>>=1;if(height>1)height>>=1;++n;}return n;
}
static void release_accounting(MipState *state) {
    if(state->extra<=atomic_load_explicit(&extra_bytes,memory_order_relaxed))
        atomic_fetch_sub_explicit(&extra_bytes,state->extra,memory_order_relaxed);
    state->extra=state->bytes=0;state->data=NULL;state->loaded=0;
}
void mcsm_texture_mips_invalidate(GLuint id) {
    if(!id || id>=MIP_SLOTS)return;
    MipState *state=&states[id];release_accounting(state);
    state->expected=0;state->width=state->height=0;
}
void mcsm_texture_mips_forget(GLuint id) {
    mcsm_texture_mips_invalidate(id);
    if(id && id<MIP_SLOTS)states[id].wanted=0;
    /* Native name deletion retains a texture while an FBO references it. */
    if(id && id<MIP_SLOTS && !((NativeTexture *)(texture_slots+56u*id))->refs)mcsm_texture_empty_reset(id);
}
void mcsm_texture_mips_base(GLuint id,GLenum format,int width,int height,int storage) {
    if(!id || id>=MIP_SLOTS)return;
    MipState *state=&states[id];unsigned expected=state->expected;
    if(storage || state->width!=width || state->height!=height)expected=0;
    release_accounting(state);state->width=(uint16_t)width;state->height=(uint16_t)height;
    state->expected=expected;state->loaded=0;
    if(format<0x8c00u || format>0x8c03u || width<128 || height<128 ||
       width>2048 || height>2048 || ((unsigned)width&((unsigned)width-1u)) ||
       ((unsigned)height&((unsigned)height-1u)))return;
    NativeTexture *tex=native_texture(id);if(!tex || tex->mip_count!=1)return;
    state->data=tex->data;state->bytes=level_bytes(format,width,height);
    if(!storage)state->loaded=1;
}
void mcsm_texture_mips_storage(GLuint id,GLenum target,int level,int width,int height,GLenum format) {
    if(target!=GL_TEXTURE_2D || !id || id>=MIP_SLOTS || level<1 || level>11 ||
       format<0x8c00u || format>0x8c03u)return;
    MipState *state=&states[id];if(!state->data || state->loaded)return;
    unsigned w=state->width>>(unsigned)level,h=state->height>>(unsigned)level;
    if(!w)w=1;
    if(!h)h=1;
    if((unsigned)width!=w || (unsigned)height!=h ||
       (unsigned)level>=full_levels(state->width,state->height))return;
    if(state->expected<(unsigned)level+1u)state->expected=(uint8_t)(level+1);
}
GLint mcsm_texture_mips_resolved(GLuint id,GLint fallback) {
    if(!id || id>=MIP_SLOTS)return fallback;
    const MipState *state=&states[id];NativeTexture *tex=native_texture(id);
    GLint requested=state->wanted?state->wanted:fallback;
    if(!tex || tex->data!=state->data || state->loaded<2 ||
       state->loaded!=state->expected || tex->mip_count!=state->loaded) {
        /* Incomplete chains still preserve authored nearest vs linear sampling.
         * Only remove the unavailable mip component, never smooth pixel art. */
        if(requested==0x2700 || requested==0x2702)return GL_NEAREST;
        if(requested==0x2701 || requested==0x2703)return GL_LINEAR;
    }
    return requested; /* complete chain: retain exact authored mip filter */
}
GLint mcsm_texture_mips_filter(GLuint id,GLenum target,GLenum pname,GLint requested) {
    if(target!=GL_TEXTURE_2D || pname!=GL_TEXTURE_MIN_FILTER || !id || id>=MIP_SLOTS)return requested;
    if(requested!=GL_NEAREST && requested!=GL_LINEAR &&
       (requested<0x2700 || requested>0x2703))return requested;
    states[id].wanted=(uint16_t)requested;
    return mcsm_texture_mips_resolved(id,requested);
}
void mcsm_texture_mips_upload(GLuint id,GLenum target,int level,int x,int y,int width,int height,GLenum format,int bytes,const void *data) {
    if(target!=GL_TEXTURE_2D || !id || id>=MIP_SLOTS || level<1 || level>11 ||
       format<0x8c00u || format>0x8c03u)return; /* other formats retain old fallback */
    MipState *state=&states[id];NativeTexture *tex=native_texture(id);
    if(!tex || !state->loaded || state->data!=tex->data || state->loaded!=tex->mip_count)return;
    static const SceGxmTextureFormat formats[]={SCE_GXM_TEXTURE_FORMAT_PVRT4BPP_1BGR,
        SCE_GXM_TEXTURE_FORMAT_PVRT2BPP_1BGR,SCE_GXM_TEXTURE_FORMAT_PVRT4BPP_ABGR,SCE_GXM_TEXTURE_FORMAT_PVRT2BPP_ABGR};
    unsigned w=state->width>>(unsigned)level,h=state->height>>(unsigned)level;
    if(!w)w=1;
    if(!h)h=1;
    if(x || y || !data || width!=(int)w || height!=(int)h ||
       !mcsm_compressed_upload_valid(format,width,height,0,bytes) ||
       sceGxmTextureGetFormat(&tex->gxm)!=formats[format-0x8c00u]) {vgl_error=GL_INVALID_VALUE;return;}
    if((unsigned)level!=state->loaded || (unsigned)level>=full_levels(state->width,state->height)) {
        atomic_fetch_add_explicit(&denied,1,memory_order_relaxed);return;
    }
    /* Never reallocate/write an allocation already referenced by a draw. The
     * exact pinned shader draw path stamps last_frame before binding textures.
     * Late/runtime mip updates retain the last valid pyramid/base fallback. */
    if(tex->last_frame!=UINT32_MAX) {
        atomic_fetch_add_explicit(&used_denied,1,memory_order_relaxed);return;
    }
    unsigned total=state->bytes+(unsigned)bytes;
    unsigned extra=total-level_bytes(format,state->width,state->height);
    unsigned owned=atomic_load_explicit(&extra_bytes,memory_order_relaxed);
    if(owned-state->extra+extra>MIP_BUDGET) {
        atomic_fetch_add_explicit(&allocation_denied,1,memory_order_relaxed);return;
    }
    void *replacement=NULL;
    /* Cold uploads only; raw mapped-heap allocation has no forced GC, GPU wait,
     * retry loop or sleep. Keep 48 MiB free in whichever heap supplies it. */
    const vglMemType heaps[]={VGL_MEM_VRAM,VGL_MEM_RAM};
    for(unsigned i=0;i<2 && !replacement;++i) {
        size_t available;
        if(mcsm_gpu_memory_free(heaps[i],&available) &&
           available>=MIP_RESERVE && total<=available-MIP_RESERVE)
            replacement=vgl_memalign(64,total,heaps[i]);
    }
    if(!replacement) {
        atomic_fetch_add_explicit(&allocation_denied,1,memory_order_relaxed);return;
    }
    memcpy(replacement,state->data,state->bytes);
    memcpy((unsigned char *)replacement+state->bytes,data,(unsigned)bytes);
    SceGxmTexture candidate=tex->gxm;
    if(sceGxmTextureSetData(&candidate,replacement)<0 ||
       sceGxmTextureSetMipmapCount(&candidate,(unsigned)level+1u)<0) {vgl_free(replacement);return;}
    /* Complete private replacement before publishing. Old data has never been
     * submitted; no GPU or collector queue can own it. No realloc(NULL) path. */
    void *old=tex->data;tex->gxm=candidate;tex->data=replacement;
    tex->mip_count=(uint8_t)(level+1);tex->last_frame=UINT32_MAX;
    atomic_store_explicit(&extra_bytes,owned-state->extra+extra,memory_order_relaxed);
    state->extra=extra;state->bytes=total;state->data=replacement;state->loaded=tex->mip_count;
    if(!state->expected)state->expected=(uint8_t)full_levels(state->width,state->height);
    vgl_free(old);
    atomic_fetch_add_explicit(&uploads,1,memory_order_relaxed);
    glTexParameteri(target,GL_TEXTURE_MIN_FILTER,mcsm_texture_mips_resolved(id,GL_LINEAR));
}
#ifdef DEBUG_SOLOADER
/* Which pictures fill the memory, where they live, and when they were last drawn. */
void mcsm_texture_memory_report(void) {
    extern vglMemType vgl_mem_get_type_by_addr(void *);
    extern size_t vgl_malloc_usable_size(void *);
    static struct { unsigned id, bytes, age; int heap; } top[24];
    unsigned kb[4][4]={{0}},number[4][4]={{0}},used=0;
    for(unsigned id=1;id<MIP_SLOTS;++id) {
        NativeTexture *tex=(NativeTexture *)(texture_slots+56u*id);
        if(tex->status!=2 || !tex->data)continue;
        int heap=(int)vgl_mem_get_type_by_addr(tex->data);
        if(heap<0 || heap>2)heap=3;
        const unsigned bytes=(unsigned)vgl_malloc_usable_size(tex->data);
        const unsigned age=tex->last_frame==UINT32_MAX?UINT32_MAX:vgl_framecount-tex->last_frame;
        const unsigned when=age<=30?0u:age<=600?1u:age!=UINT32_MAX?2u:3u;
        kb[heap][when]+=bytes/1024u;++number[heap][when];
        unsigned at=used<24?used++:24;
        if(at==24) {
            unsigned least=0;
            for(unsigned i=1;i<24;++i)if(top[i].bytes<top[least].bytes)least=i;
            if(top[least].bytes>=bytes)continue;
            at=least;
        }
        top[at].id=id;top[at].bytes=bytes;top[at].age=age;top[at].heap=heap;
    }
    static const char *const names[4]={"vram","ram","phycont","other"};
    for(unsigned h=0;h<4;++h)
        l_info("TEXMEM: %s now %uKB (%u), last 600 frames %uKB (%u), older %uKB (%u), never drawn %uKB (%u)",names[h],
               kb[h][0],number[h][0],kb[h][1],number[h][1],kb[h][2],number[h][2],kb[h][3],number[h][3]);
    for(unsigned i=0;i<used;++i) {
        NativeTexture *tex=(NativeTexture *)(texture_slots+56u*top[i].id);
        l_info("TEXMEM: #%u %uKB %s %ux%u format=%X mips=%u age=%d",top[i].id,top[i].bytes/1024u,names[top[i].heap],
               sceGxmTextureGetWidth(&tex->gxm),sceGxmTextureGetHeight(&tex->gxm),(unsigned)sceGxmTextureGetFormat(&tex->gxm),tex->mip_count,(int)top[i].age);
    }
}
#endif
void mcsm_texture_mips_snapshot(unsigned values[6]) {
    values[0]=atomic_load_explicit(&uploads,memory_order_relaxed);
    values[1]=atomic_load_explicit(&denied,memory_order_relaxed);
    values[2]=atomic_load_explicit(&used_denied,memory_order_relaxed);
    values[3]=atomic_load_explicit(&allocation_denied,memory_order_relaxed);
    values[4]=atomic_load_explicit(&extra_bytes,memory_order_relaxed);values[5]=MIP_BUDGET;
}
#else
int mcsm_texture_empty_define(GLuint id,int w,int h){(void)id;(void)w;(void)h;return 0;}
int mcsm_texture_empty_cube_define(GLuint id){(void)id;return 0;}
void mcsm_texture_depth_shadow(GLuint id,int w,int h){(void)id;(void)w;(void)h;}
int mcsm_texture_empty_dimensions(GLuint id,unsigned*w,unsigned*h){(void)id;(void)w;(void)h;return 0;}
void mcsm_texture_empty_reset(GLuint id){(void)id;}
void mcsm_texture_empty_level(GLuint id,unsigned l,int e){(void)id;(void)l;(void)e;}
int mcsm_texture_level_empty(GLuint id,unsigned l){(void)id;(void)l;return 0;}
void mcsm_texture_levels_generated(GLuint id){(void)id;}
void mcsm_texture_mips_forget(GLuint id){(void)id;}
void mcsm_texture_mips_invalidate(GLuint id){(void)id;}
void mcsm_texture_mips_base(GLuint id,GLenum f,int w,int h,int s){(void)id;(void)f;(void)w;(void)h;(void)s;}
void mcsm_texture_mips_storage(GLuint id,GLenum t,int l,int w,int h,GLenum f){(void)id;(void)t;(void)l;(void)w;(void)h;(void)f;}
void mcsm_texture_mips_upload(GLuint id,GLenum t,int l,int x,int y,int w,int h,GLenum f,int b,const void *d){(void)id;(void)t;(void)l;(void)x;(void)y;(void)w;(void)h;(void)f;(void)b;(void)d;}
GLint mcsm_texture_mips_filter(GLuint id,GLenum t,GLenum p,GLint r){(void)id;(void)t;(void)p;return r;}
GLint mcsm_texture_mips_resolved(GLuint id,GLint r){(void)id;return r;}
void mcsm_texture_mips_snapshot(unsigned values[6]){memset(values,0,6*sizeof(*values));}
#endif
