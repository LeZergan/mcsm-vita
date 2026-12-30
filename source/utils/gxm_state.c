/* Exact scalar GXM state reuse, restricted to one successfully begun scene.
 *
 * Keep all native GL calls and their logical-state updates. The pinned driver
 * repeatedly emits the same depth writes from glDepthFunc/glDepthMask and the
 * same stencil tuple from glStencilFunc/Mask/Op. Compare the FINAL GXM arguments,
 * including clear/blit/restore calls, rather than shadowing the engine's GL state.
 * No program, texture, stream, uniform buffer, draw or GPU lifetime is cached.
 *
 * Outside an active vitaGL scene, always forward. End/begin, failed begin,
 * two-sided mode and external dialog rendering invalidate the cache.
 * This driver uses immediate scenes only, never GXM command lists. SDK/archive
 * changes remain blocked by the existing pinned build fingerprint.
 */
#include "utils/gxm_state.h"
#include "utils/perf_trace.h"
#include <psp2/gxm.h>
#include <psp2/common_dialog.h>
#include <stdint.h>
#ifdef DEBUG_SOLOADER
#include <stdatomic.h>
#endif

extern SceGxmContext *gxm_context;
extern int __real_sceGxmBeginScene(SceGxmContext *, unsigned,
    const SceGxmRenderTarget *, const SceGxmValidRegion *, SceGxmSyncObject *,
    SceGxmSyncObject *, const SceGxmColorSurface *, const SceGxmDepthStencilSurface *);
extern int __real_sceCommonDialogUpdate(const SceCommonDialogUpdateParam *);
extern void __real_sceGxmSetTwoSidedEnable(SceGxmContext *, SceGxmTwoSidedMode);

enum { FRONT_FUNC, BACK_FUNC, FRONT_WRITE, BACK_WRITE, FRONT_REF, BACK_REF,
       FRONT_POLYGON, BACK_POLYGON, CULL, FRONT_BIAS, BACK_BIAS,
       FRONT_STENCIL, BACK_STENCIL };
static struct {
    SceGxmContext *context;
    unsigned valid;
    uint32_t scalar[9], bias[2][2], stencil[2][6];
} state;
_Static_assert(sizeof(state) == 108, "bounded scalar state, no GPU allocations");

#ifdef DEBUG_SOLOADER
static unsigned emitted, avoided, invalidations;
static atomic_uint published[3];
#define EMITTED() (++emitted)
#define AVOIDED() (++avoided)
#define INVALIDATED() (++invalidations)
#else
#define EMITTED() ((void)0)
#define AVOIDED() ((void)0)
#define INVALIDATED() ((void)0)
#endif

void mcsm_gxm_state_invalidate(void) {
    state.context = NULL;
    state.valid = 0;
    INVALIDATED();
}

/* GL keeps depth and stencil when rendering returns to the same framebuffer.
 * This driver's surfaces request neither load nor store, so a second scene on
 * them within one frame began with empty depth. Always store; load only when
 * this surface was already rendered in the current frame, so the ordinary first
 * scene (which the engine clears) pays for no read. The native surface object is
 * left alone: the flags go on a copy that outlives the call. */
extern uint32_t vgl_framecount;
static struct { const void *depth; uint32_t frame; } depth_seen[16];
static unsigned depth_next;
static const SceGxmDepthStencilSurface *depth_preserved(const SceGxmDepthStencilSurface *surface) {
    static SceGxmDepthStencilSurface copy;
    if (!surface || !surface->depthData) return surface;
    copy = *surface;
    copy.zlsControl |= SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED;
    for (unsigned i = 0; i < 16u; ++i)
        if (depth_seen[i].depth == surface->depthData) {
            if (depth_seen[i].frame == vgl_framecount)
                copy.zlsControl |= SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED;
            depth_seen[i].frame = vgl_framecount;
            return &copy;
        }
    depth_seen[depth_next].depth = surface->depthData;
    depth_seen[depth_next].frame = vgl_framecount;
    depth_next = (depth_next + 1u) & 15u;
    return &copy;
}

int __wrap_sceGxmBeginScene(SceGxmContext *context, unsigned flags,
    const SceGxmRenderTarget *target, const SceGxmValidRegion *region,
    SceGxmSyncObject *vertex_sync, SceGxmSyncObject *fragment_sync,
    const SceGxmColorSurface *color, const SceGxmDepthStencilSurface *depth) {
    mcsm_gxm_state_invalidate();
#ifdef DEBUG_SOLOADER
    extern void mcsm_scene_begin_audit(const void *, const void *);
    mcsm_scene_begin_audit(color, depth);
#endif
    const uint64_t start = mcsm_perf_begin(PERF_GPU_BEGIN);
    const int rc = __real_sceGxmBeginScene(context, flags, target, region,
                                         vertex_sync, fragment_sync, color, depth_preserved(depth));
    mcsm_perf_end(PERF_GPU_BEGIN, start, 0);
    if (rc >= 0 && context && context == gxm_context) state.context = context;
    return rc;
}

int __wrap_sceCommonDialogUpdate(const SceCommonDialogUpdateParam *param) {
    /* Dialog internals are outside the link wrappers and may write GXM state. */
    mcsm_gxm_state_invalidate();
    const uint64_t start = mcsm_perf_begin(PERF_COMMON_DIALOG);
    const int rc = __real_sceCommonDialogUpdate(param);
    mcsm_perf_end(PERF_COMMON_DIALOG, start, 0);
    mcsm_gxm_state_invalidate();
    return rc;
}

void __wrap_sceGxmSetTwoSidedEnable(SceGxmContext *context, SceGxmTwoSidedMode mode) {
    /* Re-establish both faces after any mode change, including repeated calls. */
    state.valid = 0;
    INVALIDATED();
    __real_sceGxmSetTwoSidedEnable(context, mode);
}

static inline int scalar_repeat(SceGxmContext *context, unsigned slot,
                                uint32_t value, int valid_value) {
    const unsigned bit = 1u << slot;
    if (context != state.context || !context || !valid_value) {
        state.valid &= ~bit;
        EMITTED();
        return 0;
    }
    if ((state.valid & bit) && state.scalar[slot] == value) {
        AVOIDED();
        return 1;
    }
    state.scalar[slot] = value;
    state.valid |= bit;
    EMITTED();
    return 0;
}

#define SCALAR(name, type, slot, valid_value) \
    extern void __real_##name(SceGxmContext *, type); \
    void __wrap_##name(SceGxmContext *context, type value) { \
        if (!scalar_repeat(context, slot, (uint32_t)value, (valid_value))) \
            __real_##name(context, value); \
    }

SCALAR(sceGxmSetFrontDepthFunc, SceGxmDepthFunc, FRONT_FUNC,
       ((uint32_t)value & ~0x01c00000u) == 0)
SCALAR(sceGxmSetBackDepthFunc, SceGxmDepthFunc, BACK_FUNC,
       ((uint32_t)value & ~0x01c00000u) == 0)
SCALAR(sceGxmSetFrontDepthWriteEnable, SceGxmDepthWriteMode, FRONT_WRITE,
       value == SCE_GXM_DEPTH_WRITE_ENABLED || value == SCE_GXM_DEPTH_WRITE_DISABLED)
SCALAR(sceGxmSetBackDepthWriteEnable, SceGxmDepthWriteMode, BACK_WRITE,
       value == SCE_GXM_DEPTH_WRITE_ENABLED || value == SCE_GXM_DEPTH_WRITE_DISABLED)
SCALAR(sceGxmSetFrontStencilRef, unsigned, FRONT_REF, value <= 255u)
SCALAR(sceGxmSetBackStencilRef, unsigned, BACK_REF, value <= 255u)
SCALAR(sceGxmSetFrontPolygonMode, SceGxmPolygonMode, FRONT_POLYGON,
       (uint32_t)value <= 0x30000u && ((uint32_t)value & 0x7fffu) == 0)
SCALAR(sceGxmSetBackPolygonMode, SceGxmPolygonMode, BACK_POLYGON,
       (uint32_t)value <= 0x30000u && ((uint32_t)value & 0x7fffu) == 0)
SCALAR(sceGxmSetCullMode, SceGxmCullMode, CULL, (uint32_t)value <= 2u)

static inline int bias_repeat(SceGxmContext *context, unsigned face,
                              int factor, int units) {
    const unsigned bit = 1u << (FRONT_BIAS + face);
    if (!context || context != state.context) {
        state.valid &= ~bit;
        EMITTED();
        return 0;
    }
    if ((state.valid & bit) && state.bias[face][0] == (uint32_t)factor &&
                             state.bias[face][1] == (uint32_t)units) {
        AVOIDED();
        return 1;
    }
    state.bias[face][0] = factor;
    state.bias[face][1] = units;
    state.valid |= bit;
    EMITTED();
    return 0;
}

#define BIAS(name, face) \
    extern void __real_##name(SceGxmContext *, int, int); \
    void __wrap_##name(SceGxmContext *context, int factor, int units) { \
        if (!bias_repeat(context, face, factor, units)) \
            __real_##name(context, factor, units); \
    }
BIAS(sceGxmSetFrontDepthBias, 0)
BIAS(sceGxmSetBackDepthBias, 1)

static inline int stencil_repeat(SceGxmContext *context, unsigned face,
    SceGxmStencilFunc func, SceGxmStencilOp fail, SceGxmStencilOp depth_fail,
    SceGxmStencilOp pass, unsigned char compare_mask, unsigned char write_mask) {
    const unsigned bit = 1u << (FRONT_STENCIL + face);
    if (!context || context != state.context || ((uint32_t)func & ~0x0e000000u) ||
        (uint32_t)fail > 7u || (uint32_t)depth_fail > 7u || (uint32_t)pass > 7u) {
        state.valid &= ~bit;
        EMITTED();
        return 0;
    }
    uint32_t *s = state.stencil[face];
    if ((state.valid & bit) && s[0] == (uint32_t)func && s[1] == (uint32_t)fail &&
        s[2] == (uint32_t)depth_fail && s[3] == (uint32_t)pass &&
        s[4] == compare_mask && s[5] == write_mask) {
        AVOIDED();
        return 1;
    }
    s[0] = func; s[1] = fail; s[2] = depth_fail; s[3] = pass;
    s[4] = compare_mask; s[5] = write_mask;
    state.valid |= bit;
    EMITTED();
    return 0;
}

#define STENCIL(name, face) \
    extern void __real_##name(SceGxmContext *, SceGxmStencilFunc, SceGxmStencilOp, \
        SceGxmStencilOp, SceGxmStencilOp, unsigned char, unsigned char); \
    void __wrap_##name(SceGxmContext *context, SceGxmStencilFunc func, \
        SceGxmStencilOp fail, SceGxmStencilOp depth_fail, SceGxmStencilOp pass, \
        unsigned char compare_mask, unsigned char write_mask) { \
        if (!stencil_repeat(context, face, func, fail, depth_fail, pass, \
                            compare_mask, write_mask)) \
            __real_##name(context, func, fail, depth_fail, pass, compare_mask, write_mask); \
    }
STENCIL(sceGxmSetFrontStencilFunc, 0)
STENCIL(sceGxmSetBackStencilFunc, 1)

#ifdef DEBUG_SOLOADER
void mcsm_gxm_state_publish(void) {
    atomic_store_explicit(&published[0], emitted, memory_order_relaxed);
    atomic_store_explicit(&published[1], avoided, memory_order_relaxed);
    atomic_store_explicit(&published[2], invalidations, memory_order_relaxed);
}
void mcsm_gxm_state_snapshot(unsigned values[3]) {
    for (unsigned i = 0; i < 3; ++i)
        values[i] = atomic_load_explicit(&published[i], memory_order_relaxed);
}
#endif
