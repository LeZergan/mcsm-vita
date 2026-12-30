#include "animation_clock.h"
#include "logger.h"
#include "perf_trace.h"
#include "byte_equal.h"
#include "byte_copy.h"
#include <kubridge/kubridge.h>
#include <psp2/kernel/threadmgr.h>
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>
#include <arm_neon.h>

extern uintptr_t so_alloc_arena(so_module *, uintptr_t, uintptr_t, size_t);

_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "reset publication must not lock");
static atomic_uint reset_requested;
static atomic_uint timer[TIMER_COUNTERS];
static uint64_t *native_frame_stamp;
static uint32_t *native_tick_anchor;
static unsigned reset_seen;
static int frame_repaired;
static const uintptr_t *sound_instance;
static atomic_uint audio_policy[5]; /* installed, effective_us, samples, overridden, invalid */
static const volatile uint8_t *native_global_audio_pause;
static atomic_uint paused_heartbeats;
static const uint32_t *native_frame_number;
static const volatile float *native_skeletal_ms;
static const volatile uint32_t *native_skeletal_index;
static atomic_uint heartbeat[7]; /* installed, calls, frame, startup, invalid, last_lag_us, max_lag_us */

/* Observe dispatch latency, but return the native wall-clock sample. The r217
 * frame-start substitution shortened the watchdog allowance by time already
 * spent rendering. Combined with r216's 100ms timeout, it can interrupt speech
 * across ordinary frame hitches. Monitoring must not change that deadline. */
static uint64_t audio_heartbeat_stamp(void) {
    uint64_t now=sceKernelGetSystemTimeWide();
    /* Runs on the audio thread, immediately before native HandleHeartbeat
     * refreshes the deadline. A set flag records an actual native watchdog hold,
     * without inferring speaker starvation from a long render frame. */
    if (native_global_audio_pause && *native_global_audio_pause)
        atomic_fetch_add_explicit(&paused_heartbeats,1,memory_order_relaxed);
    atomic_fetch_add_explicit(&heartbeat[1],1,memory_order_relaxed);
    if (!native_frame_number || !*native_frame_number || !native_frame_stamp) {
        atomic_fetch_add_explicit(&heartbeat[3],1,memory_order_relaxed);
        return now;
    }
    /* Native writes an aligned STRD. Also reject a wrap/torn sample without
     * spinning or taking a lock on the audio thread. */
    const volatile uint32_t *words=(const volatile uint32_t *)native_frame_stamp;
    uint32_t high=words[1],low=words[0],after=words[1];
    uint64_t stamp=((uint64_t)high<<32)|low;
    if (high!=after || !stamp || stamp>now) {
        atomic_fetch_add_explicit(&heartbeat[4],1,memory_order_relaxed);
        return now;
    }
    uint64_t delay=now-stamp;
    unsigned us=delay>UINT32_MAX?UINT32_MAX:(unsigned)delay;
    atomic_store_explicit(&heartbeat[5],us,memory_order_relaxed);
    if (us>atomic_load_explicit(&heartbeat[6],memory_order_relaxed))
        atomic_store_explicit(&heartbeat[6],us,memory_order_relaxed);
    atomic_fetch_add_explicit(&heartbeat[2],1,memory_order_relaxed);
    return now;
}
void mcsm_audio_heartbeat_snapshot(unsigned values[7]) {
    for (unsigned i=0;i<7;++i) values[i]=atomic_load_explicit(&heartbeat[i],memory_order_relaxed);
}
unsigned mcsm_audio_watchdog_paused_heartbeats(void) {
    return atomic_load_explicit(&paused_heartbeats,memory_order_relaxed);
}

/* The singleton and its implementation live on the game thread. Sample here,
 * not in the reporter thread, which could race native SoundSystem teardown.
 * The native setter synchronizes with audio before changing impl+0x600. */
__attribute__((optimize("no-fast-math")))
static void observe_audio_policy(void) {
    if (!sound_instance || !*sound_instance) return;
    uintptr_t implementation=*(const uintptr_t *)*sound_instance;
    if (!implementation) return;
    double seconds=*(const double *)(implementation+0x600u);
    if (!(seconds>=0.0 && seconds<=3600.0)) {
        atomic_fetch_add_explicit(&audio_policy[4],1,memory_order_relaxed);
        return;
    }
    unsigned us=(unsigned)(seconds*1000000.0+0.5);
    atomic_store_explicit(&audio_policy[1],us,memory_order_relaxed);
    atomic_fetch_add_explicit(&audio_policy[2],1,memory_order_relaxed);
    if (us!=1000000u) atomic_fetch_add_explicit(&audio_policy[3],1,memory_order_relaxed);
}
void mcsm_audio_policy_snapshot(unsigned values[5]) {
    for (unsigned i=0;i<5;++i) values[i]=atomic_load_explicit(&audio_policy[i],memory_order_relaxed);
}

/* No replacement frame clock or audio/controller hooks. Vita suspension is
 * handled by rebasing the two native time anchors on the main thread before
 * NewFrame. SDL's port imports use this same microsecond counter and /1000. */
void mcsm_animation_clock_reset(void) {
    atomic_fetch_add_explicit(&reset_requested,1,memory_order_release);
}
void mcsm_animation_clock_begin_frame(void) {
    frame_repaired=0;
    unsigned requested=atomic_load_explicit(&reset_requested,memory_order_acquire);
    if (requested==reset_seen || !native_frame_stamp || !native_tick_anchor) return;
    uint64_t now=sceKernelGetSystemTimeWide();
    *native_frame_stamp=now;
    *native_tick_anchor=(uint32_t)(now/1000u);
    reset_seen=requested;
    frame_repaired=1;
    atomic_fetch_add_explicit(&timer[TIMER_REBASES],1,memory_order_relaxed);
}
/* Read-only telemetry. Never writes the native frame, actual, scale, total,
 * fixed-step, pause or controller fields. Engine NewFrame owns all of them. */
__attribute__((optimize("no-fast-math")))
void mcsm_animation_clock_observe(float step,float actual) {
#ifndef DEBUG_SOLOADER
    (void)step; (void)actual;
    return;
#endif
    if (!mcsm_logging_enabled()) return;
    observe_audio_policy();
    /* EndFrame advanced the two-slot index; NewFrame clears only its current
     * slot. The opposite slot retains the previous frame's completed value. */
    if (native_skeletal_ms && native_skeletal_index) {
        unsigned index=*native_skeletal_index;
        if (index<2u) mcsm_perf_skeletal_ms(native_skeletal_ms[index ^ 1u]);
    }
    atomic_fetch_add_explicit(&timer[TIMER_FRAMES],1,memory_order_relaxed);
    if (!(step>=0.0f && step<=3600.0f && actual>=0.0f && actual<=3600.0f)) return;
    unsigned delivered=(unsigned)(step*1000000.0f);
    atomic_fetch_add_explicit(&timer[TIMER_WALL_US],(unsigned)(actual*1000000.0f),memory_order_relaxed);
    atomic_fetch_add_explicit(&timer[TIMER_STEP_US],delivered,memory_order_relaxed);
    if (delivered>atomic_load_explicit(&timer[TIMER_MAX_STEP_US],memory_order_relaxed))
        atomic_store_explicit(&timer[TIMER_MAX_STEP_US],delivered,memory_order_relaxed);
    if (actual>0.1f) atomic_fetch_add_explicit(&timer[TIMER_HITCHES],1,memory_order_relaxed);
}
int mcsm_animation_clock_repaired(void) {return frame_repaired;}
int mcsm_animation_voice_sync_allowed(void) {return 0;}
void mcsm_game_timer_snapshot(unsigned values[TIMER_COUNTERS]) {
    for (unsigned i=0;i<TIMER_COUNTERS;++i) values[i]=atomic_load_explicit(&timer[i],memory_order_relaxed);
}
void mcsm_animation_clock_snapshot(unsigned values[7]) {
    for (unsigned i=0;i<7;++i) values[i]=0; /* custom clock disabled */
}
void mcsm_animation_recovery_snapshot(unsigned values[2]) {values[0]=values[1]=0;}

static int words_match(so_module *m,uintptr_t p, const uint32_t *expected, unsigned count) {
    if (count>SIZE_MAX/4u || !so_text_range_valid(m,p,count*4u)) return 0;
    const uint32_t *code = (const uint32_t *)p;
    for (unsigned i = 0; i < count; ++i) if (code[i] != expected[i]) return 0;
    return 1;
}

void mcsm_audio_heartbeat_patch(so_module *m) {
#ifndef DEBUG_SOLOADER
    /* Observe-only callsite hook: leave native timestamp sampling direct. */
    (void)m;
    return;
#endif
    /* Diagnostics must not replace the native audio timestamp when disabled. */
    if (!mcsm_logging_enabled()) return;
    if (!m || !native_frame_stamp || atomic_load_explicit(&heartbeat[0],memory_order_relaxed)) return;
    uintptr_t handler=so_symbol(m,"_ZN19SoundSystemInternal11AudioThread7Context15HandleHeartbeatEPKv");
    uintptr_t frame=so_symbol(m,"_ZN7Metrics9mFrameNumE");
    uintptr_t channel=so_symbol(m,"_ZN19SoundSystemInternal11AudioThread7Channel6UpdateEv");
    static const uint32_t handler_words[]={0xe92d4010,0xe1a04000,0xebefdfe0,0xe58403a8,0xe58413ac,0xe8bd8010};
    static const uint32_t unused_position[]={0xe5943000,0xe1a00004,0xe593300c,0xe12fff33,0xe1a00004,0xebfffecc,0xe3500000,0x0a000061};
    if (!handler || !frame || !channel || handler-m->text_base!=0x93ececu ||
        frame-m->text_base!=0x1099350u ||
        channel-m->text_base!=0x939f00u ||
        !words_match(m,handler,handler_words,sizeof(handler_words)/4) ||
        !words_match(m,channel+0x304u,unused_position,sizeof(unused_position)/4)) {
        _log_print(LT_WARN,"AUDIO_HEARTBEAT: native layout mismatch; original heartbeat/query retained");
        return;
    }
    uint32_t code[]={0xe51ff004,(uint32_t)(uintptr_t)audio_heartbeat_stamp};
    uintptr_t site=handler+8u;
    uintptr_t entry=so_alloc_arena(m,0,site,sizeof(code));
    intptr_t displacement=(intptr_t)entry-(intptr_t)site-8;
    if (!entry || (entry&3u) || displacement < -33554432 || displacement > 33554428) {
        _log_print(LT_WARN,"AUDIO_HEARTBEAT: branch island unavailable; original heartbeat/query retained");
        return;
    }
    kuKernelCpuUnrestrictedMemcpy((void *)entry,code,sizeof(code));
    kuKernelFlushCaches((void *)entry,sizeof(code));
    uint32_t branch=0xeb000000u|(((uint32_t)displacement>>2)&0xffffffu);
    native_frame_number=(const uint32_t *)frame;
    kuKernelCpuUnrestrictedMemcpy((void *)site,&branch,4);
    kuKernelFlushCaches((void *)site,4);
    /* Leave Channel::Update and its virtual position query intact. Discarding
     * the return value alone does not prove the FMOD calls have no effects. */
    atomic_store_explicit(&heartbeat[0],1,memory_order_relaxed);
    _log_print(LT_INFO,"AUDIO_HEARTBEAT: dispatch timestamp observed; native channel update and position query retained");
}

/* Keep the native one-second stall policy and script setter. r216's 100ms
 * override caused frame hitches to become audible pauses; matching a simulation
 * delta cap is not sufficient to synchronize asynchronous audio. This initializer
 * now validates and exposes read-only policy telemetry without patching the
 * constructor. Large-hitch synchronization is not claimed solved by this rollback. */
void mcsm_audio_stall_policy_patch(so_module *m) {
#ifndef DEBUG_SOLOADER
    /* This initializer only exposes telemetry; native policy needs no patch. */
    (void)m;
    return;
#endif
    if (!m || atomic_load_explicit(&audio_policy[0],memory_order_relaxed)) return;
    uintptr_t ctor=so_symbol(m,"_ZN19SoundSystemInternal11AudioThread7ContextC2Ev");
    uintptr_t setter=so_symbol(m,"_ZN11SoundSystem28SetAudioThreadPauseThresholdEf");
    uintptr_t singleton=so_symbol(m,"_ZN11SoundSystem10spInstanceE");
    uintptr_t paused=so_symbol(m,"_ZN19SoundSystemInternal11AudioThread7Channel13msGlobalPauseE");
    static const uint32_t init_words[]={
        0xf2c00010,0xe3a0b000,0xe3a03000,0xe284cfd1,0xe2840fd7,
        0xe2841fdd,0xe2842fe3,0xe3a0a000,0xe343bff0,0xe5843344,
        0xe5843348,0xe5843354,0xedc40bea,0xe584335c,0xe5843360,
        0xe584336c,0xe5843374,0xe5843378,0xe584a3a0,0xe584b3a4
    };
    if (!ctor || !setter || ctor-m->text_base!=0x93280cu ||
        setter-m->text_base!=0x924678u || singleton-m->text_base!=0x1067320u ||
        paused-m->text_base!=0x10679a8u ||
        !words_match(m,ctor+0x1f0u,init_words,sizeof(init_words)/4) ||
        !words_match(m,m->text_base+0xc7212cu,(const uint32_t[]){0x3dcccccdu},1) ||
        !words_match(m,setter+0x50u,(const uint32_t[]){0xeef70ac8,0xe2844c06,0xe1a00005,0xedc40b00},4) ||
        !words_match(m,m->text_base+0x937bc8u,(const uint32_t[]){0xedd50be8},1)) {
        _log_print(LT_WARN,"AUDIO_POLICY: native layout mismatch; original stall timeout retained");
        return;
    }
    sound_instance=(const uintptr_t *)singleton;
    native_global_audio_pause=(const volatile uint8_t *)paused;
    atomic_store_explicit(&audio_policy[0],1,memory_order_relaxed);
    _log_print(LT_INFO,"AUDIO_POLICY: native 1s heartbeat timeout restored; constructor and script policy unchanged");
}
void mcsm_animation_scene_patch(so_module *m) {
    static int scene_installed;
    if (!m || scene_installed) return;
    uintptr_t advance = so_symbol(m, "_ZN18PlaybackController7AdvanceEff");
    uintptr_t scene = so_symbol(m, "_ZNK18PlaybackController8GetSceneEv");
    uintptr_t release = so_symbol(m, "_Z17PtrModifyRefCountP5Scenei");
    /* Advance first obtains a Scene Ptr, clears its stack slot, and checks
     * null. The non-null arm then releases that Ptr, repeats GetScene (including
     * recursive GetTopParent and its atomic reference updates), reads scale,
     * and releases the second Ptr. Read scale from the first result instead.
     * This binary's Scene reference helper is a no-op leaf (also checked below),
     * so it contributes no ownership or synchronization. Controller references
     * inside the first GetScene remain native, as does null-scene scale of 1.
     * No scene/controller pointer is cached across calls or frames.
     *
     * Fingerprint the entire selection/ownership block, not just its prologue.
     * The replacement remains in native ARM code, with the original stack,
     * exception scope and callee-saved d8/s17. It changes no dt, flags, fades,
     * time-parent propagation, SetTime calls or controller update count. */
    static const uint32_t expected[] = {
        0xe28d8004,0xe1a01004,0xe1a00008,0xebffffb3,0xe59d0004,
        0xe58d5004,0xe3500000,0x0ef78a00,0x0a00000a,0xe3e01000,
        0xebfad6f9,0xe1a00008,0xe1a01004,0xebffffa9,0xe59d3004,
        0xe3e01000,0xe1a00003,0xedd38a07,0xe58d5004,0xebfad6f0
    };
    if (!advance || !scene || !release ||
        advance - m->text_base != 0xced990u || scene - m->text_base != 0xced8bcu ||
        release - m->text_base != 0xba35f0u ||
        !words_match(m,release, (const uint32_t[]){0xe12fff1e}, 1) ||
        !words_match(m,advance + 0x4cu, expected, sizeof(expected) / sizeof(expected[0]))) {
        _log_print(LT_WARN, "ANIMSCENE: native layout mismatch; original scene lookup retained");
        return;
    }
    static const uint32_t code[] = {
        0xedd08a07, /* ceda00: vldr s17,[r0,#28] -- first scene result's scale */
        0xea000008  /* ceda04: b ceda2c -- native dt/scale/fades/SetTime path */
    };
    kuKernelCpuUnrestrictedMemcpy((void *)(advance + 0x70u), code, sizeof(code));
    kuKernelFlushCaches((void *)(advance + 0x70u), sizeof(code));
    scene_installed = 1;
    _log_print(LT_INFO, "ANIMSCENE: one scene lookup per Advance; redundant parent traversal and reference updates removed; native timing retained");
}


/* One fingerprint shared by all matrix optimizations. Matrix replacement must
 * run AFTER the palette/transform guards that verify these original bytes. */
static const uint32_t matrix_multiply_words[] = {
    0xed2d8b10,0xec910b10,0xecb28b08,0xf3e80940,0xf3e82942,0xf3e84944,
    0xf3e86946,0xecb2cb04,0xf3ea0160,0xf3ea2162,0xf3ea4164,0xf3ea6166,
    0xec92eb04,0xf3ec0141,0xf3ec2143,0xf3ec4145,0xf3ec6147,0xf3ee0161,
    0xf3ee2163,0xf3ee4165,0xf3ee6167,0xecc00b10,0xecbd8b10,0xe12fff1e,
};

/* Software skinning constructs a temporary bone palette before consuming it.
 * Every entry in the second loop is fully assigned by a matrix copy, a matrix
 * product, or its own identity fallback. The preceding identity constructor
 * loop is therefore dead work. The scaled arm also materializes a product on
 * the stack only to copy all 64 bytes to the final palette; direct output uses
 * the same native NEON multiplication with the same operands and arithmetic.
 * No pose, bone, vertex, interpolation, timing or update is skipped. */
void mcsm_animation_skin_patch(so_module *m) {
    static int skin_installed;
    if (!m || skin_installed) return;
    uintptr_t skin = so_symbol(m, "_ZN17RenderObject_Mesh18DoSoftwareSkinningEP16RenderJobManagerR21RenderFrameUpdateListRNS_12MeshInstanceEP16SkeletonInstance");
    uintptr_t identity = so_symbol(m, "_ZN7Matrix48IdentityEv");
    uintptr_t multiply = so_symbol(m, "_ZNK7Matrix4mlERKS_");
    /* Complete allocation/constructor/assignment region and both matrix
     * callees, including identity constants. Guard every branch and store
     * establishing full assignment; do not infer it from function names. */
    static const uint32_t palette_words[] = {
        0xe51b3098,0xe3a05000,0xe51b10a0,0xe59331d8,0xe2812018,0xe591001c,
        0xe50b20e4,0xe1a06002,0xe50b3094,0xe1a04303,0xea000003,0xe51b30a0,
        0xe2806008,0xe5900008,0xe5835020,0xe3500000,0x0a00019d,0xe51b30a0,
        0xe5933020,0xe283300f,0xe3c3300f,0xe5901000,0xe0842003,0xe1520001,
        0xcafffff1,0xe51b1094,0xe2833020,0xe0803003,0xe50b30c0,0xe51b30a0,
        0xe3510000,0xc51b40c0,0xc3a05000,0xe583001c,0xe5832020,0xda000008,
        0xe3540000,0x0a000001,0xe1a00004,0xebfec8af,0xe51b3094,0xe2855001,
        0xe2844040,0xe1550003,0x1afffff6,0xe51b3094,0xe3530000,0x0a000045,
        0xe24b308c,0xe3a07000,0xe50b30a4,0xe3a06000,0xe51b50c0,0xea000025,
        0xe51b3090,0xe593104c,0xe51b30b4,0xe7912102,0xe59331f4,0xe0833402,
        0xe5d32024,0xe3520000,0x1a000033,0xe593105c,0xe5932060,0xe51b009c,
        0xe5933064,0xebfecee7,0xe51b00a4,0xe1a02004,0xe51b109c,0xebfecdf4,
        0xe51be0a4,0xe1a0c005,0xe8be000f,0xe8ac000f,0xe8be000f,0xe8ac000f,
        0xe8be000f,0xe8ac000f,0xe89e000f,0xe88c000f,0xeef77a00,0xe51b3094,
        0xe2866001,0xe585700c,0xe2855040,0xe1560003,0xe5057024,0xe5057014,
        0xed457a01,0x0a000019,0xe51b3098,0xe51b2090,0xe5991014,0xe59331e0,
        0xe592c15c,0xe0833206,0xe5920044,0xe5932008,0xe79c4106,0xe1520000,
        0xe0814304,0x3affffcd,0xe51b30c0,0xe083c306,0xe8b4000f,0xe8ac000f,
        0xe8b4000f,0xe8ac000f,0xe8b4000f,0xe8ac000f,0xe894000f,0xe88c000f,
        0xeaffffde,0xe1a00005,0xebfec862,0xeaffffdb,
    };
    static const uint32_t identity_words[] = {
        0xeddf6b0e,0xeddf7b0f,0xeddf4b10,0xeddf5b11,0xeddf2b12,0xeddf3b13,
        0xeddf0b14,0xeddf1b15,0xf4406adf,0xedc04b04,0xedc05b06,0xedc02b08,
        0xedc03b0a,0xedc00b0c,0xedc01b0e,0xe12fff1e,0x3f800000,0x00000000,
        0x00000000,0x00000000,0x00000000,0x3f800000,0x00000000,0x00000000,
        0x00000000,0x00000000,0x3f800000,0x00000000,0x00000000,0x00000000,
        0x00000000,0x3f800000,
    };
    if (!skin || !identity || !multiply ||
        skin - m->text_base != 0xac856cu ||
        identity - m->text_base != 0xa7aaa0u ||
        multiply - m->text_base != 0xa7c034u ||
        !words_match(m,skin+0x1d4u, palette_words, sizeof(palette_words)/4) ||
        !words_match(m,identity, identity_words, sizeof(identity_words)/4) ||
        !words_match(m,multiply, matrix_multiply_words, sizeof(matrix_multiply_words)/4)) {
        _log_print(LT_WARN, "SKINPALETTE: native layout mismatch; original palette construction retained");
        return;
    }
    const uint32_t skip_constructors = 0xea000007; /* ac87d0 -> ac87f4 */
    const uint32_t direct_product = 0xe1a00005;    /* ac8850: mov r0,r5 */
    const uint32_t skip_copy = 0xea000008;        /* ac8860 -> ac8888 */
    kuKernelCpuUnrestrictedMemcpy((void *)(skin+0x264u), &skip_constructors, 4);
    kuKernelCpuUnrestrictedMemcpy((void *)(skin+0x2e4u), &direct_product, 4);
    kuKernelCpuUnrestrictedMemcpy((void *)(skin+0x2f4u), &skip_copy, 4);
    kuKernelFlushCaches((void *)(skin+0x264u), 4);
    kuKernelFlushCaches((void *)(skin+0x2e4u), 4);
    kuKernelFlushCaches((void *)(skin+0x2f4u), 4);
    skin_installed = 1;
    _log_print(LT_INFO, "SKINPALETTE: redundant identity pass and scaled matrix copy removed; all bone assignments and native math retained");
}

/* Both scaled MatrixTransformation overloads compute a full matrix into a
 * stack temporary, then copy it to the caller's destination before adding
 * translation. The native multiply loads all operands before its output store,
 * so it can write directly to that destination. Keep the original multiply,
 * scale/rotation construction and translation instructions, including their
 * floating-point rounding and alias order. No unit-scale shortcut or new math.
 * PrepareLinearBoneArray calls the float overload once for every prepared bone.
 * Both complete functions and the multiply are checked before any write. */
void mcsm_animation_transform_patch(so_module *m) {
    static int transform_installed;
    if (!m || transform_installed) return;
    uintptr_t uniform = so_symbol(m, "_Z20MatrixTransformationP7Matrix4fRK10QuaternionRK7Vector3");
    uintptr_t vector = so_symbol(m, "_Z20MatrixTransformationP7Matrix4RK7Vector3RK10QuaternionS3_");
    uintptr_t multiply = so_symbol(m, "_ZNK7Matrix4mlERKS_");
    static const uint32_t transform_uniform_words[] = {
        0xe92d49f0,0xe28db018,0xe24dd044,0xe24dd090,0xe1a05000,0xe28d400f,
        0xe1a08002,0xe3c4400f,0xe1a06003,0xe2847040,0xe1a00007,0xebffff87,
        0xe1a00004,0xe1a01008,0xebffffab,0xe1a02004,0xe24b405c,0xe1a01007,
        0xe1a00004,0xebfffea3,0xe1a0c004,0xe8bc000f,0xe1a0e005,0xe8ae000f,
        0xe8bc000f,0xe8ae000f,0xe8bc000f,0xe8ae000f,0xe89c000f,0xe88e000f,
        0xedd57a0c,0xedd66a00,0xed957a0d,0xee776aa6,0xedd57a0e,0xedc56a0c,
        0xedd66a01,0xee377a26,0xed857a0d,0xed967a02,0xee777a87,0xedc57a0e,
        0xe24bd018,0xe8bd89f0,
    };
    static const uint32_t transform_vector_words[] = {
        0xe92d49f0,0xe28db018,0xe24dd044,0xe24dd090,0xe1a0c001,0xe28d400f,
        0xe1a05000,0xe3c4400f,0xe1a06003,0xe2847040,0xe59c3008,0xe1a08002,
        0xe5911000,0xe59c2004,0xe1a00007,0xebffff6a,0xe1a00004,0xe1a01008,
        0xebffff7b,0xe1a02004,0xe24b405c,0xe1a01007,0xe1a00004,0xebfffe73,
        0xe1a0c004,0xe8bc000f,0xe1a0e005,0xe8ae000f,0xe8bc000f,0xe8ae000f,
        0xe8bc000f,0xe8ae000f,0xe89c000f,0xe88e000f,0xedd57a0c,0xedd66a00,
        0xed957a0d,0xee776aa6,0xedd57a0e,0xedc56a0c,0xedd66a01,0xee377a26,
        0xed857a0d,0xed967a02,0xee777a87,0xedc57a0e,0xe24bd018,0xe8bd89f0,
    };
    if (!uniform || !vector || !multiply ||
        uniform-m->text_base != 0xa7c554u || vector-m->text_base != 0xa7c604u ||
        multiply-m->text_base != 0xa7c034u ||
        !words_match(m,uniform, transform_uniform_words, sizeof(transform_uniform_words)/4) ||
        !words_match(m,vector, transform_vector_words, sizeof(transform_vector_words)/4) ||
        !words_match(m,multiply, matrix_multiply_words, sizeof(matrix_multiply_words)/4)) {
        _log_print(LT_WARN, "ANIMTRANSFORM: native layout mismatch; original matrix copies retained");
        return;
    }
    const uint32_t direct_output = 0xe1a00005; /* mov r0,r5: caller's matrix */
    const uint32_t skip_copy = 0xea000008;     /* b +0x28: translation loads */
    kuKernelCpuUnrestrictedMemcpy((void *)(uniform+0x48u), &direct_output, 4);
    kuKernelCpuUnrestrictedMemcpy((void *)(uniform+0x50u), &skip_copy, 4);
    kuKernelCpuUnrestrictedMemcpy((void *)(vector+0x58u), &direct_output, 4);
    kuKernelCpuUnrestrictedMemcpy((void *)(vector+0x60u), &skip_copy, 4);
    kuKernelFlushCaches((void *)(uniform+0x48u), 12);
    kuKernelFlushCaches((void *)(vector+0x58u), 12);
    transform_installed = 1;
    _log_print(LT_INFO, "ANIMTRANSFORM: native matrix products write directly to output; redundant bone transform copies removed; math and timing retained");
}

void mcsm_animation_clock_patch(so_module *m) {
    if (!m || native_frame_stamp) return;
    uintptr_t metrics=so_symbol(m,"_ZN7Metrics8NewFrameEf");
    uintptr_t stamp=so_symbol(m,"_ZN7Metrics11mFrameStampE");
    uintptr_t ticks=so_symbol(m,"_ZN7Metrics17mTimeGetTimeValueE");
    /* Validate the native anchor reads/stores, not an inferred reset flag.
     * Metrics::mbReset only resets averages in this binary; it does not rebase
     * elapsed time. No native instruction is patched by this initializer. */
    if (!metrics || metrics-m->text_base!=0xc71d58u ||
        stamp-m->text_base!=0x109c498u || ticks-m->text_base!=0x109c5d8u ||
        !words_match(m,metrics+0x88u,(const uint32_t[]){0xebe31762,0xe5973000,0xe0630000},3) ||
        !words_match(m,metrics+0xd0u,(const uint32_t[]){0xe1c600f0},1) ||
        !words_match(m,metrics+0x308u,(const uint32_t[]){0xebe31305,0xe1c620d0},2)) {
        _log_print(LT_WARN,"ANIMCLOCK: native anchor layout mismatch; resume rebase unavailable");
        return;
    }
    native_frame_stamp=(uint64_t *)stamp;
    native_tick_anchor=(uint32_t *)ticks;
    uintptr_t skel=so_symbol(m,"_ZN7Metrics18mSkelAnimFrameTimeE");
    uintptr_t index=so_symbol(m,"_ZN7Metrics23mSkelAnimFrameTimeIndexE");
    if (skel-m->text_base==0x1084ad8u && index-m->text_base==0x1084bacu) {
        native_skeletal_ms=(const volatile float *)skel;
        native_skeletal_index=(const volatile uint32_t *)index;
    }
    _log_print(LT_INFO,"ANIMCLOCK: native Metrics timing; Vita suspend rebases native anchors only; no audio-time override");
}

/* The clip is shared, but its bone mapping and decoder ring belong to a
 * controller. Native ComputeValue compared a clip-global mirror byte, then
 * rewrote local maps without resizing them or invalidating the cached frames.
 * Keep local mirror/skeleton/mask data after the native uint16 mapping array. Native
 * destruction still frees exactly the allocation base; the 40-byte pool object
 * and all codec layouts remain unchanged. Ordinary evaluation is one comparison
 * with no allocation, lock, global table or live instruction rewriting. */
typedef struct { int *data; int bytes; int heap; } PoseTemp;
typedef struct {
    uint16_t *mapping;
    uint16_t *groups;
    void *ring;
    unsigned bones;
    uint32_t codec[6];
} PoseContext;
_Static_assert(sizeof(PoseContext)==40, "native pose pool ABI");
static void (*pose_temp_allocate)(PoseTemp *,int,int);
static void (*pose_temp_free)(PoseTemp *);
static int (*pose_bone_mapping)(void *,void *,int,const float *,PoseTemp *,PoseTemp *,int);
static void (*pose_simd_mapping)(void *,PoseTemp *,int,PoseContext *,PoseTemp *,int);
static void *(*pose_new_array)(unsigned);
static void *(*pose_new_aligned)(unsigned,int,unsigned);
static void (*pose_delete_array)(void *);
static void (*pose_constructor)(PoseContext *);
static void (*pose_destructor)(PoseContext *);

typedef struct { unsigned mirror; const void *skeleton; unsigned count; const void *packed; } PoseBinding;
_Static_assert(sizeof(PoseBinding)==16,"native binding tail ABI");
/* Native interpolated channels, before output mapping/contribution handling. */
#define POSE_SAMPLE_MAX_BONES 128u
static unsigned pose_sample_enabled;
static unsigned pose_binding_installed;
/* ★ THIS CACHE HAD NO TELEMETRY AT ALL. It sits on
 * CompressedSkeletonPoseKeys::ComputeValue -- the decoder inside the
 * mSkelAnimFrameTime that the 2026-11-01 device log shows going 2.3ms ->
 * 10.2ms per frame across exactly the windows that fall off 30fps -- and
 * nothing anywhere reported whether it ever hit. This project has shipped
 * three installed-but-never-running optimisations already (the VBOPT
 * staging owner, vitaGL's stubbed scratch pool, the drifting shader key),
 * so 'installed' is not evidence.
 *
 * Note what a hit REQUIRES: an exact (time, mirror, epoch) match. A
 * character playing an animation has a different time every frame, so the
 * local cache can only hit on a held pose; the cross-controller `shared`
 * path is the one that matters for crowds, and these counters are the only
 * way to find out whether crowd characters really share a clip at the same
 * offset. denied_bones says whether the 128-bone cap is what excludes them.
 *
 * Plain unsigned, NOT atomics: relaxed atomic_fetch_add is an LDREX/STREX
 * retry loop on Cortex-A9, and this runs per animated channel per frame --
 * the same reason launch_state_mark_draw uses load+store. A lost increment
 * cannot change any verdict these numbers are read for.
 *
 * ☠ AND NOTHING IS COUNTED ON THE HIT PATH. arm_bulk_cache_revision pins the
 * executed-instruction count of these paths against a frozen r270 baseline and
 * refuses any increase -- it caught the first version of this telemetry making
 * a local hit five instructions dearer, which is precisely the creep it exists
 * to stop. So every counter here sits where the native decode is about to run
 * anyway, next to a 1168-byte function, and `misses` answers the real question
 * on its own: how often the expensive decode still happens. A cache that is
 * working shows few misses; one that never matches shows a miss per channel per
 * frame. Hit counts would be arithmetic, not evidence. */
static unsigned pose_stat_miss, pose_stat_ineligible, pose_stat_epoch_abort;
static unsigned pose_stat_denied_bones, pose_stat_max_bones;
void mcsm_pose_sample_snapshot(unsigned values[5]) {
    values[0]=pose_stat_miss;        values[1]=pose_stat_ineligible;
    values[2]=pose_stat_epoch_abort; values[3]=pose_stat_denied_bones;
    values[4]=pose_stat_max_bones;
}
typedef struct { uint32_t time,mirror,epoch,valid,pending_time,pending_mirror,pending_epoch; } PoseSample;
static PoseSample *pose_sample(PoseContext *ctx) {
    if (!ctx->mapping || !ctx->bones || ctx->bones>POSE_SAMPLE_MAX_BONES) return NULL;
    PoseBinding *b=(PoseBinding *)(ctx->mapping+ctx->bones);
    if (!(b->mirror&0x80000000u)) return NULL;
    return (PoseSample *)((uint32_t *)(b+1)+(b->count+31u)/32u);
}
static void *pose_sample_data(PoseSample *sample) {
    return (void *)(((uintptr_t)(sample+1)+15u)&~(uintptr_t)15u);
}
/* Compare native >0 selection, rather than float magnitudes: changing a fade
 * without changing selected joints does not invalidate decoded frames. Exact
 * bitsets avoid hash collisions. VCGT preserves NaN/zero semantics despite the
 * loader's global fast-math option; the short tail has ordinary IEEE compares. */
__attribute__((optimize("no-fast-math")))
static uint32_t pose_mask_word(const float *weights,unsigned start,unsigned count) {
    uint32_t word=0;
    unsigned end=count-start>32u?start+32u:count;
    unsigned i=start;
    for (;i+4u<=end;i+=4u) {
        uint32x4_t m=vcgtq_f32(vld1q_f32(weights+i),vdupq_n_f32(0.0f));
        unsigned bits=(vgetq_lane_u32(m,0)&1u)|((vgetq_lane_u32(m,1)&1u)<<1)|
                      ((vgetq_lane_u32(m,2)&1u)<<2)|((vgetq_lane_u32(m,3)&1u)<<3);
        word|=bits<<(i-start);
    }
    for (;i<end;++i) if (weights[i]>0.0f) word|=1u<<(i-start);
    return word;
}

/* Same native name lookup, group selection and SIMD mapping. Allocate from the
 * active group count EACH time, including transitions to/from zero groups.
 * Publish the decode count only after every required allocation succeeds. */
static void pose_build(void *value,PoseContext *ctx,void *skeleton,
                       const float *weights,int mirrored,PoseContext *old) {
    PoseTemp map={0,0,-1},groups={0,0,-1};
    ctx->bones=0;
    const uint8_t *packed=*(const uint8_t **)((uint8_t *)value+20);
    unsigned count=*(const unsigned *)(packed+96);
    unsigned joints=skeleton?*(const unsigned *)((const uint8_t *)skeleton+8):0;
    /* Native codec maps use uint16 indices and groups of four channels. */
    if (!count || count>65532u || (count&3u) || !joints || joints>65532u || !weights) return;
    pose_temp_allocate(&map,(int)(count*4u),4);
    pose_temp_allocate(&groups,(int)count,4);
    if (!map.data || !groups.data) goto done;
    /* Native mapping fully initializes both scratch arrays before reading. */
    int active=pose_bone_mapping(value,skeleton,mirrored,weights,&map,&groups,(int)count);
    if (active<0 || (unsigned)active>count/4u) goto done;
    unsigned n=(unsigned)active;
    int reuse=old && old->mapping && old->bones==n*4u;
    if (reuse) {
        const PoseBinding *previous=(const PoseBinding *)(old->mapping+old->bones);
        reuse=previous->packed==packed;
        unsigned at=0;
        for (unsigned i=0;reuse && i<count/4u;++i)
            if (groups.data[i]>0 && old->groups[at++]!=i*4u) reuse=0;
    }
    /* A changed compact group list changes the ring stride/channel order.
     * Release that unusable ring before allocating its replacement. */
    if (old && !reuse && old->ring) {pose_delete_array(old->ring);old->ring=0;}
    unsigned mask_words=(joints+31u)/32u;
    unsigned sample_bytes=pose_sample_enabled && n && n*4u<=POSE_SAMPLE_MAX_BONES ? sizeof(PoseSample)+15u+n*112u : 0u;
    if (n*4u>pose_stat_max_bones) pose_stat_max_bones=n*4u;
    if (pose_sample_enabled && n && !sample_bytes) ++pose_stat_denied_bones;
    ctx->mapping=pose_new_aligned(n*8u+sizeof(PoseBinding)+mask_words*4u+sample_bytes,-1,32);
    if (!ctx->mapping && sample_bytes) {
        /* Optional reuse storage must not turn a viable native pose into OOM. */
        sample_bytes=0;
        ctx->mapping=pose_new_aligned(n*8u+sizeof(PoseBinding)+mask_words*4u,-1,32);
    }
    if (!ctx->mapping) goto done;
    if (n) {
        ctx->groups=pose_new_array(n*2u);
        if (!reuse) ctx->ring=pose_new_aligned(n*448u,-1,32);
        if (!ctx->groups || (!reuse && !ctx->ring)) {
            if (ctx->ring) pose_delete_array(ctx->ring);
            if (ctx->groups) pose_delete_array(ctx->groups);
            pose_delete_array(ctx->mapping);
            ctx->mapping=0;ctx->groups=0;ctx->ring=0;
            goto done;
        }
        if (reuse) {
            ctx->ring=old->ring;old->ring=0;
            memcpy(ctx->codec,old->codec,sizeof(ctx->codec));
        } else memset(ctx->ring,0,n*448u);
        pose_simd_mapping(value,&groups,active,ctx,&map,(int)(n*4u));
    }
    ctx->bones=n*4u;
    /* Binding tail is aligned because native mapping size is 8*groups. */
    PoseBinding *binding=(PoseBinding *)(ctx->mapping+ctx->bones);
    *binding=(PoseBinding){(unsigned)(mirrored!=0)|(sample_bytes?0x80000000u:0u),skeleton,joints,packed};
    uint32_t *mask=(uint32_t *)(binding+1);
    for (unsigned i=0;i<mask_words;++i) mask[i]=pose_mask_word(weights,i*32u,joints);
    if (sample_bytes) memset(mask+mask_words,0,sizeof(PoseSample));
done:
    pose_temp_free(&groups);
    pose_temp_free(&map);
}

static void pose_initialize(void *value,PoseContext *ctx,void *skeleton,
                            const float *weights,int mirrored) {
    pose_build(value,ctx,skeleton,weights,mirrored,0);
}

static void pose_prepare(PoseContext *ctx,void *value,void *destination,int mirrored) {
    const void *skeleton=*(const void **)((uint8_t *)destination+32);
    const float *weights=*(const float **)((uint8_t *)destination+8);
    unsigned joints=skeleton?*(const unsigned *)((const uint8_t *)skeleton+8):0;
    if (ctx->mapping && weights) {
        const PoseBinding *binding=(const PoseBinding *)(ctx->mapping+ctx->bones);
        if ((binding->mirror&1u)==(unsigned)mirrored && binding->skeleton==skeleton && binding->count==joints &&
            binding->packed==*(const void **)((const uint8_t *)value+20)) {
            const uint32_t *mask=(const uint32_t *)(binding+1);
            unsigned words=(joints+31u)/32u,i=0;
            for (;i<words;++i) if (mask[i]!=pose_mask_word(weights,i*32u,joints)) break;
            if (i==words) return;
        }
    }
    /* Preserve decoded frames only for the identical packed data and compact
     * codec-group list. Mirror/skeleton/output-map changes alone do not change
     * the packed channels. This avoids re-decoding a long clip from frame zero.
     * A changed group list resets the native cursor/scales and ring together. */
    PoseContext next;
    pose_constructor(&next);
    pose_build(value,&next,(void *)skeleton,weights,mirrored,ctx);
    pose_destructor(ctx);
    *ctx=next;
}

static int pose_fingerprint(so_module *m,uintptr_t p,unsigned bytes,uint32_t expected) {
    if (!so_text_range_valid(m,p,bytes)) return 0;
    uint32_t hash=2166136261u;
    const uint8_t *data=(const uint8_t *)p;
    for (unsigned i=0;i<bytes;++i) hash=(hash^data[i])*16777619u;
    return hash==expected;
}

void mcsm_animation_pose_patch(so_module *m) {
    if (!m || pose_binding_installed) return;
    uintptr_t init=so_symbol(m,"_ZN26CompressedSkeletonPoseKeys18_InitializeContextEP29CompressedSkeletonPoseContextP8SkeletonPKfb");
    uintptr_t compute=so_symbol(m,"_ZN26CompressedSkeletonPoseKeys12ComputeValueEPvP18PlaybackControllerfPKf");
    uintptr_t mapping=so_symbol(m,"_ZN26CompressedSkeletonPoseKeys22_InitializeBoneMappingEP8SkeletonbPKfR9TempArrayIiES6_i");
    uintptr_t simd=so_symbol(m,"_ZN26CompressedSkeletonPoseKeys20_InitializeSimdBonesER9TempArrayIiEiP29CompressedSkeletonPoseContextS2_i");
    uintptr_t ctor=so_symbol(m,"_ZN29CompressedSkeletonPoseContextC1Ev");
    uintptr_t dtor=so_symbol(m,"_ZN29CompressedSkeletonPoseContextD1Ev");
    if (init-m->text_base!=0x916d28u || compute-m->text_base!=0x917910u ||
        mapping-m->text_base!=0x916b68u || simd-m->text_base!=0x916c90u ||
        ctor-m->text_base!=0x9169a0u || dtor-m->text_base!=0x916a64u ||
        !pose_fingerprint(m,init,544,0x51fd5e39u) ||
        !pose_fingerprint(m,mapping,296,0x9dfbf1a2u) ||
        !pose_fingerprint(m,simd,152,0xbb2a438du) ||
        !pose_fingerprint(m,ctor,56,0xd2e12886u) ||
        !pose_fingerprint(m,dtor,100,0x73d7410cu) ||
        !pose_fingerprint(m,compute+0x88u,324,0xa426d075u) ||
        !words_match(m,compute+0xd78u,(const uint32_t[]){0xe1a09000u,
            0xeb000000u|(((uint32_t)(ctor-(compute+0xd7cu)-8u)>>2)&0xffffffu)},2)) {
        _log_print(LT_WARN,"POSECONTEXT: native fingerprint mismatch; retain original code");
        return;
    }
    pose_temp_allocate=(void *)so_symbol(m,"_ZN10TempBuffer8AllocateEii");
    pose_temp_free=(void *)so_symbol(m,"_ZN10TempBuffer4FreeEv");
    pose_new_array=(void *)so_symbol(m,"_Znaj");
    pose_new_aligned=(void *)so_symbol(m,"_Znaj11AlignedHeap");
    pose_delete_array=(void *)so_symbol(m,"_ZdaPv");
    if (!pose_temp_allocate || !pose_temp_free || !pose_new_array ||
        !pose_new_aligned || !pose_delete_array) return;
    pose_bone_mapping=(void *)mapping;pose_simd_mapping=(void *)simd;
    pose_constructor=(void *)ctor;pose_destructor=(void *)dtor;
    /* At compute+88 the context is r9, time has been saved, and SP is aligned.
     * Preserve all native callee-saved integer/VFP registers through AAPCS.
     * Both ordinary and changed mappings resume at the original NEON decoder.
     * The null-context arm remains native and calls our initializer once. */
    uint32_t code[]={
        0xe1a00009,0xe59d112c,0xe59d214c,0xe59d3138,
        0xe59fc008,0xe12fff3c,0xe51ff004,(uint32_t)(compute+0x1ccu),
        (uint32_t)(uintptr_t)pose_prepare
    };
    uintptr_t site=compute+0x88u;
    uintptr_t island=so_alloc_arena(m,0,site,sizeof(code));
    intptr_t delta=(intptr_t)island-(intptr_t)site-8;
    if (!island || (island&3u) || delta < -33554432 || delta > 33554428) return;
    /* Native GPool::Alloc can return NULL. That arm previously constructed
     * and initialized a 40-byte context through address zero. Treat the clip
     * like its existing zero-frame early return; no context is published and
     * the next evaluation can retry after memory becomes available. */
    uint32_t oom_code[]={0xe1a09000u,0xe3590000u,0x059ff010u,0xe59fc010u,
        0xe12fff3cu,0xe51ff004u,(uint32_t)(compute+0xd80u),0xe1a00000u,
        (uint32_t)(compute+0x28u),(uint32_t)ctor};
    uintptr_t oom_site=compute+0xd78u;
    uintptr_t oom_island=so_alloc_arena(m,0,oom_site,sizeof(oom_code));
    intptr_t oom_delta=(intptr_t)oom_island-(intptr_t)oom_site-8;
    if (!oom_island || (oom_island&3u) || oom_delta < -33554432 || oom_delta > 33554428) return;
    kuKernelCpuUnrestrictedMemcpy((void *)oom_island,oom_code,sizeof(oom_code));
    kuKernelFlushCaches((void *)oom_island,sizeof(oom_code));
    kuKernelCpuUnrestrictedMemcpy((void *)island,code,sizeof(code));
    kuKernelFlushCaches((void *)island,sizeof(code));
    /* Publish only after every prerequisite and the complete island are ready,
     * before engine workers start. Never unpatch/repatch a running function. */
    (void)hook_addr(init,(uintptr_t)pose_initialize);
    kuKernelFlushCaches((void *)init,8);
    uint32_t branch=0xea000000u|(((uint32_t)delta>>2)&0xffffffu);
    kuKernelCpuUnrestrictedMemcpy((void *)site,&branch,4);
    kuKernelFlushCaches((void *)site,4);
    branch=0xea000000u|(((uint32_t)oom_delta>>2)&0xffffffu);
    kuKernelCpuUnrestrictedMemcpy((void *)oom_site,&branch,4);
    kuKernelFlushCaches((void *)oom_site,4);
    pose_binding_installed=1;
    _log_print(LT_INFO,"POSECONTEXT: controller-local mirror/skeleton/selection cache; resized maps and reset native decode ring on binding changes");
}

/* Eight bounded shared samples (about 30 KiB), with no wait on contention.
 * Exact time bits, frame, mirror and compact groups govern sharing. Animation
 * serialization/unload invalidates before touching the original packed data.
 * Each context owns its hit copy: no cached controller or scratch pointers. */
typedef struct {
    const void *packed;
    uint32_t time,mirror,epoch,frame,bones,valid;
    uint16_t groups[POSE_SAMPLE_MAX_BONES/4u];
    unsigned char vectors[POSE_SAMPLE_MAX_BONES*28u] __attribute__((aligned(16)));
} SharedPoseSample;
static SharedPoseSample pose_samples[8];
static atomic_uint pose_sample_epoch=ATOMIC_VAR_INIT(1u);
static atomic_flag pose_sample_gate=ATOMIC_FLAG_INIT;
static const uint32_t *pose_sample_frame;
static unsigned pose_sample_slot(const void *packed,uint32_t time,unsigned mirror,unsigned bones) {
    uint32_t h=(uint32_t)((uintptr_t)packed>>5)^time^(time>>16)^(mirror<<8)^bones;
    h^=h>>16;h*=0x7feb352du;h^=h>>15;return h&7u;
}
static void (*pose_native_output)(void *,PoseContext *,void *,const void *,const float *);
static unsigned (*pose_native_serialize)(void *,void *,int);
static void (*pose_native_animation_destroy)(void *);
static unsigned (*pose_native_animation_serialize)(void *,void *,void *,void *);
static uintptr_t pose_sample_resume __attribute__((used));
static uintptr_t pose_sample_return __attribute__((used));

static unsigned pose_serialize_in(void *value,void *context,int version) {
    atomic_fetch_add_explicit(&pose_sample_epoch,1,memory_order_acq_rel);
    return pose_native_serialize(value,context,version);
}
static void pose_animation_destroy(void *animation) {
    atomic_fetch_add_explicit(&pose_sample_epoch,1,memory_order_acq_rel);
    pose_native_animation_destroy(animation);
}
static unsigned pose_animation_serialize(void *object,void *type,void *member,void *stream) {
    atomic_fetch_add_explicit(&pose_sample_epoch,1,memory_order_acq_rel);
    return pose_native_animation_serialize(object,type,member,stream);
}

/* Keep shared lookup/comparison/copy off the controller-local hit path. Native
 * scalar comparison remains preferable for group keys shorter than16bytes. */
__attribute__((noinline))
static int pose_sample_shared(PoseContext *ctx,PoseSample *local,void *value,
                              unsigned mirrored,uint32_t time,uint32_t epoch) {
    int hit=0;
    if (!atomic_flag_test_and_set_explicit(&pose_sample_gate,memory_order_acquire)) {
        const void *packed=*(const void **)((const uint8_t *)value+20);
        const uint32_t frame=*pose_sample_frame;
            const SharedPoseSample *s=&pose_samples[pose_sample_slot(packed,time,mirrored,ctx->bones)];
            if (s->valid && s->epoch==epoch && s->frame==frame && s->packed==packed &&
                s->time==time && s->mirror==mirrored && s->bones==ctx->bones &&
                (ctx->bones<32u ? !memcmp(s->groups,ctx->groups,ctx->bones/2u) :
                    mcsm_bytes_equal(s->groups,ctx->groups,ctx->bones/2u))) {
                mcsm_copy_bytes(pose_sample_data(local),s->vectors,ctx->bones*28u);
                local->time=time;local->mirror=mirrored;local->epoch=epoch;local->valid=1;
                hit=1;
            }
        atomic_flag_clear_explicit(&pose_sample_gate,memory_order_release);
    }
    return hit;
}

__attribute__((used,noinline))
static int pose_sample_begin(PoseContext *ctx,void *value,void *destination,
                             unsigned mirrored,uint32_t time,const float *weights) {
    PoseSample *local=pose_sample(ctx);
    if (!local) { ++pose_stat_ineligible; return 0; }
    const uint32_t epoch=atomic_load_explicit(&pose_sample_epoch,memory_order_acquire);
    int hit=local->valid && local->epoch==epoch && local->time==time && local->mirror==mirrored;
    if (!hit) hit=pose_sample_shared(ctx,local,value,mirrored,time,epoch);
    local->pending_time=time;local->pending_mirror=mirrored;
    local->pending_epoch=epoch;
    if (!hit) { ++pose_stat_miss; return 0; }
    if (epoch!=atomic_load_explicit(&pose_sample_epoch,memory_order_acquire)) {
        /* Apart from a miss: the cache DID match and the decode runs anyway,
         * which is a different problem from never matching. */
        ++pose_stat_epoch_abort;
        return 0;
    }
    /* Output executes every time with this controller's real map, weights,
     * additive/mixer flags and native callback ordering. */
    pose_native_output(value,ctx,destination,pose_sample_data(local),weights);
    return 1;
}

static void pose_output_sampled(void *value,PoseContext *ctx,void *destination,
                                const void *vectors,const float *weights) {
    PoseSample *local=pose_sample(ctx);
    if (local) {
        const uint32_t epoch=atomic_load_explicit(&pose_sample_epoch,memory_order_acquire);
        if (epoch!=local->pending_epoch) {
            /* Serialization/unload occurred after admission. Never stamp decoded
             * old-generation channels with the new generation's cache identity. */
            local->valid=0;
            pose_native_output(value,ctx,destination,vectors,weights);
            return;
        }
        mcsm_copy_bytes(pose_sample_data(local),vectors,ctx->bones*28u);
        local->time=local->pending_time;local->mirror=local->pending_mirror;
        local->epoch=epoch;local->valid=1;
        if (!atomic_flag_test_and_set_explicit(&pose_sample_gate,memory_order_acquire)) {
            const void *packed=*(const void **)((const uint8_t *)value+20);
            SharedPoseSample *s=&pose_samples[pose_sample_slot(packed,local->time,local->mirror,ctx->bones)];
            s->valid=0;s->packed=*(const void **)((const uint8_t *)value+20);
            s->time=local->time;s->mirror=local->mirror;s->epoch=epoch;
            s->frame=*pose_sample_frame;s->bones=ctx->bones;
            memcpy(s->groups,ctx->groups,ctx->bones/2u);
            mcsm_copy_bytes(s->vectors,vectors,ctx->bones*28u);s->valid=1;
            atomic_flag_clear_explicit(&pose_sample_gate,memory_order_release);
        }
    }
    pose_native_output(value,ctx,destination,vectors,weights);
}

/* Pre-decoder boundary: time/args spilled, no FastBufferAllocator yet. */
__attribute__((naked,used)) static void pose_sample_entry(void) {
    __asm__ volatile(
        "push {r0-r3, ip, lr}\n" "sub sp, sp, #8\n"
        "mov r0, r9\n" "ldr r1, [sp, #0x14c]\n"
        "ldr r2, [sp, #0x16c]\n" "ldr r3, [sp, #0x158]\n"
        "ldr ip, [sp, #0x174]\n" "str ip, [sp]\n"
        "ldr ip, [sp, #0x218]\n" "str ip, [sp, #4]\n"
        "bl pose_sample_begin\n" "cmp r0, #0\n" "beq 1f\n"
        "add sp, sp, #8\n" "pop {r0-r3, ip, lr}\n"
        "ldr ip, =pose_sample_return\n" "ldr pc, [ip]\n"
        "1:\n" "add sp, sp, #8\n" "pop {r0-r3, ip, lr}\n"
        "ldr r3, [r9, #12]\n"
        "ldr ip, =pose_sample_resume\n" "ldr pc, [ip]\n"
    );
}

static uintptr_t pose_copy_prefix(so_module *m,uintptr_t fn) {
    /* Only the completely fingerprinted, position-independent PUSH/MOV
     * prefixes of the three lifetime functions are accepted here. */
    uint32_t code[4]={*(const uint32_t *)fn,*(const uint32_t *)(fn+4),0xe51ff004u,(uint32_t)(fn+8)};
    uintptr_t entry=so_alloc_arena(m,0,fn,sizeof(code));
    if (!entry || (entry&3u)) return 0;
    kuKernelCpuUnrestrictedMemcpy((void *)entry,code,sizeof(code));
    kuKernelFlushCaches((void *)entry,sizeof(code));return entry;
}
void mcsm_animation_pose_cache_patch(so_module *m) {
    static unsigned installed;
    if (!m || installed) return;
    uintptr_t compute=so_symbol(m,"_ZN26CompressedSkeletonPoseKeys12ComputeValueEPvP18PlaybackControllerfPKf");
    uintptr_t output=so_symbol(m,"_ZN26CompressedSkeletonPoseKeys12_OutputValueEP29CompressedSkeletonPoseContextP13ComputedValueI12SkeletonPoseEPK6Float4PKf");
    uintptr_t serial=so_symbol(m,"_ZN26CompressedSkeletonPoseKeys11SerializeInER30AnimationValueSerializeContexti");
    uintptr_t destroy=so_symbol(m,"_ZN9AnimationD1Ev");
    uintptr_t async=so_symbol(m,"_ZN9Animation28MetaOperation_SerializeAsyncEPvPK20MetaClassDescriptionPK21MetaMemberDescriptionS0_");
    uintptr_t frame=so_symbol(m,"_ZN7Metrics9mFrameNumE");
    if (compute-m->text_base!=0x917910u || output-m->text_base!=0x916f48u ||
        serial-m->text_base!=0x915eacu || destroy-m->text_base!=0x8f6cb8u ||
        async-m->text_base!=0x8f73e0u || frame-m->text_base!=0x1099350u ||
        !pose_fingerprint(m,output,1556,0xecd7fddau) ||
        !pose_fingerprint(m,serial,92,0x23b440dfu) ||
        !pose_fingerprint(m,destroy,160,0xcf98296fu) ||
        !pose_fingerprint(m,async,2760,0x328d4c2fu) ||
        !pose_fingerprint(m,compute+0x1cc,8,0x66eb67b5u) ||
        !pose_fingerprint(m,compute+0xd34,4,0x63c285b6u)) {
        _log_print(LT_WARN,"POSESAMPLES: lifetime/decoder fingerprint mismatch; native sampling retained");return;
    }
    if (!pose_binding_installed) return;
    uintptr_t cs=pose_copy_prefix(m,serial),cd=pose_copy_prefix(m,destroy),ca=pose_copy_prefix(m,async);
    uintptr_t a=so_alloc_arena(m,0,compute+0x1cc,8),b=so_alloc_arena(m,0,compute+0xd34,8);
    intptr_t da=(intptr_t)a-(intptr_t)(compute+0x1cc)-8;
    intptr_t db=(intptr_t)b-(intptr_t)(compute+0xd34)-8;
    if (!cs || !cd || !ca || !a || !b || (a&3u) || (b&3u) ||
        da < -33554432 || da > 33554428 || db < -33554432 || db > 33554428) return;
    uint32_t ia[2]={0xe51ff004u,(uint32_t)(uintptr_t)pose_sample_entry};
    uint32_t ib[2]={0xe51ff004u,(uint32_t)(uintptr_t)pose_output_sampled};
    kuKernelCpuUnrestrictedMemcpy((void *)a,ia,sizeof(ia));kuKernelFlushCaches((void *)a,sizeof(ia));
    kuKernelCpuUnrestrictedMemcpy((void *)b,ib,sizeof(ib));kuKernelFlushCaches((void *)b,sizeof(ib));
    pose_native_output=(void *)output;pose_native_serialize=(void *)cs;
    pose_native_animation_destroy=(void *)cd;pose_native_animation_serialize=(void *)ca;
    pose_sample_frame=(const uint32_t *)frame;
    pose_sample_resume=compute+0x1d0;pose_sample_return=compute+0x28;
    (void)hook_addr(serial,(uintptr_t)pose_serialize_in);
    (void)hook_addr(destroy,(uintptr_t)pose_animation_destroy);
    (void)hook_addr(async,(uintptr_t)pose_animation_serialize);
    uint32_t branch=0xea000000u|(((uint32_t)da>>2)&0xffffffu);
    kuKernelCpuUnrestrictedMemcpy((void *)(compute+0x1cc),&branch,4);
    branch=0xeb000000u|(((uint32_t)db>>2)&0xffffffu);
    kuKernelCpuUnrestrictedMemcpy((void *)(compute+0xd34),&branch,4);
    kuKernelFlushCaches((void *)(compute+0x1cc),4);kuKernelFlushCaches((void *)(compute+0xd34),4);
    installed=1;pose_sample_enabled=1;
    _log_print(LT_INFO,"POSESAMPLES: bounded exact native channel reuse; controller output/mixing remains native");
}

/* Resource-group membership is mutable. Search its CURRENT native tree on
 * every call; never retain nodes or skip an eligible Remapper callback. */
static uintptr_t (*transition_next)(uintptr_t);
static float (*transition_native_remap)(void *,float);
static uintptr_t transition_group_find(uintptr_t node,const char *key) {
    if (!node) return 0;
    unsigned length=*(const unsigned *)(key-12);
    while (node) {
        const char *candidate=*(const char **)(node+16);
        unsigned candidate_length=*(const unsigned *)(candidate-12);
        int order=candidate==key ? 0 :
                  memcmp(candidate,key,candidate_length<length?candidate_length:length);
        if (!order) order=(int32_t)(candidate_length-length);
        if (!order) return node;
        node=*(const uintptr_t *)(node+(order<0?12:8));
    }
    return 0;
}
__attribute__((optimize("no-fast-math")))
static float transition_bone_remap(const void *info,const void *bone,float contribution,const void *map) {
    (void)info;
    const uintptr_t sentinel=(uintptr_t)map+8u;
    uintptr_t node=*(const uintptr_t *)((const uint8_t *)map+16);
    int priority=-1;
    float result=contribution;
    while (node!=sentinel) {
        const int candidate_priority=*(const int *)(node+24);
        /* Native only invokes Remap for an increasing eligible priority.
         * Reject losing priorities before paying for String-tree lookup. */
        if (candidate_priority>priority) {
            uintptr_t group=transition_group_find(
                *(const uintptr_t *)((const uint8_t *)bone+192),
                *(const char **)(node+16));
            uint32_t weight=0;
            if (group) memcpy(&weight,(const void *)(group+20),4);
            /* Original VFP comparison branches on MI, not ordered GE.
             * It accepts unordered values too; Ghidra's >= loses that detail. */
            if (group && ((weight&0x7fffffffu)>0x7f800000u || *(const float *)(group+20)>=0.5f)) {
                result=transition_native_remap((void *)(node+32),contribution);
                priority=candidate_priority;
            }
        }
        node=transition_next(node); /* includes mutations performed by Remap */
    }
    return result;
}
void mcsm_animation_transition_patch(so_module *m) {
    static unsigned installed;
    if (!m || installed) return;
    uintptr_t fn=so_symbol(m,"_Z21RemapBoneContributionPK23AnimationMixerValueInfoRKN8Skeleton5EntryEfPK3MapI6StringN13TransitionMap17TransitionMapInfoESt4lessIS7_EE");
    uintptr_t remap=so_symbol(m,"_ZN18TransitionRemapper5RemapEf");
    if (fn-m->text_base!=0x90e1e4u || remap-m->text_base!=0x9111e8u ||
        !pose_fingerprint(m,fn,308,0x68adbae6u) ||
        !so_text_range_valid(m,m->text_base+0xeae698u,4)) {
        _log_print(LT_WARN,"TRANSITIONGROUP: native layout mismatch; retain original lookup");return;
    }
    transition_next=(void *)(m->text_base+0xeae698u);
    transition_native_remap=(void *)remap;
    (void)hook_addr(fn,(uintptr_t)transition_bone_remap);
    kuKernelFlushCaches((void *)fn,8);installed=1;
    _log_print(LT_INFO,"TRANSITIONGROUP: exact group search and early priority rejection; native ordered remap callbacks retained");
}

void mcsm_animation_property_patch(so_module *m) {
    static unsigned installed;
    if (!m || installed) return;
    uintptr_t fn=so_symbol(m,"_ZN11PropertySet10GetKeyInfoERK6SymbolRPNS_7KeyInfoERPS_NS_15GetKeyInfoFlagsE");
    if (fn-m->text_base!=0xa96454u || !pose_fingerprint(m,fn,560,0x4f88bf01u)) {
        _log_print(LT_WARN,"PROPERTYKEY: native lookup layout mismatch; original search retained");return;
    }
    /* The inherited-handle failure arm at +0x210 passes NULL back into this
     * function. Return "no key/no owner" instead of dereferencing address48.
     * References r2/r3 remain the caller's required, valid output references. */
    uint32_t guard[]={0xe3500000u,0x1a000003u,0xe3a0c000u,0xe582c000u,
        0xe583c000u,0xe12fff1eu,0xe92d4ff0u,0xe51ff004u,(uint32_t)(fn+4u)};
    uintptr_t entry=so_alloc_arena(m,0,fn,sizeof(guard));
    intptr_t delta=(intptr_t)entry-(intptr_t)fn-8;
    if (!entry || (entry&3u) || delta < -33554432 || delta > 33554428) return;
    kuKernelCpuUnrestrictedMemcpy((void *)entry,guard,sizeof(guard));
    kuKernelFlushCaches((void *)entry,sizeof(guard));
    /* Original intrusive Symbol tree: root/low-bit mask and the surrounding
     * native parent/loading/create-key paths remain untouched. Search equality
     * directly instead of lower_bound followed by another key comparison.
     * Current nodes are read each time; no stale compiled KeyInfo ownership. */
    const uint32_t exact_find[]={
        0xe1c700d0u, /* ldrd r0,r1,[r7]: Symbol */
        0xe1ce21d0u, /* ldrd r2,r3,[lr,#16]: current node Symbol */
        0xe1510003u,0x01500002u, /* unsigned high/low compare */
        0x0a000004u, /* equal -> publish */
        0x859ee008u,0x359ee004u, /* greater/right, less/left */
        0xe35e0000u,0x1afffff7u, /* another node -> compare */
        0xea000009u, /* missing -> original inherited/create handling */
        0xe585e000u,0xe5864000u, /* native KeyInfo and owning PropertySet */
        0xea000004u  /* original early-return epilogue */
    };
    kuKernelCpuUnrestrictedMemcpy((void *)(fn+0x34u),exact_find,sizeof(exact_find));
    kuKernelFlushCaches((void *)(fn+0x34u),sizeof(exact_find));
    uint32_t branch=0xea000000u|(((uint32_t)delta>>2)&0xffffffu);
    kuKernelCpuUnrestrictedMemcpy((void *)fn,&branch,4);kuKernelFlushCaches((void *)fn,4);installed=1;
    _log_print(LT_INFO,"PROPERTYKEY: null inherited-set guard and exact Symbol search; native parent readiness, key creation and callbacks retained");
}
