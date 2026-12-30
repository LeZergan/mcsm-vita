/* Retire the pinned vitaGL queues on the dispatching thread.
 *
 * r185 fixed the producer/worker index race by waiting for the worker to finish
 * after every request. That already made collection synchronous, but still paid
 * a worker wake-up and scheduling delay on every frame. Execute the same native
 * work here, at the same dispatch point, then return the one completion credit
 * that the native caller consumed. The native worker stays asleep.
 *
 * No earlier frees: use the driver's actual clean index (initially 1) and its
 * same four-list rotation, sentinel order, allocator, and render-target API.
 * CMake exposes that one private index in a metadata-only build-local archive.
 * Enqueue/collector index mutation remains serialized, as in r185. All native
 * dispatch sites are link-wrapped, including allocation recovery and teardown.
 */
#include "utils/texture_update.h"
#include "utils/gpu_memory.h"
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/gxm.h>
#include "utils/logger.h"
#include "utils/perf_trace.h"
#include "utils/texture_mips.h"
#include "utils/buffer_guard.h"
#include "utils/texture_guard.h"
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>
#include <vitaGL.h>

extern int __real_sceKernelSignalSema(SceUID sema, int count);
extern int __real_sceKernelDelayThread(SceUInt microseconds);
static atomic_uint recovery_sleeps_avoided;
static atomic_uint duplicate_framebuffer_deletes;
#ifndef USE_PVR_PSP2
extern SceUID gc_mutex[2];
extern int frame_purge_clean_idx, frame_purge_idx;
extern int frame_elem_purge_idx, frame_rt_purge_idx;
extern void *frame_purge_list[4][16384];
extern SceGxmRenderTarget *frame_rt_purge_list[4][128];
extern void vgl_free(void *pointer);
extern void *gpu_alloc_mapped_aligned_unsafe(size_t alignment, size_t size, int type);
extern unsigned char framebuffers[];
extern void __real_glDeleteFramebuffers(GLsizei, const GLuint *);
extern unsigned char renderbuffers[];
extern GLuint active_rb;
extern GLenum vgl_error;
extern void __real_glDeleteRenderbuffers(GLsizei, const GLuint *);
extern void initDepthStencilBuffer(int, int, SceGxmDepthStencilSurface *, int);
extern unsigned char *active_read_fb,*active_write_fb;
extern unsigned char *in_use_framebuffer;
extern unsigned char dirty_framebuffer;
extern unsigned char texture_slots[];
extern void __real_glBindFramebuffer(GLenum,GLuint);
extern void __real_glFramebufferRenderbuffer(GLenum,GLenum,GLenum,GLuint);
extern void __real_glFramebufferTexture2D(GLenum,GLenum,GLenum,GLuint,GLint);
static uint32_t framebuffer_formats[256];
/* One physical depth/stencil surface per native framebuffer. Keep its object
 * reference alive after name deletion, just as the driver does for textures. */
static GLuint framebuffer_rb[256];
static uint16_t renderbuffer_refs[256],renderbuffer_width[256],renderbuffer_height[256];
static GLenum framebuffer_status[256];
extern uint32_t vgl_framecount;
extern int8_t server_texture_unit;
extern unsigned char texture_units[];
extern void __real_glGenTextures(GLsizei,GLuint *);
extern void __real_glDeleteTextures(GLsizei,const GLuint *);
extern void __real_glBindTexture(GLenum,GLuint);
extern void __real_glActiveTexture(GLenum);
extern void __real_glClientActiveTexture(GLenum);
extern GLboolean __real_glIsTexture(GLuint);
static unsigned renderbuffer_deferred;
static uint32_t native_word(const unsigned char *p) {uint32_t n;memcpy(&n,p,4);return n;}
static int retirement_available(unsigned pixels,unsigned targets) {
    unsigned p=(unsigned)frame_elem_purge_idx,t=(unsigned)frame_rt_purge_idx;
    if((unsigned)frame_purge_idx>=4 || p>16384u || t>128u ||
       pixels>16384u-p || targets>128u-t) {vgl_error=GL_OUT_OF_MEMORY;return 0;}
    return 1;
}
static unsigned texture_retirement_cost(const unsigned char *tex) {
    return vgl_framecount-native_word(tex)<=4u?
        !!native_word(tex+28)+!!native_word(tex+32):0;
}
static void framebuffer_retirement_cost(const unsigned char *fb,unsigned *pixels,unsigned *targets) {
    if(!fb || !fb[0])return;
    *targets+=!!native_word(fb+4);
    uint32_t surface=native_word(fb+76);
    /* Reserve conservatively for both depth planes. Borrowed native surfaces
     * use fewer entries, but cannot consume more than these two pointers. */
    if(surface) {
        const unsigned char *s=(const unsigned char *)(uintptr_t)surface;
        *pixels+=!!native_word(s+4)+!!native_word(s+8);
    }
    uint32_t color=native_word(fb+100);
    if(color) {
        const unsigned char *tex=(const unsigned char *)(uintptr_t)color;
        if(tex[4]==2 && tex[6]==1 && tex[9])*pixels+=texture_retirement_cost(tex);
    }
}
int mcsm_texture_bind_valid(GLenum target,GLuint name) {
    if(target!=GL_TEXTURE_2D && target!=GL_TEXTURE_CUBE_MAP) {vgl_error=GL_INVALID_ENUM;return 0;}
    if(name>=16384u) {vgl_error=GL_INVALID_VALUE;return 0;}
    if((unsigned)(int)server_texture_unit>=16u || (name && texture_slots[name*56u+9u])) {
        vgl_error=GL_INVALID_OPERATION;return 0;
    }
    return 1;
}
int mcsm_texture_bound_valid(GLenum target) {
    unsigned slot;
    if(target==GL_TEXTURE_2D)slot=160;
    else if(target==GL_TEXTURE_CUBE_MAP ||
            (target>=GL_TEXTURE_CUBE_MAP_POSITIVE_X && target<=GL_TEXTURE_CUBE_MAP_NEGATIVE_Z))slot=168;
    else {vgl_error=GL_INVALID_ENUM;return 0;}
    if((unsigned)(int)server_texture_unit>=16u) {vgl_error=GL_INVALID_OPERATION;return 0;}
    GLuint name=native_word(texture_units+(unsigned)server_texture_unit*172u+slot);
    if(name>=16384u || (name && texture_slots[name*56u+9u])) {vgl_error=GL_INVALID_OPERATION;return 0;}
    return 1;
}
void __wrap_glActiveTexture(GLenum unit) {
    mcsm_texture_blank_forget();
    if(unit<GL_TEXTURE0 || unit>=GL_TEXTURE0+16u) {vgl_error=GL_INVALID_ENUM;return;}
    __real_glActiveTexture(unit);
}
int mcsm_texture_upload_valid(GLenum target) {
    if(!mcsm_texture_bound_valid(target))return 0;
    const unsigned binding=target==GL_TEXTURE_2D?160u:168u;
    const GLuint name=native_word(texture_units+(unsigned)server_texture_unit*172u+binding);
    const unsigned char *tex=texture_slots+name*56u;
    /* Both definition and a recently submitted subimage may replace storage.
     * Native allocation retires data/palette before the caller can see an error.
     * Reserve before that mutation; allocation recovery can only empty/rotate
     * these buckets. No early free or change to the four-frame lifetime. */
    /* Native cube uploads queue one private conversion shadow as well. */
    const unsigned shadow=target==GL_TEXTURE_2D?0u:1u;
    return retirement_available((tex[4]==2?texture_retirement_cost(tex):0u)+shadow,0);
}
void __wrap_glClientActiveTexture(GLenum unit) {
    if(unit<GL_TEXTURE0 || unit>=GL_TEXTURE0+16u) {vgl_error=GL_INVALID_ENUM;return;}
    __real_glClientActiveTexture(unit);
}
void __wrap_glBindTexture(GLenum target,GLuint name) {
    mcsm_texture_blank_forget();
    if(mcsm_texture_bind_valid(target,name))__real_glBindTexture(target,name);
}
GLboolean __wrap_glIsTexture(GLuint name) {
    return name && name<16384u && !texture_slots[name*56u+9u]?__real_glIsTexture(name):GL_FALSE;
}
void __wrap_glGenTextures(GLsizei n,GLuint *names) {
    if(n<0 || (n && !names)) {vgl_error=GL_INVALID_VALUE;return;}
    if(!n)return;
    if((unsigned)n>=16384u) {vgl_error=GL_OUT_OF_MEMORY;return;}
    unsigned available=0;
    for(unsigned i=1;i<16384u && available<(unsigned)n;++i)available+=!texture_slots[i*56u+4u];
    if(available<(unsigned)n) {memset(names,0,(unsigned)n*4u);vgl_error=GL_OUT_OF_MEMORY;return;}
    __real_glGenTextures(n,names);
    for(GLsizei i=0;i<n;++i)mcsm_texture_empty_reset(names[i]);
}
int mcsm_texture_delete_valid(GLsizei n,const GLuint *names) {
    if(n<0 || (n && !names)) {vgl_error=GL_INVALID_VALUE;return 0;}
    if(!n)return 1;
    unsigned pixels=0,targets=0;unsigned char seen[2048]={0};
    for(GLsizei i=0;i<n;++i) {
        GLuint name=names[i];if(!name || name>=16384u)continue;
        unsigned bit=1u<<(name&7u);if(seen[name>>3]&bit)continue;seen[name>>3]|=bit;
        const unsigned char *tex=texture_slots+56u*name;
        if(tex[4]!=2)continue;
        if(!tex[6])pixels+=texture_retirement_cost(tex);
        else if(tex[6]==1) {
            const unsigned char *fb=active_read_fb && native_word(active_read_fb+100)==(uint32_t)(uintptr_t)tex?
                active_read_fb:active_write_fb && native_word(active_write_fb+100)==(uint32_t)(uintptr_t)tex?active_write_fb:NULL;
            if(fb){pixels+=texture_retirement_cost(tex);framebuffer_retirement_cost(fb,&pixels,&targets);}
        }
    }
    return retirement_available(pixels,targets);
}
void __wrap_glDeleteTextures(GLsizei n,const GLuint *names) {
    mcsm_texture_blank_forget();
    if(mcsm_texture_delete_valid(n,names))__real_glDeleteTextures(n,names);
}
/* These are the exact formats mapped to a color surface by the pinned native
 * attachment routine. Its failure arm still installs a color reference with
 * default RGBA output, which is larger than compressed texture storage. */
static int framebuffer_format_renderable(uint32_t format) {
    switch (format) {
        case 0x00000000u: case 0x02000000u: case 0x02002000u:
        case 0x04000000u: case 0x04002000u: case 0x05001000u:
        case 0x0c000000u: case 0x0c001000u: case 0x1b002000u:
        case 0x98000000u: return 1;
        default: return 0;
    }
}
static void destroy_renderbuffer(unsigned char *);
static unsigned rb_index(const unsigned char *rb) { return (unsigned)(rb-renderbuffers)/28u; }
static void change_framebuffer_rb(unsigned index,GLuint id) {
    const GLuint old=framebuffer_rb[index];
    framebuffer_rb[index]=id;framebuffer_status[index]=0;
    if (old==id) return;
    if (id) ++renderbuffer_refs[rb_index((unsigned char *)(uintptr_t)id)];
    if (old) {
        unsigned char *rb=(unsigned char *)(uintptr_t)old;
        const unsigned i=rb_index(rb);
        if (renderbuffer_refs[i]) --renderbuffer_refs[i];
        if (!renderbuffer_refs[i] && rb[0]==2) destroy_renderbuffer(rb);
    }
}
static unsigned char *framebuffer_slot(GLuint id) {
    const uintptr_t offset=(uintptr_t)id-(uintptr_t)framebuffers;
    if (!id || offset>=256u*104u || offset%104u) return NULL;
    return framebuffers+offset;
}
static unsigned char *bound_framebuffer(GLenum target) {
    unsigned char *fb;
    if (target==GL_FRAMEBUFFER || target==GL_DRAW_FRAMEBUFFER) fb=active_write_fb;
    else if (target==GL_READ_FRAMEBUFFER) fb=active_read_fb;
    else { vgl_error=GL_INVALID_ENUM;return NULL; }
    if (!fb || !framebuffer_slot((GLuint)(uintptr_t)fb) || !fb[0]) {
        vgl_error=GL_INVALID_OPERATION;return NULL;
    }
    return fb;
}
void mcsm_framebuffer_texture_deleted(GLuint id) {
    if(!id || id>=16384u)return;
    const uint32_t pointer=(uint32_t)(uintptr_t)(texture_slots+id*56u);
    for(unsigned i=0;i<256;++i) {
        unsigned char *fb=framebuffers+i*104u;
        uint32_t color;memcpy(&color,fb+100,4);
        if(fb[0] && color==pointer)framebuffer_status[i]=0;
    }
}
void __wrap_glGenFramebuffers(GLsizei n,GLuint *ids) {
    if (n<0 || (n && !ids)) { vgl_error=GL_INVALID_VALUE;return; }
    if (!n) return;
    unsigned available=0;
    for (unsigned i=0;i<256;++i) available+=!framebuffers[i*104u];
    if ((unsigned)n>available) {
        for (GLsizei i=0;i<n;++i) ids[i]=0;
        vgl_error=GL_OUT_OF_MEMORY;return;
    }
    GLsizei created=0;
    for (unsigned i=0;created<n;++i) {
        unsigned char *fb=framebuffers+i*104u;
        if (fb[0]) continue;
        memset(fb,0,104);fb[0]=1;framebuffer_formats[i]=0;
        framebuffer_rb[i]=0;framebuffer_status[i]=0;
        ids[created++]=(GLuint)(uintptr_t)fb;
    }
}
void __wrap_glBindFramebuffer(GLenum target,GLuint id) {
    if (target!=GL_FRAMEBUFFER && target!=GL_DRAW_FRAMEBUFFER && target!=GL_READ_FRAMEBUFFER) {
        vgl_error=GL_INVALID_ENUM;return;
    }
    unsigned char *fb=framebuffer_slot(id);
    if (id && (!fb || !fb[0])) { vgl_error=GL_INVALID_OPERATION;return; }
    __real_glBindFramebuffer(target,id);
}

/* The pinned driver has 256 permanent 28-byte renderbuffer slots: active at
 * +0, inline GXM surface at +4, and its ownership pointer at +24. Native delete
 * queues the surface allocations but leaves that pointer and the pixels intact.
 * Native generation only sets active: delete/reuse/delete therefore queues the
 * prior owner's memory again. Invalid native Storage also queues old memory
 * BEFORE checking format, then retains that same ownership. */
static unsigned char *renderbuffer_slot(GLuint id) {
    const uintptr_t offset = (uintptr_t)id - (uintptr_t)renderbuffers;
    if (!id || offset >= 256u * 28u || offset % 28u) return NULL;
    return renderbuffers + offset;
}
void __wrap_glGenRenderbuffers(GLsizei n, GLuint *ids) {
    if (n < 0 || (n && !ids)) { vgl_error=GL_INVALID_VALUE; return; }
    if (!n) return;
    unsigned available=0;
    for (unsigned i=0;i<256;++i) available+=!renderbuffers[i*28u];
    if ((unsigned)n>available) {
        for (GLsizei i=0;i<n;++i) ids[i]=0;
        vgl_error=GL_OUT_OF_MEMORY; return;
    }
    GLsizei created=0;
    for (unsigned i=0;created<n;++i) {
        unsigned char *rb=renderbuffers+i*28u;
        if (rb[0]) continue;
        memset(rb,0,28);rb[0]=1;
        renderbuffer_refs[i]=renderbuffer_width[i]=renderbuffer_height[i]=0;
        ids[created++]=(GLuint)(uintptr_t)rb;
    }
}
static void destroy_renderbuffer(unsigned char *rb) {
    unsigned needed=!!native_word(rb+8)+!!native_word(rb+12);
    GLenum old_error=vgl_error;
    if(!retirement_available(needed,0)) {
        rb[0]=2;renderbuffer_deferred=1;vgl_error=old_error;return;
    }
    const GLuint id=(GLuint)(uintptr_t)rb;
    __real_glDeleteRenderbuffers(1,&id);
    memset(rb,0,28);
    const unsigned i=rb_index(rb);
    renderbuffer_refs[i]=renderbuffer_width[i]=renderbuffer_height[i]=0;
}
void __wrap_glDeleteRenderbuffers(GLsizei n, const GLuint *ids) {
    if (n < 0 || (n && !ids)) { vgl_error=GL_INVALID_VALUE; return; }
    while (n>0) {
        const GLuint id=ids[--n];
        unsigned char *rb=renderbuffer_slot(id);
        if (!rb || rb[0]!=1) continue;
        /* Deletion removes the public name/binding. Unbound FBO references
         * retain the actual surface and slot; it cannot be recycled underneath
         * them. Bound read/draw FBOs are detached as in the native API. */
        if (active_rb==id) active_rb=0;
        unsigned char *bound[2]={active_read_fb,active_write_fb};
        for (unsigned j=0;j<2;++j) {
            unsigned char *fb=bound[j];
            if (!fb || !framebuffer_slot((GLuint)(uintptr_t)fb) || !fb[0] || (j && fb==bound[0])) continue;
            const unsigned f=(unsigned)(fb-framebuffers)/104u;
            if (f<256 && framebuffer_rb[f]==id) {
                __real_glFramebufferRenderbuffer(j?GL_DRAW_FRAMEBUFFER:GL_READ_FRAMEBUFFER,
                    GL_DEPTH_ATTACHMENT,GL_RENDERBUFFER,0);
                change_framebuffer_rb(f,0);
            }
        }
        if (renderbuffer_refs[rb_index(rb)]) rb[0]=2;
        else destroy_renderbuffer(rb);
    }
}
void __wrap_glBindRenderbuffer(GLenum target, GLuint id) {
    if (target!=GL_RENDERBUFFER) { vgl_error=GL_INVALID_ENUM;return; }
    unsigned char *rb=renderbuffer_slot(id);
    if (id && (!rb || rb[0]!=1)) { vgl_error=GL_INVALID_OPERATION;return; }
    active_rb=id;
}
GLboolean __wrap_glIsRenderbuffer(GLuint id) {
    unsigned char *rb=renderbuffer_slot(id);
    return rb && rb[0]==1 ? GL_TRUE : GL_FALSE;
}
void __wrap_glFramebufferRenderbuffer(GLenum target,GLenum attachment,GLenum rbtarget,GLuint id) {
    unsigned char *fb=bound_framebuffer(target);
    if (!fb) return;
    if (attachment!=GL_DEPTH_ATTACHMENT && attachment!=GL_STENCIL_ATTACHMENT && attachment!=0x821a) {
        vgl_error=GL_INVALID_ENUM;return;
    }
    if (rbtarget!=GL_RENDERBUFFER) { vgl_error=GL_INVALID_ENUM;return; }
    unsigned char *rb=renderbuffer_slot(id);
    if (id && (!rb || rb[0]!=1)) { vgl_error=GL_INVALID_OPERATION;return; }
    /* Native checks attachment only AFTER retiring its owned depth pixels. */
    unsigned pixels=0,targets=0;framebuffer_retirement_cost(fb,&pixels,&targets);
    if(!retirement_available(pixels,targets))return;
    __real_glFramebufferRenderbuffer(target,attachment,rbtarget,id);
    change_framebuffer_rb((unsigned)(fb-framebuffers)/104u,id);
}
void __wrap_glFramebufferTexture2D(GLenum target,GLenum attachment,GLenum textarget,GLuint id,GLint level) {
    mcsm_texture_blank_forget();
    unsigned char *fb=bound_framebuffer(target);
    if (!fb) return;
    if (attachment!=GL_COLOR_ATTACHMENT0 || (textarget!=GL_TEXTURE_2D &&
        (textarget<GL_TEXTURE_CUBE_MAP_POSITIVE_X || textarget>GL_TEXTURE_CUBE_MAP_NEGATIVE_Z))) {
        vgl_error=GL_INVALID_ENUM;return;
    }
    if (level<0) { vgl_error=GL_INVALID_VALUE;return; }
    unsigned char *tex=NULL;
    if (id) {
        if (id>=16384u) { vgl_error=GL_INVALID_OPERATION;return; }
        tex=texture_slots+id*56u;
        if (!tex[4] || tex[9]) { vgl_error=GL_INVALID_OPERATION;return; }
        uint32_t prior;memcpy(&prior,fb+100,4);
        if (tex[6]==255 && prior!=(uint32_t)(uintptr_t)tex) {
            vgl_error=GL_OUT_OF_MEMORY;return; /* pinned eight-bit ref counter */
        }
    }
    unsigned pixels=0,targets=0;framebuffer_retirement_cost(fb,&pixels,&targets);
    if(!retirement_available(pixels,targets))return;
    __real_glFramebufferTexture2D(target,attachment,textarget,id,level);
    framebuffer_formats[(fb-framebuffers)/104]=tex?sceGxmTextureGetFormat((SceGxmTexture *)(tex+12)):0;
    framebuffer_status[(fb-framebuffers)/104]=0;
}

/* Redefinition/streaming relocation changes the texture's data, but the pinned
 * driver leaves every attached framebuffer's cached color surface at the OLD
 * pointer. Rebuild those surfaces through its own attachment routine before
 * another draw can write into retired/reused heap memory. Ordinary textures
 * have refs==0 and return immediately; unchanged subimages do no reattachment.
 * No per-draw scan, new GPU fence, allocator or retirement policy. */
/* The picture a live framebuffer draws into, or NULL. */
unsigned char *mcsm_framebuffer_picture(unsigned index) {
    const unsigned char *fb=framebuffers+index*104u;
    uint32_t reference;
    if (index>=256u || !fb[0]) return NULL;
    memcpy(&reference,fb+100,4);
    const uintptr_t offset=(uintptr_t)reference-(uintptr_t)texture_slots;
    return reference && offset<16384u*56u && !(offset%56u) ? texture_slots+offset : NULL;
}
GLenum mcsm_framebuffer_texture_changed(GLuint id) {
    if (!id || id>=16384u) return GL_NO_ERROR;
    unsigned char *tex=texture_slots+id*56u;
    if (tex[4]!=2 || !tex[6]) return GL_NO_ERROR;
    SceGxmTexture *gxm=(SceGxmTexture *)(tex+12);
    const uint32_t data=(uint32_t)(uintptr_t)sceGxmTextureGetData(gxm);
    const uint32_t width=sceGxmTextureGetWidth(gxm),height=sceGxmTextureGetHeight(gxm);
    const uint32_t format=sceGxmTextureGetFormat(gxm);
    uint32_t write;memcpy(&write,tex+36,4);
    unsigned char *read=active_read_fb,*draw=active_write_fb;
    const GLenum prior_error=vgl_error;vgl_error=GL_NO_ERROR;
    const unsigned char pending_delete=tex[9];
    for (unsigned i=0;i<256;++i) {
        unsigned char *fb=framebuffers+i*104u;
        uint32_t reference,w,h,pixels,cached_write;
        if (!fb[0]) continue;
        memcpy(&reference,fb+100,4);
        if (reference!=(uint32_t)(uintptr_t)tex) continue;
        framebuffer_status[i]=0;
        memcpy(&w,fb+80,4);memcpy(&h,fb+84,4);memcpy(&pixels,fb+92,4);memcpy(&cached_write,fb+96,4);
        if (w==width && h==height && pixels==data && cached_write==write && framebuffer_formats[i]==format) continue;
        if (w==width && h==height && framebuffer_formats[i]==format &&
            sceGxmColorSurfaceSetData((SceGxmColorSurface *)(fb+8),(void *)(uintptr_t)data)>=0) {
            /* Relocation alone keeps the same render target and depth contents.
             * Mirror native attachment's scene reset marker for an active scene. */
            memcpy(fb+92,&data,4);memcpy(fb+96,&write,4);
            if (in_use_framebuffer==fb) dirty_framebuffer=1;
            continue;
        }
        /* Refresh the SAME surviving reference. Decrement/reincrement must
         * not interpret pending deletion as the last reference being removed. */
        tex[9]=0;active_write_fb=fb;
        __real_glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,id,0);
        tex[9]=pending_delete;framebuffer_formats[i]=format;
    }
    active_read_fb=read;active_write_fb=draw;
    const GLenum error=vgl_error;vgl_error=prior_error;
    return error;
}
void __wrap_glRenderbufferStorage(GLenum target, GLenum format, GLsizei w, GLsizei h) {
    if (target!=GL_RENDERBUFFER) { vgl_error=GL_INVALID_ENUM;return; }
    unsigned char *rb=renderbuffer_slot(active_rb);
    if (!rb || rb[0]!=1) { vgl_error=GL_INVALID_OPERATION;return; }
    if (w<0 || h<0 || w>4096 || h>4096) { vgl_error=GL_INVALID_VALUE;return; }
    int stencil=0;
    switch (format) {
        case 0x84f9 /* GL_DEPTH_STENCIL */: case GL_DEPTH24_STENCIL8:
        case 0x8dac: stencil=1;break;
        case GL_DEPTH_COMPONENT: case GL_DEPTH_COMPONENT16: case GL_DEPTH_COMPONENT24:
        case GL_DEPTH_COMPONENT32: case 0x8dab: break;
        default: vgl_error=GL_INVALID_ENUM;return;
    }
    _Static_assert(sizeof(SceGxmDepthStencilSurface)==20,"pinned depth surface ABI");
    SceGxmDepthStencilSurface candidate={0};
    /* Allocate off to the side: exhaustion must leave the old attachment live.
     * These new pixels have never been submitted, so failed candidates can be
     * freed directly. Native allocation recovery can rotate the queues here. */
    if (w && h) {
        mcsm_target_begin(MCSM_TARGET_DEPTH);
        initDepthStencilBuffer(w,h,&candidate,stencil);
        mcsm_target_end();
    }
    uint32_t fresh[5];memcpy(fresh,&candidate,sizeof(fresh));
    if (w && h && (!fresh[1] || (stencil && !fresh[2]))) {
        if (fresh[1]) vgl_free((void *)(uintptr_t)fresh[1]);
        if (fresh[2]) vgl_free((void *)(uintptr_t)fresh[2]);
        vgl_error=GL_OUT_OF_MEMORY;return;
    }
    uint32_t old[5];memcpy(old,rb+4,sizeof(old));
    const unsigned needed=!!old[1]+!!old[2];
    const unsigned producer=(unsigned)frame_purge_idx, queued=(unsigned)frame_elem_purge_idx;
    if (producer>=4 || queued>16384u || needed>16384u-queued) {
        if (fresh[1]) vgl_free((void *)(uintptr_t)fresh[1]);
        if (fresh[2]) vgl_free((void *)(uintptr_t)fresh[2]);
        vgl_error=GL_OUT_OF_MEMORY;return;
    }
    unsigned next=queued;
    if (old[1]) frame_purge_list[producer][next++]=(void *)(uintptr_t)old[1];
    if (old[2]) frame_purge_list[producer][next++]=(void *)(uintptr_t)old[2];
    frame_elem_purge_idx=(int)next;
    memcpy(rb+4,&candidate,sizeof(candidate));
    const uint32_t surface=w && h ? (uint32_t)(uintptr_t)(rb+4) : 0;
    memcpy(rb+24,&surface,4);
    const unsigned index=rb_index(rb);
    renderbuffer_width[index]=(uint16_t)w;renderbuffer_height[index]=(uint16_t)h;
    for (unsigned i=0;i<256;++i) if (framebuffer_rb[i]==active_rb) framebuffer_status[i]=0;
}

static GLenum framebuffer_completeness(unsigned char *fb) {
    if (!fb) return GL_FRAMEBUFFER_COMPLETE; /* native display framebuffer */
    if (!framebuffer_slot((GLuint)(uintptr_t)fb) || !fb[0]) return 0x8cd6;
    const unsigned index=(unsigned)(fb-framebuffers)/104u;
    if (framebuffer_status[index]) return framebuffer_status[index];
    uint32_t color;memcpy(&color,fb+100,4);
    GLenum status=GL_FRAMEBUFFER_COMPLETE;
    if (!color) status=0x8cd7; /* missing attachment */
    else {
        const uintptr_t offset=(uintptr_t)color-(uintptr_t)texture_slots;
        unsigned char *tex=(unsigned char *)(uintptr_t)color;
        uint32_t pixels;memcpy(&pixels,fb+92,4);
        if (offset>=16384u*56u || offset%56u || tex[4]!=2 || !pixels) status=0x8cd6;
        else if (mcsm_texture_empty_dimensions((GLuint)(offset/56u),NULL,NULL)) status=0x8cd6;
        else if (!framebuffer_format_renderable(framebuffer_formats[index])) status=0x8cdd;
        else {
            uint32_t texture_pixels;memcpy(&texture_pixels,tex+28,4);
            if (!texture_pixels && !tex[10]) status=0x8cd6;
            uint32_t w,h;memcpy(&w,fb+80,4);memcpy(&h,fb+84,4);
            if (!w || !h) status=0x8cd6;
            const GLuint id=framebuffer_rb[index];
            if (status==GL_FRAMEBUFFER_COMPLETE && id) {
                unsigned char *rb=renderbuffer_slot(id);
                if (!rb || !rb[0] || !renderbuffer_width[rb_index(rb)] || !renderbuffer_height[rb_index(rb)]) status=0x8cd6;
                else if (renderbuffer_width[rb_index(rb)]!=w || renderbuffer_height[rb_index(rb)]!=h) status=0x8cd9;
            }
        }
    }
    framebuffer_status[index]=status;return status;
}
GLenum __wrap_glCheckFramebufferStatus(GLenum target) {
    if (target==GL_FRAMEBUFFER || target==GL_DRAW_FRAMEBUFFER) return framebuffer_completeness(active_write_fb);
    if (target==GL_READ_FRAMEBUFFER) return framebuffer_completeness(active_read_fb);
    vgl_error=GL_INVALID_ENUM;return 0;
}
int mcsm_framebuffer_draw_valid(void) {
    if (framebuffer_completeness(active_write_fb)==GL_FRAMEBUFFER_COMPLETE) return 1;
    vgl_error=0x506;return 0; /* GL_INVALID_FRAMEBUFFER_OPERATION */
}
extern void __real_glClear(GLbitfield);
extern void __real_glReadPixels(GLint,GLint,GLsizei,GLsizei,GLenum,GLenum,void *);
extern void __real_glBlitFramebuffer(GLint,GLint,GLint,GLint,GLint,GLint,GLint,GLint,GLbitfield,GLenum);
void __wrap_glClear(GLbitfield mask) {
    if (mask & ~(GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT|GL_STENCIL_BUFFER_BIT)) {vgl_error=GL_INVALID_VALUE;return;}
    if (!mcsm_framebuffer_draw_valid()) return;
    __real_glClear(mask);
}
void __wrap_glReadPixels(GLint x,GLint y,GLsizei w,GLsizei h,GLenum format,GLenum type,void *pixels) {
    if (framebuffer_completeness(active_read_fb)!=GL_FRAMEBUFFER_COMPLETE) {vgl_error=0x506;return;}
    __real_glReadPixels(x,y,w,h,format,type,pixels);
}
void __wrap_glBlitFramebuffer(GLint sx0,GLint sy0,GLint sx1,GLint sy1,GLint dx0,GLint dy0,GLint dx1,GLint dy1,GLbitfield mask,GLenum filter) {
    if (!mcsm_framebuffer_draw_valid() || framebuffer_completeness(active_read_fb)!=GL_FRAMEBUFFER_COMPLETE) {vgl_error=0x506;return;}
    __real_glBlitFramebuffer(sx0,sy0,sx1,sy1,dx0,dy0,dx1,dy1,mask,filter);
}

/* Pinned glGenFramebuffers uses 256 permanent 104-byte slots. Delete clears
 * active but leaves target/depth pointers behind and does not check active.
 * A repeated deletion therefore queues the same allocations again, possibly
 * after their memory has already been reused by a texture. Check the native
 * live flag, not a name cache, so legitimate slot reuse remains supported. */
void __wrap_glDeleteFramebuffers(GLsizei n, const GLuint *ids) {
    if(n<0 || (n && !ids)) {vgl_error=GL_INVALID_VALUE;return;}
    if(!n)return;
    while (n > 0) {
        const GLuint id = ids[--n]; /* preserve native reverse batch order */
        const uintptr_t offset = (uintptr_t)id - (uintptr_t)framebuffers;
        if (!id || offset >= 256u * 104u || offset % 104u) continue;
        unsigned char *fb = framebuffers + offset;
        if (!fb[0]) {
            atomic_fetch_add_explicit(&duplicate_framebuffer_deletes, 1, memory_order_relaxed);
            continue;
        }
        unsigned pixels=0,targets=0;framebuffer_retirement_cost(fb,&pixels,&targets);
        if(!retirement_available(pixels,targets))return;
        __real_glDeleteFramebuffers(1, &id);
        change_framebuffer_rb((unsigned)(offset/104u),0);
        /* Native has already queued these resources and dropped the texture
         * reference. Remove stale ownership only after that handoff. */
        const uint32_t zero = 0;
        memcpy(fb + 4, &zero, 4);
        memcpy(fb + 76, &zero, 4);
        fb[2] = 0;
        framebuffer_formats[offset/104u]=0;
    }
}

static void collector_protocol_failure(int code) {
    _log_print(LT_ERROR, "GC: invalid collector handoff (0x%08X)", (unsigned)code);
    sceKernelExitProcess(1);
}
#endif

unsigned mcsm_gc_recovery_sleeps_avoided(void) {
    return atomic_load_explicit(&recovery_sleeps_avoided, memory_order_relaxed);
}

unsigned mcsm_gc_duplicate_framebuffer_deletes(void) {
    return atomic_load_explicit(&duplicate_framebuffer_deletes, memory_order_relaxed);
}

__attribute__((noinline))
int __wrap_sceKernelDelayThread(SceUInt microseconds) {
#ifndef USE_PVR_PSP2
    /* The pinned allocator sleeps for one second AFTER GXM finish and our
     * synchronous collector dispatch, before retrying allocation. The worker
     * it used to wait for has already completed every free on this thread.
     * Only this exact call site can omit its obsolete worker delay. Keep all
     * other sleeps, GPU completion, four retirement phases and retry limits.
     * The final ELF audit checks the call and its surrounding native sequence. */
    if (microseconds == 1000000u &&
        ((uintptr_t)__builtin_return_address(0) & ~(uintptr_t)1u) ==
        (((uintptr_t)gpu_alloc_mapped_aligned_unsafe & ~(uintptr_t)1u) + 0x68u)) {
        atomic_fetch_add_explicit(&recovery_sleeps_avoided, 1, memory_order_relaxed);
        return 0;
    }
#endif
    return __real_sceKernelDelayThread(microseconds);
}

int __wrap_sceKernelSignalSema(SceUID sema, int count) {
#ifndef USE_PVR_PSP2
    if (gc_mutex[0] > 0 && sema == gc_mutex[0]) {
        /* Native swap/recovery always consume one credit, then signal once.
         * Do not silently rotate an unknown protocol or out-of-range bucket. */
        const unsigned clean = (unsigned)frame_purge_clean_idx;
        const unsigned producer = (unsigned)frame_purge_idx;
        if (count != 1 || clean >= 4 || producer >= 4 || gc_mutex[1] <= 0) {
            collector_protocol_failure(-1);
            return -1;
        }
        const unsigned queued = (unsigned)frame_elem_purge_idx;
        mcsm_perf_gc_queue(queued);
        const uint64_t start = mcsm_perf_begin(PERF_GC_WAIT);
        unsigned frees = 0, targets = 0;
        for (; frees < 16384; ++frees) {
            void *pointer = frame_purge_list[clean][frees];
            if (!pointer) break;
            vgl_free(pointer);
            frame_purge_list[clean][frees] = NULL;
        }
        for (; targets < 128; ++targets) {
            SceGxmRenderTarget *target = frame_rt_purge_list[clean][targets];
            if (!target) break;
            sceGxmDestroyRenderTarget(target);
            frame_rt_purge_list[clean][targets] = NULL;
        }
        frame_purge_clean_idx = (int)((clean + 1u) & 3u);
        frame_purge_idx = (int)((producer + 1u) & 3u);
        frame_elem_purge_idx = 0;
        frame_rt_purge_idx = 0;
        mcsm_buffer_retire_deferred();
        if(renderbuffer_deferred) {
            renderbuffer_deferred=0;
            for(unsigned i=0;i<256;++i)
                if(renderbuffers[i*28u]==2 && !renderbuffer_refs[i])destroy_renderbuffer(renderbuffers+i*28u);
        }
        /* Replenish exactly the native caller's consumed credit. Never post the
         * request semaphore: the worker must not rotate this bucket again. */
        const int rc = __real_sceKernelSignalSema(gc_mutex[1], 1);
        mcsm_perf_gc_inline(frees, targets);
        mcsm_perf_end(PERF_GC_WAIT, start, queued);
        if (rc < 0) collector_protocol_failure(rc);
        return rc;
    }
#endif
    return __real_sceKernelSignalSema(sema, count);
}
