#include "texture_storage.h"
#include "logger.h"
#include <vitaGL.h>
#include <kubridge/kubridge.h>
#include <stdint.h>
#include <stdatomic.h>

static atomic_uint installed, skipped;
extern uintptr_t so_alloc_arena(so_module *, uintptr_t, uintptr_t, size_t);

void mcsm_texture_storage_snapshot(unsigned values[2]) {
    values[0]=atomic_load_explicit(&installed,memory_order_relaxed);
    values[1]=atomic_load_explicit(&skipped,memory_order_relaxed);
}

#ifndef USE_PVR_PSP2
/* Called only at the fingerprinted NULL-data creation loop, never for an
 * authored image upload. The pinned driver allocates the entire square chain
 * on its first level>0 call and generates every level up to the requested one.
 * Keep base and final calls; intermediate ones only repeat that generation.
 * Non-square/NPOT chains retain the native path pending their layout repair. */
static int skip_storage_level(const void *params, unsigned level,
                              unsigned format, unsigned type) {
    if (!level || type!=GL_UNSIGNED_BYTE) return 0;
    if (format!=GL_RGBA && format!=GL_RGB && format!=GL_ALPHA &&
        format!=GL_LUMINANCE && format!=GL_LUMINANCE_ALPHA) return 0;
    const uint16_t *dims=(const uint16_t *)((const uint8_t *)params+20);
    unsigned width=dims[0],height=dims[1],levels=dims[2];
    if (width!=height || width<4 || width>4096 || (width&(width-1u)) ||
        levels<3 || levels>13 || !(width>>(levels-1u)) || level>=levels-1u)
        return 0;
    atomic_fetch_add_explicit(&skipped,1,memory_order_relaxed);
    return 1;
}

static int match(uintptr_t at,const uint32_t *words,unsigned n) {
    for(unsigned i=0;i<n;++i) if(((const uint32_t *)at)[i]!=words[i]) return 0;
    return 1;
}
#endif

void mcsm_texture_storage_patch(so_module *engine) {
#ifndef USE_PVR_PSP2
    if(!engine || atomic_load_explicit(&installed,memory_order_relaxed)) return;
    uintptr_t create=so_symbol(engine,"_ZN16T3Texture_iPhone21InternalCreateTextureERKN13T3TextureBase12CreateParamsE");
    /* Validate the whole loop, including r9=0 source pointer and the native
     * width/height floor-one shifts. r4 remains the caller's CreateParams.
     * The original BL destination is the engine's resolved GL import PLT. */
    static const uint32_t prologue[]={0xe92d4ff0,0xe1a04001,0xe59f6acc,0xe24dd04c};
    static const uint32_t loop[]={
        0xe59da028,0xe3a06000,0xe1a09006,0xe1a0300b,0xe58d8000,
        0xe1a01006,0xe3000de1,0xe58d9004,0xe1a02007,0xe58d7008,
        0xe2866001,0xe58da00c,0xe58d9010,0xebfec3eb,
        0xe1b0b0cb,0xe1d431b8,0x03a0b001,0xe1b080c8,0x03a08001,
        0xe1530006,0xcaffffed,0xeafffe39
    };
    if(!create || create-engine->text_base!=0x5854fcu ||
       !so_text_range_valid(engine,create,0x9fcu+sizeof(loop)) ||
       !match(create,prologue,sizeof(prologue)/4) ||
       !match(create+0x9fcu,loop,sizeof(loop)/4)) {
        _log_print(LT_WARN,"TEXTURE_STORAGE: native creation layout mismatch; original loop retained");
        return;
    }
    uintptr_t site=create+0xa30u;
    /* ARM call bridge. Save24bytes so the helper call stays8-bytealigned.
     * Original type argument is at incomingSP+12 = savedSP+36. On skip,
     * restore directly to originalLR. Otherwise restore all original GL
     * arguments/stack and tailcall its original PLT. No volatile FP value
     * can be live across the original GL call; the helper uses integers only. */
    uint32_t code[]={
        0xe92d500f,0xe1a00004,0xe59d3024,0xe59fc014,0xe12fff3c,
        0xe3500000,0x18bd900f,0xe8bd500f,0xe51ff004,0,0
    };
    code[9]=(uint32_t)(engine->text_base+0x536ee0u);
    code[10]=(uint32_t)(uintptr_t)skip_storage_level;
    uintptr_t island=so_alloc_arena(engine,0,site,sizeof(code));
    int64_t delta=(int64_t)island-(int64_t)(site+8);
    if(!island || (delta&3) || delta < -33554432LL || delta > 33554428LL) {
        _log_print(LT_WARN,"TEXTURE_STORAGE: branch arena unavailable; original loop retained");
        return;
    }
    kuKernelCpuUnrestrictedMemcpy((void *)island,code,sizeof(code));
    kuKernelFlushCaches((void *)island,sizeof(code));
    uint32_t call=0xeb000000u|((uint32_t)(delta>>2)&0x00ffffffu);
    kuKernelCpuUnrestrictedMemcpy((void *)site,&call,sizeof(call));
    kuKernelFlushCaches((void *)site,sizeof(call));
    atomic_store_explicit(&installed,1,memory_order_relaxed);
    _log_print(LT_INFO,"TEXTURE_STORAGE: square POT byte textures allocate base and final mip once; authored uploads unchanged");
#else
    (void)engine;
#endif
}
