/* Reuse the pinned driver's existing fragment-completion notifications.
 * No new notification, scene, display callback, query or synchronization wait.
 * vglSwapBuffers increments vgl_framecount BEFORE ending the last scene: its
 * completed notification therefore retires frames strictly below that number.
 * Offscreen sceneReset completions must not retire the rest of the same frame.
 * Only the checked swap call site records a frame boundary.
 */
#include "gpu_completion.h"
#include "gxm_state.h"
#include <psp2/gxm.h>
#include <vitaGL.h>
#include <stdatomic.h>
#include <stddef.h>

extern uint32_t vgl_framecount;
extern SceGxmNotification query_fence;
extern int __real_sceGxmEndScene(SceGxmContext *, const SceGxmNotification *, const SceGxmNotification *);
extern volatile unsigned int *__real_sceGxmGetNotificationRegion(void);

typedef struct { uint32_t frame, token; unsigned valid; } CompletedMarker;
static CompletedMarker markers[8];
static unsigned next_marker;
static volatile unsigned int *region;
static atomic_uint submitted, resets;
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "GPU counters must not lock");
_Static_assert(sizeof(SceGxmNotification) == 8 && offsetof(SceGxmNotification, value) == 4,
               "pinned fragment notification ABI");

volatile unsigned int *__wrap_sceGxmGetNotificationRegion(void) {
    /* Native resetQueries obtains the region immediately before zeroing it.
     * Discard the old epoch even if the driver reuses the same mapped address. */
    for (unsigned i = 0; i < 8; ++i) markers[i].valid = 0;
    next_marker = 0;
    region = __real_sceGxmGetNotificationRegion();
    atomic_fetch_add_explicit(&resets, 1, memory_order_relaxed);
    return region;
}

#ifdef DEBUG_SOLOADER
#include "logger.h"
extern unsigned mcsm_frame_draws(void);
/* Name whoever ends a scene, so a restart on the SAME surfaces (which discards
 * depth in this driver) can be attributed to its caller and its draw count. */
static struct { uintptr_t caller; unsigned draws; uint32_t frame; const void *color; } scene_last;
void mcsm_scene_begin_audit(const void *color, const void *data) {
    (void)data;
    static unsigned restarts, logged, window;
    if (scene_last.color == color && scene_last.frame == vgl_framecount && scene_last.draws) {
        ++restarts;
        if (vgl_framecount - window > 300u) { window = vgl_framecount; logged = 0; }
        if (logged++ < 12u)
            _log_print(LT_WARN, "SCENESPLIT frame=%u at_draw=%u caller=%08x total=%u", vgl_framecount,
                       scene_last.draws, (unsigned)scene_last.caller, restarts);
    }
    scene_last.color = color;
}
#endif

__attribute__((noinline))
int __wrap_sceGxmEndScene(SceGxmContext *context, const SceGxmNotification *vertex,
                         const SceGxmNotification *fragment) {
    mcsm_gxm_state_invalidate();
    const uintptr_t caller = (uintptr_t)__builtin_return_address(0) & ~(uintptr_t)1;
    const uintptr_t swap = (uintptr_t)vglSwapBuffers & ~(uintptr_t)1;
    const int track = caller == swap + 0x8au && fragment == &query_fence &&
                      region && fragment->address == region;
#ifdef DEBUG_SOLOADER
    scene_last.caller = caller; scene_last.draws = mcsm_frame_draws(); scene_last.frame = vgl_framecount;
#endif
    const uint32_t frame = vgl_framecount;
    const uint32_t token = track ? fragment->value : 0;
    const int rc = __real_sceGxmEndScene(context, vertex, fragment);
    if (rc >= 0 && track) {
        markers[next_marker++ & 7u] = (CompletedMarker){frame, token, 1};
        atomic_fetch_add_explicit(&submitted, 1, memory_order_relaxed);
    }
    return rc;
}

int mcsm_gpu_completed_before(uint32_t frame, uint32_t *exclusive_frame) {
    if (!region) return 0;
    /* The GXM notification region is CPU-readable GPU completion memory.
     * Inspect the newest eligible marker first. Values advance on every native
     * EndScene; unsigned subtraction supports wrap. A future/uncompleted token
     * is rejected. Keep the same four-frame horizon as native buffer retirement.
     * Markers never refer to an unsubmitted or failed EndScene. */
    const uint32_t done = *region;
    for (unsigned i = 0; i < 8; ++i) {
        const CompletedMarker *m = &markers[(next_marker - 1u - i) & 7u];
        if (m->valid && frame - m->frame <= 4u && done - m->token < 0x80000000u) {
            /* Order subsequent CPU buffer writes after the GPU completion read,
             * including masters outside the CPU's inner-shareable domain. */
            __asm__ volatile("dmb sy" ::: "memory");
            *exclusive_frame = m->frame;
            return 1;
        }
    }
    return 0;
}

void mcsm_gpu_completion_snapshot(unsigned values[2]) {
    values[0] = atomic_load_explicit(&submitted, memory_order_relaxed);
    values[1] = atomic_load_explicit(&resets, memory_order_relaxed);
}
uint32_t mcsm_gpu_notification_epoch(void) {
    return atomic_load_explicit(&resets,memory_order_acquire);
}
