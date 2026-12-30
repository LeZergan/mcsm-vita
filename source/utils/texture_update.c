#include "utils/gpu_memory.h"
#include "texture_update.h"
#include "logger.h"
#include <vitaGL.h>
#include <kubridge/kubridge.h>
#include <stdint.h>
#include <string.h>
#include <stdatomic.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/dmac.h>

static atomic_uint installed, allocation_failed;
static atomic_uint mip_installed, mip_busy, mip_failed, mip_dma_failed;

void mcsm_texture_update_snapshot(unsigned values[6]) {
    values[0] = atomic_load_explicit(&installed, memory_order_relaxed);
    values[1] = atomic_load_explicit(&allocation_failed, memory_order_relaxed);
    values[2] = atomic_load_explicit(&mip_installed, memory_order_relaxed);
    values[3] = atomic_load_explicit(&mip_busy, memory_order_relaxed);
    values[4] = atomic_load_explicit(&mip_failed, memory_order_relaxed);
    values[5] = atomic_load_explicit(&mip_dma_failed, memory_order_relaxed);
}

#ifndef USE_PVR_PSP2
/* Only their addresses are used to check native Thumb BL destinations. */
extern void gpu_alloc_mapped_aligned(void);
extern void __udivsi3(void);
extern GLenum vgl_error;
extern void gpu_alloc_mipmaps(void);
extern void *vgl_realloc(void *, size_t);
extern uint32_t vgl_framecount;
extern int frame_purge_idx,frame_elem_purge_idx;
extern void *frame_purge_list[4][16384];
extern void vgl_free(void *);
extern void __real_gpu_alloc_texture(int,int,uint32_t,const void *,void *,unsigned,
                                     void *,void *,unsigned);
extern void __real_gpu_alloc_cube_texture(int,int,uint32_t,uint32_t,const void *,void *,unsigned,unsigned);
extern void __real_gpu_alloc_compressed_texture(int,uint32_t,uint32_t,uint32_t,uint32_t,
                                                const void *,void *,unsigned,unsigned);
static int authored_mip_active,authored_mip_patch,pending_mip_transfer;

int mcsm_texture_mip_wait(void) {
    if(!pending_mip_transfer)return 1;
    if(sceGxmTransferFinish()<0) {vgl_error=GL_INVALID_OPERATION;return 0;}
    pending_mip_transfer=0;return 1;
}
int mcsm_texture_mip_upload_begin(void) {
    /* The native mip builder submits asynchronous downscales. Complete earlier
     * generation before an aliased source can be read or its base reallocated.
     * No wait for ordinary uploads, nor for authored chains with no generation. */
    if(!mcsm_texture_mip_wait())return -1;
    if(!authored_mip_patch && sceGxmTransferFinish()<0) {
        vgl_error=GL_INVALID_OPERATION;return -1;
    }
    pending_mip_transfer=0;
    if(authored_mip_patch)authored_mip_active=1;
    return authored_mip_patch;
}
void mcsm_texture_mip_upload_end(int *active) {
    if(*active>0)authored_mip_active=0;
}
/* Room for a texture, level by level, before any pixels arrive. The native
 * builder makes each new level by shrinking the picture down from level 0, all
 * levels before it included, and the caller then waits for the GPU: 45 jobs and
 * 9 waits for ten levels, all of them on a picture that is still empty (level 0
 * without pixels is cleared on allocation). An empty picture shrinks to an empty
 * one, so clear the new level here instead. Only in one unbroken run: anything
 * that could draw into or fill the texture calls mcsm_texture_blank_forget. */
static struct { GLuint name; unsigned levels; void *pixels; uint32_t frame; } blank;
static int blank_running;                 /* from begin to end, whatever the sizes below are */
static unsigned blank_width,blank_height; /* source of the last step; 0 once a side is used up,
                                             where the builder stops before it gets there */
extern unsigned char texture_slots[];

static const unsigned char *blank_slot(GLuint name,unsigned levels) {
    const unsigned char *tex=texture_slots+name*56u;
    /* valid, this many levels, attached to no framebuffer, not deleted */
    return name && name<16384u && tex[4]==2 && tex[5]==levels && !tex[6] && !tex[9]?tex:NULL;
}
void mcsm_texture_blank_forget(void) { blank.name=0; }
void mcsm_texture_blank_defined(GLuint name,unsigned levels) {
    const unsigned char *tex=blank_slot(name,levels);
    blank.name=0;
    if(!tex)return;
    memcpy(&blank.pixels,tex+28,4);
    blank.levels=levels;blank.frame=vgl_framecount;blank.name=name;
}
int mcsm_texture_blank_begin(GLuint name,unsigned level) {
    void *pixels;
    const unsigned char *tex=name==blank.name && level && level==blank.levels && authored_mip_patch &&
        vgl_framecount==blank.frame?blank_slot(name,level):NULL;
    blank.name=0;
    if(!tex)return 0;
    memcpy(&pixels,tex+28,4);
    if(pixels!=blank.pixels)return 0;
    blank_width=(sceGxmTextureGetWidth((const SceGxmTexture *)(tex+12))&~1u)>>(level-1u);
    blank_height=(sceGxmTextureGetHeight((const SceGxmTexture *)(tex+12))&~1u)>>(level-1u);
    return blank_running=1;
}
void mcsm_texture_blank_end(void) { blank_running=0; }

static int texture_mip_downscale(SceGxmTransferFormat sf,const void *src,unsigned sx,
        unsigned sy,unsigned w,unsigned h,int stride,SceGxmTransferFormat df,
        void *dst,unsigned dx,unsigned dy,int ds,SceGxmSyncObject *sync,
        unsigned flags,const SceGxmNotification *notification) {
    /* Image definition allocates the same native chain and metadata, but its
     * caller supplies this level. Generating pixels only to overwrite them
     * costs GPU work and can race the CPU copy. Undefined intermediate levels
     * stay undefined until authored. glGenerateMipmap/NULL storage stay native. */
    if(authored_mip_active)return 0;
    if(blank_running) {
        if(w==blank_width && h==blank_height)sceClibMemset(dst,0,(size_t)ds*(h>>1));
        return 0;
    }
    int result=sceGxmTransferDownscale(sf,src,sx,sy,w,h,stride,df,dst,dx,dy,ds,sync,flags,notification);
    if(result>=0)pending_mip_transfer=1;
    return result;
}

extern vglMemType vgl_mem_get_type_by_addr(void *);
extern size_t vgl_malloc_usable_size(void *);

static int texture_commit(unsigned char *tex,const uint32_t candidate[14]) {
    uint32_t old[14];memcpy(old,tex,sizeof(old));
    void *pixels=tex[4]==2?(void *)(uintptr_t)old[7]:NULL;
    void *palette=tex[4]==2?(void *)(uintptr_t)old[8]:NULL;
    if(palette==(void *)(uintptr_t)candidate[8])palette=NULL;
    const unsigned needed=!!pixels+!!palette;
    if(tex[4]==2 && vgl_framecount-old[0]<=4u) {
        unsigned bucket=(unsigned)frame_purge_idx,next=(unsigned)frame_elem_purge_idx;
        if(bucket>=4 || next>16384u || needed>16384u-next) {
            vgl_free((void *)(uintptr_t)candidate[7]);
            if(candidate[8] && candidate[8]!=old[8])vgl_free((void *)(uintptr_t)candidate[8]);
            vgl_error=GL_OUT_OF_MEMORY;return 0;
        }
        if(pixels)frame_purge_list[bucket][next++]=pixels;
        if(palette)frame_purge_list[bucket][next++]=palette;
        frame_elem_purge_idx=(int)next;
    } else {
        if(pixels)vgl_free(pixels);
        if(palette)vgl_free(palette);
    }
    memcpy(tex,candidate,56);return 1;
}

/* Pinned nine-argument native allocator contract (four registers, five stack
 * words). It retires the old pixels BEFORE allocating and silently returns on
 * NULL. Run its unchanged constructor/conversion against a private copy. This
 * also keeps an aliased source alive until the copy finishes. */
void __wrap_gpu_alloc_texture(int width,int height,uint32_t format,const void *data,
        void *object,unsigned bpp,void *reader,void *writer,unsigned fast_store) {
    uint32_t candidate[14];
    unsigned char *tex=object;
    memcpy(candidate,tex,sizeof(candidate));
    unsigned char *fresh=(unsigned char *)candidate;
    fresh[4]=1;candidate[7]=candidate[8]=0;
    /* Large, without pixels and not a power of two: the game will draw into it. */
    const int target=!data && width>=256 && height>=144 && ((width&(width-1)) || (height&(height-1)));
    if(target)mcsm_target_begin(MCSM_TARGET_COLOR);
    __real_gpu_alloc_texture(width,height,format,data,candidate,bpp,reader,writer,fast_store);
    if(target)mcsm_target_end();
    if(!candidate[7]) {if(vgl_error==GL_NO_ERROR)vgl_error=GL_OUT_OF_MEMORY;return;}
    (void)texture_commit(tex,candidate);
}

/* Once per frame, between two frames. The picture is drawn anew every frame, so
 * only its place has to move. */
void mcsm_texture_targets_home(void) {
    extern unsigned char texture_slots[];
    extern GLenum mcsm_framebuffer_texture_changed(GLuint);
    extern unsigned char *mcsm_framebuffer_picture(unsigned);
    for(unsigned i=0;i<256 && mcsm_target_spare(MCSM_TARGET_COLOR);++i) {
        unsigned char *tex=mcsm_framebuffer_picture(i);
        if(!tex)continue;
        uint32_t words[14];memcpy(words,tex,56);
        if(tex[4]!=2 || !words[7] || sceGxmTextureGetWidth((SceGxmTexture *)(tex+12))<256u)continue;
        void *const old=(void *)(uintptr_t)words[7];
        if(tex[9] || vgl_framecount-words[0]>2u || vgl_mem_get_type_by_addr(old)==VGL_MEM_VRAM)continue;
        const unsigned bucket=(unsigned)frame_purge_idx,next=(unsigned)frame_elem_purge_idx;
        if(bucket>=4 || next>=16384u)continue;
        void *fresh=mcsm_target_take(MCSM_TARGET_COLOR,vgl_malloc_usable_size(old));
        if(!fresh)continue; /* larger than the screen: stays where it is */
        if(sceGxmTextureSetData((SceGxmTexture *)(tex+12),fresh)<0) {vgl_free(fresh);continue;}
        words[7]=(uint32_t)(uintptr_t)fresh;memcpy(tex+28,&words[7],4);
        frame_purge_list[bucket][next]=old;frame_elem_purge_idx=(int)next+1;
        (void)mcsm_framebuffer_texture_changed((GLuint)((tex-texture_slots)/56));
        l_info("TARGETS: scene picture %u moved to video memory",(unsigned)((tex-texture_slots)/56));
    }
}

/* Cube faces2..6 fill the existing six-face allocation. Keep that native path.
 * Only the first face / next six-face generation replaces storage privately. */
void __wrap_gpu_alloc_cube_texture(int w,int h,uint32_t format,uint32_t source_format,
        const void *data,void *object,unsigned source_bpp,unsigned face) {
    unsigned char *tex=object;
    if(tex[4]==2 && tex[7]>0 && tex[7]<6) {
        __real_gpu_alloc_cube_texture(w,h,format,source_format,data,tex,source_bpp,face);return;
    }
    uint32_t candidate[14];memcpy(candidate,tex,56);
    unsigned char *fresh=(unsigned char *)candidate;
    fresh[4]=1;fresh[7]=0;candidate[7]=candidate[8]=0;
    __real_gpu_alloc_cube_texture(w,h,format,source_format,data,candidate,source_bpp,face);
    if(vgl_error!=GL_NO_ERROR)return;
    if(!candidate[7]) {vgl_error=GL_OUT_OF_MEMORY;return;}
    (void)texture_commit(tex,candidate);
}

void __wrap_gpu_alloc_compressed_texture(int level,uint32_t w,uint32_t h,uint32_t format,
        uint32_t bytes,const void *data,void *object,unsigned source_bpp,unsigned uncompressed) {
    if(level) {
        __real_gpu_alloc_compressed_texture(level,w,h,format,bytes,data,object,source_bpp,uncompressed);return;
    }
    uint32_t candidate[14];memcpy(candidate,object,56);
    ((unsigned char *)candidate)[4]=1;candidate[7]=candidate[8]=0;
    __real_gpu_alloc_compressed_texture(level,w,h,format,bytes,data,candidate,source_bpp,uncompressed);
    if(!candidate[7]) {if(vgl_error==GL_NO_ERROR)vgl_error=GL_OUT_OF_MEMORY;return;}
    (void)texture_commit(object,candidate);
}
static uintptr_t mip_resume __attribute__((used));
static uintptr_t allocation_resume __attribute__((used));
static uintptr_t compressed_resume __attribute__((used));
static uintptr_t compressed_single_resume __attribute__((used));
static uintptr_t compressed_zero_resume __attribute__((used));
static unsigned compressed_installed;
extern void gpu_alloc_compressed_texture(void);
static uintptr_t mip_realloc_resume __attribute__((used));
static uintptr_t mip_copy_resume __attribute__((used));
static void texture_mip_realloc(void);
static uintptr_t layout_clone_resume __attribute__((used));
static uintptr_t layout_clone_native __attribute__((used));
static uintptr_t layout_clone_base __attribute__((used));
static uintptr_t layout_offset_resume __attribute__((used));
static uintptr_t cube_shadow_resume __attribute__((used));

/* The mip builder reserves the whole chain on its first extension. Keep that
 * reservation through relocation, including levels not yet published in the
 * descriptor. Later extensions reuse the buffer without another allocation.
 * A short dimension stays one; row pitch stays at least eight pixels.
 * levels==0 returns the full reservation; otherwise the prefix byte offset.
 * These are bounded GXM dimensions, not arbitrary GL client arguments. */
__attribute__((used, noinline)) static uint32_t texture_chain_bytes(
        uint32_t width, uint32_t height, uint32_t bpp, uint32_t levels) {
    if (!width || !height || width > 4096u || height > 4096u ||
        !bpp || bpp > 8u || levels > 16u) return 0;
    uint32_t w = width > 1 ? 1u << (32u - __builtin_clz(width - 1u)) : 1u;
    uint32_t h = height > 1 ? 1u << (32u - __builtin_clz(height - 1u)) : 1u;
    uint32_t total = 0;
    for (unsigned i = 0; i < 16; ++i) {
        total += (w < 8 ? 8 : w) * h * bpp;
        if (levels ? i + 1 == levels : (w == 1 && h == 1)) break;
        if (w > 1) w >>= 1;
        if (h > 1) h >>= 1;
    }
    return total;
}

/* gpu_alloc_mipmaps+0x7b0: extend the existing r205 realloc bridge only after
 * all layout guards pass. This call site is exclusive to initial growth;
 * later extensions retain their native pointer-reuse path. Keep r6 as the
 * complete size for BOTH realloc and its manual-allocation fallback. */
__attribute__((naked, used)) static void texture_layout_allocate(void) {
    __asm__ volatile(
        "push {r0-r3, ip, lr}\n"
        "ldr r0, [sp, #100]\n"
        "ldr r1, [sp, #76]\n"
        "mov r2, r10\n"
        "movs r3, #0\n"
        "bl texture_chain_bytes\n"
        "cmp r0, #0\n"
        "it ne\n"
        "movne r6, r0\n"
        "pop {r0-r3, ip, lr}\n"
        "b texture_mip_realloc\n"
    );
}

/* glTexSubImage2D+0xdc, before the native partial-chain size calculation.
 * Correct only linear 2D storage. Cube/swizzled and one-level textures retain
 * their native paths. r3 is the frame-counter pointer and must survive.
 * Bypass the old jump table; the offset hook below computes from dimensions. */
__attribute__((naked, used)) static void texture_layout_clone(void) {
    __asm__ volatile(
        "ldrb r0, [r2, #5]\n"
        "cmp r0, #1\n"
        "bls 2f\n"
        "push {r0-r3, ip, lr}\n"
        "movw r0, #3553\n"
        "cmp r5, r0\n"
        "bne 1f\n"
        "ldr r0, [r6, #4]\n"
        "and r0, r0, #0xe0000000\n"
        "cmp r0, #0x60000000\n"
        "bne 1f\n"
        "ldr r0, [sp, #80]\n"
        "ldr r1, [sp, #88]\n"
        "mov r2, r4\n"
        "movs r3, #0\n"
        "bl texture_chain_bytes\n"
        "cmp r0, #0\n"
        "beq 1f\n"
        "mov r10, r0\n"
        "pop {r0-r3, ip, lr}\n"
        "movs r0, #0\n"
        "str r0, [sp, #60]\n"
        "ldr ip, =layout_clone_resume\n"
        "ldr pc, [ip]\n"
        "1:\n"
        "pop {r0-r3, ip, lr}\n"
        "push {r0, lr}\n"
        "ldr r0, =layout_clone_native\n"
        "ldr r0, [r0]\n"
        "str r0, [sp, #4]\n"
        "pop {r0, pc}\n"
        "2:\n"
        "push {r0, lr}\n"
        "ldr r0, =layout_clone_base\n"
        "ldr r0, [r0]\n"
        "str r0, [sp, #4]\n"
        "pop {r0, pc}\n"
    );
}

/* glTexSubImage2D+0x4fc is exclusively the linear 2D, level>0 upload arm.
 * r7 still points to the base allocation here. Replace BOTH native offset
 * paths before they add an unclamped-height prefix. Retain r203's stride fix
 * at +0x580, followed by native conversion, row copies and pixel-store logic. */
__attribute__((naked, used)) static void texture_layout_offset(void) {
    __asm__ volatile(
        "push {r0-r3, ip, lr}\n"
        "ldr r0, [sp, #80]\n"
        "ldr r1, [sp, #88]\n"
        "mov r2, r4\n"
        "ldr r3, [sp, #76]\n"
        "bl texture_chain_bytes\n"
        "add r7, r0\n"
        "pop {r0-r3, ip, lr}\n"
        "ldr ip, =layout_offset_resume\n"
        "ldr pc, [ip]\n"
    );
}

/* The mip builder's ordinary realloc can move/free memory that queued draws
 * still reference. A NULL result selects its existing allocate/copy/retire
 * path instead. Keep the exact pinned retirement horizon (age <= 4), and
 * retain normal realloc for unused/old storage. No new fence or wait. */
__attribute__((used, noinline)) static void *texture_mip_realloc_checked(
        void *data, size_t size, const uint32_t *tex) {
    uint32_t last_frame = tex[0];
    if (last_frame != UINT32_MAX && vgl_framecount - last_frame <= 4u) {
        atomic_fetch_add_explicit(&mip_busy, 1, memory_order_relaxed);
        return NULL;
    }
    return vgl_realloc(data, size);
}

__attribute__((used, noinline)) static void texture_mip_copy(
        void *dst, const void *src, size_t size) {
    /* Same native DMA eligibility and synchronous call; unlike the original,
     * complete the entire base-level copy on CPU if DMA reports failure. */
    if (size >= 8192u && (uintptr_t)src < 0x81000000u &&
        (uintptr_t)dst < 0x81000000u) {
        if (sceDmacMemcpy(dst, src, (SceSize)size) >= 0) return;
        atomic_fetch_add_explicit(&mip_dma_failed, 1, memory_order_relaxed);
    }
    sceClibMemcpy(dst, src, (SceSize)size);
}

__attribute__((used, noinline)) static void texture_mip_oom(void) {
    if (vgl_error == GL_NO_ERROR) vgl_error = GL_OUT_OF_MEMORY;
    atomic_fetch_add_explicit(&mip_failed, 1, memory_order_relaxed);
}

/* gpu_alloc_mipmaps+0x7b0 replaces mov r1,r6; ldr r0,[r3,#28]; BL realloc.
 * r3 is the current texture. No VFP registers are live in this native frame. */
__attribute__((naked, used)) static void texture_mip_realloc(void) {
    __asm__ volatile(
        "mov r2, r3\n"
        "mov r1, r6\n"
        "ldr r0, [r3, #28]\n"
        "push {r3, lr}\n"
        "bl texture_mip_realloc_checked\n"
        "pop {r3, lr}\n"
        "ldr ip, =mip_realloc_resume\n"
        "ldr pc, [ip]\n"
    );
}

/* gpu_alloc_mipmaps+0x7e0: r0 is the manual allocation, r3 original height.
 * On success copy the same ALIGN(width,8)*height*bpp bytes, then rejoin the
 * existing retirement block at +0x816. On OOM no texture/retirement field has
 * been changed: restore the 188-byte locals and all nine saved registers. */
__attribute__((naked, used)) static void texture_mip_allocation_result(void) {
    __asm__ volatile(
        "cmp r0, #0\n"
        "beq 1f\n"
        "str r0, [sp, #108]\n"
        "ldr r2, [sp, #76]\n"
        "mul r3, r10, r3\n"
        "add r2, r2, #7\n"
        "bic r2, r2, #7\n"
        "mul r2, r3, r2\n"
        "ldr r1, [sp, #92]\n"
        "ldr r1, [r1, #28]\n"
        "push {r4, lr}\n"
        "bl texture_mip_copy\n"
        "pop {r4, lr}\n"
        "ldr ip, =mip_copy_resume\n"
        "ldr pc, [ip]\n"
        "1:\n"
        "add sp, sp, #188\n"
        "ldmia.w sp!, {r4-r11, lr}\n"
        "b texture_mip_oom\n"
    );
}

/* Called after restoring the complete native stack/register frame on OOM.
 * No old texture pointer, GXM descriptor or retirement record was changed. */
__attribute__((used, noinline)) static void texture_update_oom(void) {
    if (vgl_error == GL_NO_ERROR) vgl_error = GL_OUT_OF_MEMORY;
    atomic_fetch_add_explicit(&allocation_failed, 1, memory_order_relaxed);
}

__attribute__((used,noinline)) static void texture_cube_shadow_oom(
        const unsigned char *tex,void *allocation) {
    uint32_t old;memcpy(&old,tex+28,4);
    /* First-face allocation is private and not published until conversion
     * finishes. Later faces borrow the existing allocation, never free it. */
    if(tex[7]==1 && allocation && allocation!=(void *)(uintptr_t)old)vgl_free(allocation);
    texture_update_oom();
}
/* Cube conversion shadow allocation+0xa4 used to queue/copy NULL at+0xa8.
 * Native frame is92 locals + r4-r11/lr. No floating-point registers are live. */
__attribute__((naked,used)) static void texture_cube_shadow_result(void) {
    __asm__ volatile(
        "cmp r0, #0\n"
        "beq 1f\n"
        "mov r2, r10\n"
        "ldr r3, =frame_purge_idx\n"
        "ldr ip, =cube_shadow_resume\n"
        "ldr pc, [ip]\n"
        "1:\n"
        "mov r0, r6\n"
        "mov r1, r9\n"
        "bl texture_cube_shadow_oom\n"
        "add sp, sp, #92\n"
        "ldmia.w sp!, {r4-r11, pc}\n"
    );
}

/* Pinned glTexSubImage2D's level>0 arm, at +0x580. On the relocation path
 * sp+84 has never been initialized, yet native code uses it for row stride.
 * The other path initializes it by walking the mip chain. Compute stride
 * from base dimensions on BOTH paths. The native mip offset in r7 is kept.
 * Also replace width/(2*level) with width>>level for the bulk-copy predicate.
 * Stack stays fixed; r4-r7/r9-r11 and all VFP registers remain untouched.
 * Outputs match the native continuation: logical width at sp+56, aligned
 * pixel stride in r8, byte stride in r3 and sp+28. No C call or division. */
__attribute__((naked, used)) static void texture_mip_stride(void) {
    __asm__ volatile(
        "ldrd r3, r0, [sp, #52]\n"
        "lsr.w r2, r0, r3\n"
        "cmp r2, #1\n"
        "it lo\n"
        "movlo r2, #1\n"
        "str r2, [sp, #56]\n"
        "sub.w r0, r0, #1\n"
        "clz r0, r0\n"
        "rsb.w r0, r0, #32\n"
        "movs r1, #1\n"
        "lsl.w r0, r1, r0\n"
        "lsr.w r8, r0, r3\n"
        "cmp r8, #8\n"
        "it lo\n"
        "movlo r8, #8\n"
        "mul r3, r4, r8\n"
        "str r3, [sp, #28]\n"
        "mov r0, r2\n"
        "ldr ip, =mip_resume\n"
        "ldr pc, [ip]\n"
    );
}

/* Pinned glTexSubImage2D at +0x6bc, immediately after relocation allocation.
 * The original path unconditionally memcpy'd into its returned pointer.
 * Replay the eight replaced bytes only on success; on failure restore the
 * native frame and return GL_OUT_OF_MEMORY through a normal tail call.
 * The native caller retains its unchanged old texture even under exhaustion. */
__attribute__((naked, used)) static void texture_allocation_result(void) {
    __asm__ volatile(
        "cmp r0, #0\n"
        "beq 1f\n"
        "ldr r3, [sp, #28]\n"
        "mov r2, r10\n"
        "ldr r1, [sp, #20]\n"
        "str r0, [sp, #68]\n"
        "ldr ip, =allocation_resume\n"
        "ldr pc, [ip]\n"
        "1:\n"
        "add sp, sp, #156\n"
        "ldmia.w sp!, {r4-r11, lr}\n"
        "b texture_update_oom\n"
    );
}

/* Both compressed allocation arms otherwise copy/clear NULL before GL can
 * report OOM. Native locals: 92 bytes, d8-d13, r4-r11/lr. Retain old descriptor
 * storage and return through the same error helper as the update guard. */
__attribute__((naked, used)) static void compressed_allocation_result(void) {
    __asm__ volatile(
        "cmp r0, #0\n"
        "beq 1f\n"
        "ldr r3, [sp, #36]\n"
        "mov r6, r0\n"
        "str r3, [sp, #52]\n"
        "ldr r3, [sp, #32]\n"
        "ldr ip, =compressed_resume\n"
        "ldr pc, [ip]\n"
        "1:\n"
        "add sp, sp, #92\n"
        "vpop {d8-d13}\n"
        "ldmia.w sp!, {r4-r11, lr}\n"
        "b texture_update_oom\n"
    );
}
__attribute__((naked, used)) static void compressed_single_allocation_result(void) {
    __asm__ volatile(
        "cmp r0, #0\n"
        "beq 1f\n"
        "mov r6, r0\n"
        "adds r3, r5, #1\n"
        "beq 2f\n"
        "ldr ip, =compressed_single_resume\n"
        "ldr pc, [ip]\n"
        "2:\n"
        "ldr ip, =compressed_zero_resume\n"
        "ldr pc, [ip]\n"
        "1:\n"
        "add sp, sp, #92\n"
        "vpop {d8-d13}\n"
        "ldmia.w sp!, {r4-r11, lr}\n"
        "b texture_update_oom\n"
    );
}

static int match(uintptr_t p, const uint16_t *words, unsigned count) {
    const uint16_t *actual = (const uint16_t *)p;
    for (unsigned i = 0; i < count; ++i) if (actual[i] != words[i]) return 0;
    return 1;
}

static uintptr_t bl_target(uintptr_t p) {
    const uint16_t *h = (const uint16_t *)p;
    if ((h[0] & 0xf800u) != 0xf000u || (h[1] & 0xd000u) != 0xd000u) return 0;
    unsigned s = (h[0] >> 10) & 1u;
    unsigned i1 = !(((h[1] >> 13) & 1u) ^ s), i2 = !(((h[1] >> 11) & 1u) ^ s);
    uint32_t bits = (s << 24) | (i1 << 23) | (i2 << 22) |
                    ((h[0] & 0x3ffu) << 12) | ((h[1] & 0x7ffu) << 1);
    int32_t offset = (int32_t)(bits << 7) >> 7;
    return p + 4 + offset;
}

static void jump(uintptr_t site, uintptr_t destination) {
    /* Both checked sites are four-byte aligned. LDR.W pc,[pc,#0] preserves
     * every register, flags and stack; its literal contains a Thumb address. */
    const uint32_t code[] = {0xf000f8dfu, (uint32_t)destination};
    kuKernelCpuUnrestrictedMemcpy((void *)site, code, sizeof(code));
    kuKernelFlushCaches((void *)site, sizeof(code));
}

static void texture_authored_mip_patch(void) {
    if(authored_mip_patch)return;
    const uintptr_t p=(uintptr_t)gpu_alloc_mipmaps&~(uintptr_t)1u,site=p+0x406u;
    const uint16_t *h=(const uint16_t *)site;
    if((p&3u) || !match(p,(const uint16_t[]){0xe92d,0x4ff0,0x4603,0x794c,0xb0af},5) ||
       !match(p+0x3f6,(const uint16_t[]){0xe9cd,0x3309,0x9207,0x461a,0x9308,0xe9cd,0x3305,0x9003},8) ||
       !match(p+0x40a,(const uint16_t[]){0x9a0d,0x9b14,0x0852,0x3301,0x9314,0x920d},6) ||
       (h[0]&0xf800u)!=0xf000u || (h[1]&0xd001u)!=0xc000u)return;
    const unsigned s=(h[0]>>10)&1u,i1=!(((h[1]>>13)&1u)^s),i2=!(((h[1]>>11)&1u)^s);
    const uint32_t bits=(s<<24)|(i1<<23)|(i2<<22)|((h[0]&0x3ffu)<<12)|((h[1]&0x7feu)<<1);
    const uintptr_t native=((site+4u)&~(uintptr_t)3u)+((int32_t)(bits<<7)>>7);
    const uintptr_t destination=(uintptr_t)texture_mip_downscale;
    const int64_t distance=(int64_t)(destination&~(uintptr_t)1u)-(int64_t)(site+4u);
    if(native!=((uintptr_t)sceGxmTransferDownscale&~(uintptr_t)1u) || !(destination&1u) ||
       (distance&1) || distance < -16777216LL || distance > 16777214LL)return;
    const uint32_t offset=(uint32_t)distance;
    const unsigned sign=(offset>>24)&1u,j1=!(((offset>>23)&1u)^sign),j2=!(((offset>>22)&1u)^sign);
    const uint16_t code[]={0xf000u|(sign<<10)|((offset>>12)&0x3ffu),
                           0xd000u|(j1<<13)|(j2<<11)|((offset>>1)&0x7ffu)};
    kuKernelCpuUnrestrictedMemcpy((void *)site,code,sizeof(code));kuKernelFlushCaches((void *)site,sizeof(code));
    authored_mip_patch=1;
    _log_print(LT_INFO,"TEXTURE_MIP: authored higher images retain native storage without redundant generated transfers");
}

static uint32_t thumb_mov_immediate(const uint16_t *h) {
    return ((h[0]&15u)<<12)|(((h[0]>>10)&1u)<<11)|
           (((h[1]>>12)&7u)<<8)|(h[1]&255u);
}
static void texture_cube_patch(void) {
    static unsigned patched;if(patched)return;
    uintptr_t p=(uintptr_t)__real_gpu_alloc_cube_texture & ~(uintptr_t)1u;
    const uint16_t *low=(const uint16_t *)(p+0xa8),*high=(const uint16_t *)(p+0xae);
    if((p&3u) || !match(p,(const uint16_t[]){0xe92d,0x4ff0,0xb097,0x9e21,0x4617},5) ||
       bl_target(p+0xa4)!=((uintptr_t)gpu_alloc_mapped_aligned & ~(uintptr_t)1u) ||
       (low[0]&0xfbf0u)!=0xf240u || (high[0]&0xfbf0u)!=0xf2c0u ||
       ((low[1]>>8)&15u)!=3u || ((high[1]>>8)&15u)!=3u ||
       *(const uint16_t *)(p+0xac)!=0x4652u ||
       (thumb_mov_immediate(low)|(thumb_mov_immediate(high)<<16))!=(uint32_t)(uintptr_t)&frame_purge_idx ||
       !match(p+0x72,(const uint16_t[]){0xf1b9,0x0f00,0xf000,0x8098},4)) {
        _log_print(LT_ERROR,"TEXTURE_CUBE: pinned shadow layout mismatch; guard not installed");return;
    }
    cube_shadow_resume=(p+0xb2)|1u;
    jump(p+0xa8,(uintptr_t)texture_cube_shadow_result);patched=1;
}

static void texture_layout_patch(void) {
    static int layout_installed;
    if (layout_installed || !atomic_load_explicit(&installed, memory_order_relaxed) ||
        !atomic_load_explicit(&mip_installed, memory_order_relaxed)) return;
    uintptr_t m = (uintptr_t)gpu_alloc_mipmaps & ~(uintptr_t)1;
    uintptr_t s = (uintptr_t)glTexSubImage2D & ~(uintptr_t)1;
    /* Install allocation, relocation and upload layout together. Native code
     * is still the pinned archive at startup; no texture exists yet. These
     * checks include the input locals, allocation selection, displaced
     * branches and destinations, and the base-pointer load before the offset. */
    if ((m & 3) || (s & 3) ||
        !match(m+0x38e, (const uint16_t[]){0x2c00,0xf340,0x820d,0x9b17,0x69db,0x931b}, 6) ||
        !match(m+0x6a, (const uint16_t[]){0x4603,0x4638,0x461f,0x9313}, 4) ||
        !match(m+0xac, (const uint16_t[]){0x900d}, 1) ||
        !match(m+0x7ae, (const uint16_t[]){0x9b17}, 1) ||
        *(const uint32_t *)(m+0x7b0) != 0xf000f8dfu ||
        *(const uint32_t *)(m+0x7b4) != (uint32_t)(uintptr_t)texture_mip_realloc ||
        !match(s+0xb6, (const uint16_t[]){0x4684,0x9a05,0x9010}, 3) ||
        !match(s+0xdc, (const uint16_t[]){0x7950,0x2801,0xf240,0x82d8}, 4) ||
        !match(s+0xe4, (const uint16_t[]){0xf10c,0x32ff,0xf10a,0x31ff}, 4) ||
        !match(s+0x694, (const uint16_t[]){0x9a0e,0xfb04,0xfa0c}, 3) ||
        !match(s+0x6b2, (const uint16_t[]){0x9313,0x7812,0x2010}, 3) ||
        !match(s+0x4ee, (const uint16_t[]){0x9b0d,0xeb07,0x07c2,0x2b00,0x69ff,0xf340,0x82b7}, 7) ||
        !match(s+0x4fc, (const uint16_t[]){0x980f,0x2800,0xf000,0x81c9}, 4)) {
        _log_print(LT_ERROR, "TEXTURE_LAYOUT: pinned layout mismatch; coordinated repair not installed");
        return;
    }
    layout_clone_resume = (s+0x6a8) | 1u;
    layout_clone_native = (s+0xe4) | 1u;
    layout_clone_base = (s+0x694) | 1u;
    layout_offset_resume = (s+0x580) | 1u;
    jump(m+0x7b0, (uintptr_t)texture_layout_allocate);
    jump(s+0xdc, (uintptr_t)texture_layout_clone);
    jump(s+0x4fc, (uintptr_t)texture_layout_offset);
    layout_installed = 1;
    _log_print(LT_INFO, "TEXTURE_LAYOUT: full linear mip reservation retained through relocation; upload dimensions clamp at one");
}

static void texture_mipmap_patch(void) {
    if (atomic_load_explicit(&mip_installed, memory_order_relaxed)) return;
    uintptr_t p = (uintptr_t)gpu_alloc_mipmaps & ~(uintptr_t)1;
    /* Validate native locals, fallback predicate, allocation result, copy
     * extent, retirement threshold, and normal/OOM return frames. Archive
     * identity is additionally pinned in CMake. Never modify SDK files. */
    if ((p & 3) ||
        !match(p, (const uint16_t[]){0xe92d,0x4ff0,0x4603,0x794c,0xb0af,0xe9cd,0x0116,0x3c01}, 8) ||
        !match(p+0x90, (const uint16_t[]){0xbfc8,0xf04f,0x0800,0xea43,0x1313,0xbfd8,0xf04f,0x0801}, 8) ||
        !match(p+0x7ae, (const uint16_t[]){0x9b17,0x4631,0x69d8}, 3) ||
        bl_target(p+0x7b4) != ((uintptr_t)vgl_realloc & ~(uintptr_t)1) ||
        !match(p+0x7b8, (const uint16_t[]){0x2800,0xbf14,0x2300,0xf008,0x0301,0x901b,0x2b00,0xf43f,0xade8}, 9) ||
        bl_target(p+0x7da) != ((uintptr_t)gpu_alloc_mapped_aligned & ~(uintptr_t)1) ||
        !match(p+0x7de, (const uint16_t[]){0x9b0d,0x9a13,0x901b,0xfb0a,0xf303,0x3207,0xf022,0x0207,0xfb03,0xf202,0x9b17,0x69d9}, 12) ||
        !match(p+0x816, (const uint16_t[]){0x9a17,0x69d0,0xb1f8}, 3) ||
        !match(p+0x820, (const uint16_t[]){0x6812}, 1) ||
        !match(p+0x826, (const uint16_t[]){0x681b,0x1a9b,0x2b04,0xd86a}, 4) ||
        !match(p+0x776, (const uint16_t[]){0xb02f,0xe8bd,0x8ff0}, 3)) {
        _log_print(LT_ERROR, "TEXTURE_MIP: pinned builder layout mismatch; repairs not installed");
        return;
    }
    mip_realloc_resume = (p+0x7b8) | 1u;
    mip_copy_resume = (p+0x816) | 1u;
    jump(p+0x7b0, (uintptr_t)texture_mip_realloc);
    jump(p+0x7e0, (uintptr_t)texture_mip_allocation_result);
    atomic_store_explicit(&mip_installed, 1, memory_order_relaxed);
    _log_print(LT_INFO, "TEXTURE_MIP: recent storage uses native deferred retirement; OOM retains old texture; DMA errors copy on CPU");
}
#endif

void mcsm_texture_update_patch(void) {
#ifndef USE_PVR_PSP2
    texture_cube_patch();
    uintptr_t compressed = (uintptr_t)__real_gpu_alloc_compressed_texture & ~(uintptr_t)1;
    if (!compressed_installed &&
        match(compressed,(const uint16_t[]){0xe92d,0x4ff0,0x461c,0xed2d,0x8b0c,0xb097},6) &&
        bl_target(compressed+0x1bc) == ((uintptr_t)gpu_alloc_mapped_aligned & ~(uintptr_t)1) &&
        match(compressed+0x1c0,(const uint16_t[]){0x9b09,0x4606,0x930d,0x9b08},4) &&
        bl_target(compressed+0x8f4) == ((uintptr_t)gpu_alloc_mapped_aligned & ~(uintptr_t)1) &&
        match(compressed+0x8f8,(const uint16_t[]){0x1c6b,0x4606,0xf000,0x81cb,0xf44f,0x4380},6) &&
        match(compressed+0x266,(const uint16_t[]){0xb017,0xecbd,0x8b0c,0xe8bd,0x8ff0},5)) {
        compressed_resume = (compressed+0x1c8)|1u;
        compressed_single_resume = (compressed+0x900)|1u;
        compressed_zero_resume = (compressed+0xc96)|1u;
        jump(compressed+0x1c0,(uintptr_t)compressed_allocation_result);
        jump(compressed+0x8f8,(uintptr_t)compressed_single_allocation_result);
        compressed_installed = 1;
        _log_print(LT_INFO,"TEXTURE_WRITE: compressed allocation OOM checked before native copy/clear");
    }
    texture_mipmap_patch();
    texture_authored_mip_patch();
    if (atomic_load_explicit(&installed, memory_order_relaxed)) return;
    uintptr_t p = (uintptr_t)glTexSubImage2D & ~(uintptr_t)1;
    /* The CMake archive SHA pin is an additional guard. Check every overwritten
     * instruction and the frame/continuations used by the assembly; linked BL
     * immediates vary with loader layout, so resolve their actual targets. */
    if ((p & 3) ||
        !match(p, (const uint16_t[]){0xe92d,0x4ff0,0xb0a7,0xe9cd,0x230b}, 5) ||
        !match(p+0x580, (const uint16_t[]){0xe9dd,0x300d,0x0059}, 3) ||
        bl_target(p+0x586) != ((uintptr_t)__udivsi3 & ~(uintptr_t)1) ||
        !match(p+0x58a, (const uint16_t[]){0x9b15,0x900e,0xf103,0x0807,0xf028,0x0807,0xfb04,0xf308,0x9307}, 9) ||
        !match(p+0x59c, (const uint16_t[]){0x9a0c,0x9904,0xfb03,0xf202}, 4) ||
        bl_target(p+0x6b8) != ((uintptr_t)gpu_alloc_mapped_aligned & ~(uintptr_t)1) ||
        !match(p+0x6bc, (const uint16_t[]){0x9b07,0x4652,0x9905,0x9011}, 4) ||
        !match(p+0x6c4, (const uint16_t[]){0xeba3,0x0a01,0xea4f,0x03ca}, 4) ||
        !match(p+0x3ac, (const uint16_t[]){0xb027,0xe8bd,0x8ff0}, 3)) {
        _log_print(LT_ERROR, "TEXTURE_WRITE: pinned update layout mismatch; repairs not installed");
        return;
    }
    mip_resume = (p + 0x59c) | 1u;
    allocation_resume = (p + 0x6c4) | 1u;
    jump(p+0x580, (uintptr_t)texture_mip_stride);
    jump(p+0x6bc, (uintptr_t)texture_allocation_result);
    atomic_store_explicit(&installed, 1, memory_order_relaxed);
    _log_print(LT_INFO, "TEXTURE_WRITE: initialized mip row stride; relocation OOM retains old texture; native retirement unchanged");
    texture_layout_patch();
#endif
}
