/* The native speech controller sends its desired time to audio, but running
 * dialog audio never seeks to that prediction. LipSync2 inherits that same
 * controller's cached time. Feed observed dialog time into Advance's candidate
 * BEFORE its native fades/end/SetTime path. No audio seek or extra FMOD query.
 *
 * Audio publishes scalar copies keyed by the native monotonic channel ID.
 * The main thread reads its LIVE native channel tree;
 * neither thread dereferences an object belonging to the other thread. */
#include "voice_clock.h"
#include "animation_clock.h"
#include "logger.h"
#include <kubridge/kubridge.h>
#include <stdatomic.h>
#include <stdint.h>

#define VOICE_SLOTS 256u
#define VOICE_MAX_AGE_US 250000u
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "voice publication must not lock");
typedef union { uint32_t u; float f; } FloatBits;
typedef struct {
    atomic_uint sequence, id, position, stamp_lo, stamp_hi, active;
} VoiceSample;
typedef struct { unsigned id, bits; uint64_t stamp; } ReadSample;
static VoiceSample samples[VOICE_SLOTS];
typedef struct {
    unsigned id, last_bits, bound, authored, corrected_epoch;
    unsigned curve_bits, curve_epoch;
} VoiceBinding;
static VoiceBinding bindings[VOICE_SLOTS]; /* main-thread only; no object pointers */
static atomic_uint installed, published, locked, held, stale, ambiguous, invalid, max_error_ms, authored;
static const uint64_t *frame_stamp;
static const float *global_scale;
static const uintptr_t *sound_instance;
static void (*native_controllers)(uint32_t, uint32_t);
#define TARGET_SLOTS 512u
#define TARGET_PROBES 8u
typedef struct { uintptr_t controller; unsigned epoch, conflict; ReadSample sample; } VoiceTarget;
static VoiceTarget targets[TARGET_SLOTS]; /* main-thread only, rebuilt before Advance */
static unsigned target_epoch, target_count;
static uint64_t target_stamp;
static atomic_uint channels_seen, matched, parented, capacity_failed, gated, no_sample;
static atomic_uint candidate_calls, target_hits, ownership_lost, chore_calls, chore_locked;
static void (*native_set_time)(uintptr_t, uint32_t);
static void (*native_time_percent)(uintptr_t, uint32_t);

static uint32_t (*native_position)(uintptr_t);
static int (*native_speech_position)(uintptr_t, unsigned *, unsigned);
/* Audio-thread local scratch for the synchronous native query below. The
 * helper's only external caller is EventDialogChannel::GetTimelinePosition;
 * no engine/audio pointer or scratch field crosses to the main thread. */
static unsigned speech_query_seen, speech_query_valid;
static atomic_uint event_fallback, speech_query_errors, speech_zero;
extern uintptr_t so_alloc_arena(so_module *, uintptr_t, uintptr_t, size_t);

static unsigned word(uintptr_t p, unsigned offset) {
    return *(const uint32_t *)(p + offset);
}
static int finite_positive(unsigned bits) {
    return bits && !(bits & 0x80000000u) && (bits & 0x7f800000u) != 0x7f800000u;
}
static void unpublish(unsigned id) {
    VoiceSample *s = &samples[id & (VOICE_SLOTS - 1u)];
    if (atomic_load_explicit(&s->id, memory_order_relaxed) != id) return;
    atomic_fetch_add_explicit(&s->sequence, 1, memory_order_acq_rel);
    atomic_store_explicit(&s->active, 0, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->sequence, 1, memory_order_release);
}
static int speech_position(uintptr_t channel, unsigned *milliseconds, unsigned unit) {
    int result=native_speech_position(channel,milliseconds,unit);
    speech_query_seen=1;
    speech_query_valid=result==0; /* FMOD_OK; native return/output unchanged */
    return result;
}
static uint32_t dialog_position(uintptr_t channel) {
    speech_query_seen=speech_query_valid=0;
    uint32_t bits = native_position(channel); /* existing query, exactly once */
    unsigned id = word(channel, 0x20);
    if (word(channel, 0x18) != 3) {
        unpublish(id);
        return bits;
    }
    /* The native function falls back to the EVENT timeline when its tagged
     * speech sound is absent. That timeline is not a phoneme timestamp. Its
     * recursive speech helper also ignores getPosition's error result. Keep
     * native audio behavior, but do not publish either case as speech time. */
    if (!speech_query_seen || !speech_query_valid || !finite_positive(bits)) {
        atomic_fetch_add_explicit(!speech_query_seen ? &event_fallback :
            (!speech_query_valid ? &speech_query_errors : &speech_zero),1,memory_order_relaxed);
        unpublish(id);
        return bits;
    }
    /* Channel::Update already sampled SDL's microsecond clock at +0xb0 just
     * before this query. Do not read the kernel clock again on the audio path. */
    VoiceSample *s = &samples[id & (VOICE_SLOTS - 1u)];
    atomic_fetch_add_explicit(&s->sequence, 1, memory_order_acq_rel);
    atomic_store_explicit(&s->id, id, memory_order_relaxed);
    atomic_store_explicit(&s->position, bits, memory_order_relaxed);
    atomic_store_explicit(&s->stamp_lo, word(channel, 0xb0), memory_order_relaxed);
    atomic_store_explicit(&s->stamp_hi, word(channel, 0xb4), memory_order_relaxed);
    atomic_store_explicit(&s->active, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->sequence, 1, memory_order_release);
    atomic_fetch_add_explicit(&published, 1, memory_order_relaxed);
    return bits;
}
static uintptr_t force_state(uintptr_t channel, unsigned state) {
    /* Complete original leaf: str r1,[r0,#0x18]; bx lr. SetState funnels its
     * validated transitions here, as does temporary unload. Invalidate before
     * the old voice can leave the native audio thread's playing state. */
    *(uint32_t *)(channel + 0x18) = state;
    if (state != 3) unpublish(word(channel, 0x20));
    return channel;
}
static int read_sample(unsigned id, ReadSample *out) {
    VoiceSample *s = &samples[id & (VOICE_SLOTS - 1u)];
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        unsigned seq = atomic_load_explicit(&s->sequence, memory_order_acquire);
        if (seq & 1u) continue;
        unsigned active = atomic_load_explicit(&s->active, memory_order_relaxed);
        ReadSample p;
        p.id = atomic_load_explicit(&s->id, memory_order_relaxed);
        p.bits = atomic_load_explicit(&s->position, memory_order_relaxed);
        p.stamp = atomic_load_explicit(&s->stamp_lo, memory_order_relaxed);
        p.stamp |= (uint64_t)atomic_load_explicit(&s->stamp_hi, memory_order_relaxed) << 32;
        atomic_thread_fence(memory_order_acquire);
        if (seq != atomic_load_explicit(&s->sequence, memory_order_relaxed)) continue;
        if (!active || p.id != id) return 0;
        *out = p;
        return 1;
    }
    return -1; /* interrupted publication, not evidence the voice stopped */
}
/* Build from the live MAIN-thread channel tree. Scheduled dialogue goes through
 * Context::PlaySoundHandle(PlaybackScheduler), which never creates ChannelHolder
 * metadata. r193's metadata-only lookup consequently matched zero voices.
 * SoundSystem::GetMainThreadChannel and Context::UpdateChannels establish these
 * exact tree/channel/contents offsets. No cached engine pointer is dereferenced
 * in a later frame, and no audio-thread object crosses the thread boundary. */
static VoiceTarget *target_slot(uintptr_t controller, int create) {
    unsigned h=(unsigned)(controller>>3);
    h ^= h>>16; h *= 0x7feb352du; h ^= h>>15;
    VoiceTarget *empty=0;
    for (unsigned i=0;i<TARGET_PROBES;++i) {
        VoiceTarget *t=&targets[(h+i)&(TARGET_SLOTS-1u)];
        if (t->epoch==target_epoch && t->controller==controller) return t;
        /* Entries are only inserted during this epoch, never removed. The
         * first unused slot ends the probe chain for both lookup and insertion.
         * Most animated controllers have no speech target; do not scan eight
         * slots for each of those misses on every animation update. */
        if (t->epoch!=target_epoch) {empty=t;break;}
    }
    if (!create || !empty) return 0;
    empty->controller=controller;empty->epoch=target_epoch;empty->conflict=0;
    empty->sample.id=UINT32_MAX;
    return empty;
}
static void gather_channel(uintptr_t channel) {
    atomic_fetch_add_explicit(&channels_seen,1,memory_order_relaxed);
    uintptr_t contents=word(channel,0xa0);
    if (!contents) return;
    uintptr_t controller=word(contents,0x38);
    if (!controller) return;
    ReadSample sample;
    unsigned id=word(channel,0);
    /* Observe an authored seek before sample freshness gates. Otherwise a seek
     * during a hitch would be consumed by native code before we saw it. */
    FloatBits request={.u=word(contents,0x8c)};
    if (request.f>=0.0f) {
        VoiceBinding *b=&bindings[id&(VOICE_SLOTS-1u)];
        /* A channel's initial start offset is not an in-flight script seek. */
        if (b->id==id && b->bound && b->corrected_epoch) b->authored=1;
        return;
    }
    int available=read_sample(id,&sample);
    if (available<=0) {
        /* A zero/failed position query also unpublishes a sample. That is not
         * a new channel lifetime: retain authored-seek history for this ID. */
        atomic_fetch_add_explicit(&no_sample,1,memory_order_relaxed);
        return;
    }
    uint64_t stamp=*frame_stamp;
    if ((stamp>sample.stamp && stamp-sample.stamp>VOICE_MAX_AGE_US) ||
        (sample.stamp>stamp && sample.stamp-stamp>VOICE_MAX_AGE_US)) {
        atomic_fetch_add_explicit(&stale,1,memory_order_relaxed);return;
    }
    /* Native SetTimeParent propagates EXACT cached time, with no offset.
     * Bind its time-owning ancestor so SetTime updates body/chore/phoneme
     * children together. Ordinary (non-time-parent) relationships stop here. */
    unsigned depth=0;
    while ((word(controller,0x2c)&0x80u) && depth++<32u) {
        uintptr_t parent=word(controller,0x80);
        if (!parent) return;
        controller=parent;
    }
    if (word(controller,0x2c)&0x80u) return;
    if (depth) atomic_fetch_add_explicit(&parented,1,memory_order_relaxed);
    VoiceTarget *t=target_slot(controller,1);
    if (!t) {atomic_fetch_add_explicit(&capacity_failed,1,memory_order_relaxed);return;}
    if (t->sample.id!=UINT32_MAX && t->sample.id!=id) {
        t->conflict=1;atomic_fetch_add_explicit(&ambiguous,1,memory_order_relaxed);return;
    }
    if (t->sample.id==UINT32_MAX) ++target_count;
    t->sample=sample;
    atomic_fetch_add_explicit(&matched,1,memory_order_relaxed);
}
static void update_controllers(uint32_t step, uint32_t actual) {
    target_count=0;
    target_stamp=*frame_stamp;
    if (++target_epoch==0) {
        for (unsigned i=0;i<TARGET_SLOTS;++i) targets[i].epoch=0;
        for (unsigned i=0;i<VOICE_SLOTS;++i) {
            bindings[i].corrected_epoch=0;bindings[i].curve_epoch=0;
        }
        ++target_epoch;
    }
    uintptr_t instance=*sound_instance;
    if (instance && mcsm_animation_voice_sync_allowed()) {
        uintptr_t context=word(instance,0);
        if (context) {
            /* Native std::_Rb_tree node: parent +4, left +8, right +12,
             * key +16, aligned Channel value +24. Stack/work are bounded. */
            uintptr_t stack[32],node=word(context,0x0c);
            unsigned depth=0,visited=0;
            while ((node || depth) && visited<4096u) {
                if (node) {
                    if (depth==32u) break;
                    stack[depth++]=node;node=word(node,8);
                } else {
                    node=stack[--depth];++visited;
                    gather_channel(node+0x18);
                    node=word(node,12);
                }
            }
            if (node || depth) {
                target_count=0; /* never use a partially traversed registry */
                atomic_fetch_add_explicit(&capacity_failed,1,memory_order_relaxed);
            }
        }
    }
    native_controllers(step,actual); /* same native controller update, once */
    /* ChoreAgentInst applies resource time curves later in this SAME frame,
     * after UpdatePlaybackControllers. Keep scalar targets for that callsite.
     * A key is never dereferenced: still_owns_time re-resolves the live channel
     * on every hit, and target_stamp rejects use in another frame. */
}
static int still_owns_time(unsigned id, uintptr_t controller) {
    /* Playback callbacks can remove/create controllers during the native
     * update. Re-resolve the live channel before using a registry key, so an
     * address recycled in that same update cannot inherit an old voice. */
    uintptr_t instance=*sound_instance;
    uintptr_t context=instance?word(instance,0):0;
    uintptr_t node=context?word(context,0x0c):0;
    for (unsigned depth=0;node && depth<32u;++depth) {
        int32_t key=(int32_t)word(node,0x10);
        if (key!=(int32_t)id) {node=word(node,key<(int32_t)id?12:8);continue;}
        uintptr_t contents=word(node+0x18,0xa0);
        uintptr_t root=contents?word(contents,0x38):0;
        if (!root) return 0;
        FloatBits request={.u=word(contents,0x8c)};
        if (request.f>=0.0f) {
            VoiceBinding *b=&bindings[id&(VOICE_SLOTS-1u)];
            if (b->id==id && b->bound && b->corrected_epoch) b->authored=1;
            return 0;
        }
        for (unsigned parents=0;parents<32u;++parents) {
            if (!(word(root,0x2c)&0x80u)) return root==controller;
            root=word(root,0x80);
            if (!root) return 0;
        }
        return 0;
    }
    return 0;
}
static uint32_t resolve_candidate(uintptr_t controller, uint32_t candidate_bits,
                                  uint32_t scene_bits, int chore) {
    if (!target_count || target_stamp!=*frame_stamp || !mcsm_animation_voice_sync_allowed()) return candidate_bits;
    atomic_fetch_add_explicit(&candidate_calls,1,memory_order_relaxed);
    VoiceTarget *t=target_slot(controller,0);
    if (!t || t->conflict) return candidate_bits;
    atomic_fetch_add_explicit(&target_hits,1,memory_order_relaxed);
    if (!still_owns_time(t->sample.id,controller)) {
        atomic_fetch_add_explicit(&ownership_lost,1,memory_order_relaxed);return candidate_bits;
    }
    unsigned flags=word(controller,0x2c);
    /* Bit 1 excludes a controller from automatic Advance. An authored time
     * curve still calls SetTimePercent for it; rejecting that bit here would
     * reproduce the Advance-only failure observed in the r211 run. */
    unsigned blocked=0x20u|0x40u|0x80u|0x8000u|0x100000u;
    if (!chore) blocked|=2u;
    if ((flags&blocked) ||
        word(controller,0x44)!=0x3f800000u || scene_bits!=0x3f800000u ||
        *global_scale!=1.0f || !finite_positive(candidate_bits)) {
        atomic_fetch_add_explicit(&gated,1,memory_order_relaxed);return candidate_bits;
    }
    /* The chore pass can run after the audio owner stopped/paused/unloaded
     * this channel. Registry ownership alone does not validate the copied
     * sample: reread the existing atomic publication, without querying FMOD.
     * An interrupted/invalid publication falls back to native time this call. */
    ReadSample chosen;
    if (read_sample(t->sample.id,&chosen)<=0) {
        atomic_fetch_add_explicit(&no_sample,1,memory_order_relaxed);
        return candidate_bits;
    }
    uint64_t stamp=*frame_stamp;
    if ((stamp>chosen.stamp && stamp-chosen.stamp>VOICE_MAX_AGE_US) ||
        (chosen.stamp>stamp && chosen.stamp-stamp>VOICE_MAX_AGE_US)) {
        atomic_fetch_add_explicit(&stale,1,memory_order_relaxed);
        return candidate_bits;
    }
    FloatBits observed = {.u=chosen.bits}, current = {.u=word(controller, 0x18)}, expected = {.u=candidate_bits};
    if (!finite_positive(chosen.bits) || (current.u & 0x7f800000u) == 0x7f800000u || current.f < 0.0f) {
        atomic_fetch_add_explicit(&invalid, 1, memory_order_relaxed);
        return candidate_bits;
    }
    VoiceBinding *binding=&bindings[chosen.id & (VOICE_SLOTS-1u)];
    if (!binding->bound || binding->id!=chosen.id) {
        binding->id=chosen.id;binding->bound=1;binding->authored=0;binding->corrected_epoch=0;binding->curve_epoch=0;
    } else if (!binding->authored && binding->corrected_epoch &&
               binding->corrected_epoch==target_epoch-1u && current.u!=binding->last_bits) {
        /* SetTime is also callable by scripts without the force-sync flag.
         * Compare only after an immediately preceding corrected update. A
         * stale sample, ambiguous binding or native control gate lets Advance
         * run normally; that expected fallback must not permanently disable
         * synchronization when fresh audio returns. Explicit seek requests
         * above and discontinuities between consecutive corrections still win. */
        binding->authored=1;
        atomic_fetch_add_explicit(&authored,1,memory_order_relaxed);
    }
    if (binding->authored) return candidate_bits;
    if (chore) {
        FloatBits previous={.u=binding->curve_bits};
        /* Compare authored input against authored input, not the corrected
         * audio time: after a loading hitch audio can legitimately lead it. */
        int reversed=binding->curve_epoch &&
            (binding->curve_epoch==target_epoch || binding->curve_epoch==target_epoch-1u) &&
            expected.f<previous.f;
        binding->curve_bits=expected.u;binding->curve_epoch=target_epoch;
        if (reversed) {
            binding->authored=1;
            atomic_fetch_add_explicit(&authored,1,memory_order_relaxed);
            return candidate_bits;
        }
    }
    /* Never rewind a chore or extrapolate a paused/stalled voice. Fresh FMOD
     * samples determine forward progress; a controller already ahead holds
     * until the sound catches it. Stopped/unloaded channels immediately fall
     * back to native completion, so no EOF hold can wedge a dialogue item. */
    if (observed.f < current.f) {
        observed = current;
        atomic_fetch_add_explicit(&held, 1, memory_order_relaxed);
    }
    float error = observed.f - expected.f;
    if (error < 0.0f) error = -error;
    unsigned ms = error < 3600.0f ? (unsigned)(error * 1000.0f) : 3600000u;
    /* Only this main-thread helper writes max_error_ms. */
    if (ms > atomic_load_explicit(&max_error_ms, memory_order_relaxed))
        atomic_store_explicit(&max_error_ms, ms, memory_order_relaxed);
    atomic_fetch_add_explicit(&locked, 1, memory_order_relaxed);
    if (chore) atomic_fetch_add_explicit(&chore_locked,1,memory_order_relaxed);
    /* Native SetTime clamps a non-looped controller to its authored length.
     * Remember that committed value, not an out-of-range audio candidate, so
     * its native end clamp cannot be misidentified as a script seek. */
    FloatBits length={.u=word(controller,0x3c)};
    binding->last_bits=(finite_positive(length.u) && observed.f>length.f) ? length.u : observed.u;
    binding->corrected_epoch=target_epoch;
    return observed.u;
}
static uint32_t voice_candidate(uintptr_t controller, uint32_t candidate_bits, uint32_t scene_bits) {
    return resolve_candidate(controller,candidate_bits,scene_bits,0);
}
static void chore_time_percent(uintptr_t controller,uint32_t percent_bits) {
    /* Only the native ChoreAgentInst::SetCurrentTime callsite is redirected.
     * Lua/user SetTimePercent, seeks, and every other caller remain native.
     * Match SetTimePercent's single float multiply and its original SetTime.
     * LipSync2's time-parent children then receive the committed cached time. */
    if (!target_count || target_stamp!=*frame_stamp || !target_slot(controller,0)) {
        native_time_percent(controller,percent_bits);
        return;
    }
    atomic_fetch_add_explicit(&chore_calls,1,memory_order_relaxed);
    FloatBits percent={.u=percent_bits},length={.u=word(controller,0x3c)},candidate;
    candidate.f=percent.f*length.f;
    uintptr_t handle=word(controller,0x7c);
    uintptr_t scene=handle?word(handle,0):0;
    uint32_t scale=scene?word(scene,0x1c):0x3f800000u;
    uint32_t result=resolve_candidate(controller,candidate.u,scale,1);
    if (result==candidate.u) native_time_percent(controller,percent_bits);
    else native_set_time(controller,result);
}

void mcsm_voice_clock_snapshot(unsigned values[9]) {
    atomic_uint *fields[] = {&installed,&published,&locked,&held,&stale,&ambiguous,&invalid,&max_error_ms,&authored};
    for (unsigned i=0;i<9;++i) values[i]=atomic_load_explicit(fields[i],memory_order_relaxed);
}
void mcsm_voice_binding_snapshot(unsigned values[6]) {
    atomic_uint *fields[]={&channels_seen,&matched,&parented,&capacity_failed,&gated,&no_sample};
    for(unsigned i=0;i<6;++i) values[i]=atomic_load_explicit(fields[i],memory_order_relaxed);
}
void mcsm_voice_route_snapshot(unsigned values[5]) {
    atomic_uint *fields[]={&candidate_calls,&target_hits,&ownership_lost,&chore_calls,&chore_locked};
    for(unsigned i=0;i<5;++i) values[i]=atomic_load_explicit(fields[i],memory_order_relaxed);
}
void mcsm_voice_source_snapshot(unsigned values[3]) {
    atomic_uint *fields[]={&event_fallback,&speech_query_errors,&speech_zero};
    for(unsigned i=0;i<3;++i) values[i]=atomic_load_explicit(fields[i],memory_order_relaxed);
}
static int match(uintptr_t p, const uint32_t *words, unsigned n) {
    for (unsigned i=0;i<n;++i) if (((const uint32_t *)p)[i] != words[i]) return 0;
    return 1;
}
static uintptr_t arena(so_module *m, uintptr_t near, uint32_t *code, unsigned bytes) {
    uintptr_t p=so_alloc_arena(m,0,near,bytes);
    if (p) {kuKernelCpuUnrestrictedMemcpy((void *)p,code,bytes);kuKernelFlushCaches((void *)p,bytes);}
    return p;
}
void mcsm_voice_clock_patch(so_module *engine) {
    uintptr_t base=engine->text_base;
    uintptr_t position=so_symbol(engine,"_ZNK19SoundSystemInternal11AudioThread18EventDialogChannel19GetTimelinePositionEv");
    uintptr_t state=so_symbol(engine,"_ZN19SoundSystemInternal11AudioThread7Channel13ForceSetStateENS1_5StateE");
    uintptr_t advance=so_symbol(engine,"_ZN18PlaybackController7AdvanceEff");
    uintptr_t controllers=so_symbol(engine,"_ZN18PlaybackController25UpdatePlaybackControllersEff");
    uintptr_t channel_update=so_symbol(engine,"_ZN19SoundSystemInternal10MainThread7Channel6UpdateERNS0_7ContextEb");
    uintptr_t chore_update=so_symbol(engine,"_ZN14ChoreAgentInst14SetCurrentTimeEfb");
    uintptr_t set_time=so_symbol(engine,"_ZN18PlaybackController7SetTimeEf");
    uintptr_t time_percent=so_symbol(engine,"_ZN18PlaybackController14SetTimePercentEf");
    sound_instance=(const uintptr_t *)so_symbol(engine,"_ZN11SoundSystem10spInstanceE");
    frame_stamp=(const uint64_t *)so_symbol(engine,"_ZN7Metrics11mFrameStampE");
    global_scale=(const float *)so_symbol(engine,"_ZN7Metrics6mScaleE");
    if (!position || !state || !advance || !controllers || !channel_update || !sound_instance || !frame_stamp || !global_scale ||
        !chore_update || !set_time || !time_percent ||
        chore_update-base!=0x97c1d8u || set_time-base!=0xcec780u || time_percent-base!=0xcecab0u ||
        !match(chore_update+0x64,(const uint32_t[]){0xe5940008,0xe59d1008,0xeb0dc219},3) ||
        !match(time_percent,(const uint32_t[]){0xedd07a0f,0xee071a10,0xee677a27,0xee171a90,0xeaffff2e},5) ||
        !match(base+0xcecac4,(const uint32_t[]){0xe590307c,0xe3530000,0x0a000007,0xe5933000},4) ||
        position-base!=0x93ce5cu || state-base!=0x939e40u || advance-base!=0xced990u || controllers-base!=0xcedbd4u || channel_update-base!=0x951bd8u ||
        !match(position,(const uint32_t[]){0xe92d4010,0xe24dd008,0xe28d1008,0xe3a03000},4) ||
        !match(state,(const uint32_t[]){0xe5801018,0xe12fff1e},2) ||
        !match(advance+0xb8,(const uint32_t[]){0xed948a06,0xee677a27,0xee078aa8,0xee181a10,0xebfffcf6},5) ||
        !match(controllers,(const uint32_t[]){0xe92d41f0,0xe3a06000,0xe59f80e4},3) ||
        !match(base+0x921654,(const uint32_t[]){0xe5903000,0xe283c008,0xe593000c},3) ||
        !match(base+0x943cdc,(const uint32_t[]){0xe2800018,0xe1a01005,0xe3a02000,0xeb0037ba},4) ||
        !match(channel_update+0xa8,(const uint32_t[]){0xe5932038,0xe592502c},2)) goto mismatch;
    /* Exact native recursive speech query and its sole external caller.
     * Redirect only the existing tagged-channel getPosition call, never the
     * global FMOD import. Output pointer, time unit and result stay native. */
    if (!match(position+0x30,(const uint32_t[]){0xebfffef3,0xe3500000,0x0a000002},3) ||
        !match(base+0x93cb8c,(const uint32_t[]){0xe28d1020,0xe1a0000b,0xe3a02001,
            0xe521a004,0xebefea8e,0xeddd7a07,0xe3a00001,0xed9f7a04,
            0xeef87a67,0xee677a87,0xedc67a00,0xe28dd024,0xe8bd8ff0},13)) goto mismatch;
    uint32_t resume[]={0xe92d4010,0xe24dd008,0xe51ff004,(uint32_t)(position+8)};
    /* Original VMLA, preserve the native integer arguments, replace only s16,
     * then VMOV r1,s16 and the original BL ProcessFades at +0xc8.
     * No volatile VFP register is live across this site: s14/s15 just produced
     * the candidate and are dead; ProcessFades consumes r0/r1/r2 (softfp).
     * Advance keeps candidate/scene scale in s16/s17 (d8), which the C helper
     * preserves under AAPCS. The continuation reloads its other FP operands.
     * Saving d0-d7/d16-d31 here copied 384 unnecessary stack bytes per lookup
     * whenever speech was active. Metrics/audio checkpoint caves have different
     * live registers and deliberately retain their full VFP preservation. */
    static uint32_t advance_code[]={
        0xee078aa8,0xe59fc038,0xe59cc000,0xe35c0000,0x0a000007,
        0xe92d500f,0xe1a00004,0xee181a10,0xee182a90,
        0xe59fc014,0xe12fff3c,0xee080a10,0xe8bd500f,
        0xee181a10,0xe51ff004,0,0,0
    };
    advance_code[15]=(uint32_t)(advance+0xc8);
    advance_code[16]=(uint32_t)(uintptr_t)voice_candidate;
    advance_code[17]=(uint32_t)(uintptr_t)&target_count;
    uint32_t update_resume[]={0xe92d41f0,0xe3a06000,0xe51ff004,(uint32_t)(controllers+8)};
    uintptr_t original=arena(engine,position,resume,sizeof(resume));
    uintptr_t step=arena(engine,advance,advance_code,sizeof(advance_code));
    uintptr_t update=arena(engine,controllers,update_resume,sizeof(update_resume));
    /* No active speech: tail directly to the original 5-instruction native
     * SetTimePercent. Avoid a C call, FP save/restore, or per-curve telemetry
     * for the overwhelmingly common non-dialogue animation updates. */
    uint32_t chore_code[]={
        0xe59fc00c,0xe59cc000,0xe35c0000,0x059ff004,0xe59ff004,
        (uint32_t)(uintptr_t)&target_count,(uint32_t)time_percent,
        (uint32_t)(uintptr_t)chore_time_percent
    };
    uintptr_t chore_site=chore_update+0x6cu;
    uintptr_t chore_entry=arena(engine,chore_site,chore_code,sizeof(chore_code));
    uint32_t speech_code[]={0xe51ff004,(uint32_t)(uintptr_t)speech_position};
    uintptr_t speech_site=base+0x93cb9cu;
    uintptr_t speech_entry=arena(engine,speech_site,speech_code,sizeof(speech_code));
    intptr_t displacement=(intptr_t)chore_entry-(intptr_t)chore_site-8;
    intptr_t speech_displacement=(intptr_t)speech_entry-(intptr_t)speech_site-8;
    if (!original || !step || !update || !chore_entry || (chore_entry&3u) || !speech_entry || (speech_entry&3u) ||
        displacement < -33554432 || displacement > 33554428 ||
        speech_displacement < -33554432 || speech_displacement > 33554428) goto mismatch;
    uint32_t chore_branch=0xeb000000u|(((uint32_t)displacement>>2)&0xffffffu);
    uint32_t speech_branch=0xeb000000u|(((uint32_t)speech_displacement>>2)&0xffffffu);
    native_speech_position=(int (*)(uintptr_t,unsigned *,unsigned))(base+0x5375dcu);
    native_set_time=(void (*)(uintptr_t,uint32_t))set_time;
    native_time_percent=(void (*)(uintptr_t,uint32_t))time_percent;
    native_controllers=(void (*)(uint32_t,uint32_t))update;
    native_position=(uint32_t (*)(uintptr_t))original;
    (void)hook_addr(position,(uintptr_t)dialog_position);
    (void)hook_addr(state,(uintptr_t)force_state);
    (void)hook_addr(advance+0xc0,step);
    (void)hook_addr(controllers,(uintptr_t)update_controllers);
    kuKernelCpuUnrestrictedMemcpy((void *)chore_site,&chore_branch,4);
    kuKernelFlushCaches((void *)chore_site,4);
    kuKernelCpuUnrestrictedMemcpy((void *)speech_site,&speech_branch,4);
    kuKernelFlushCaches((void *)speech_site,4);
    atomic_store_explicit(&installed,1,memory_order_relaxed);
    _log_print(LT_INFO,"VOICECLOCK: speech time covers automatic Advance and chore time curves; same-frame live ownership; native seeks retained");
    _log_print(LT_INFO,"VOICESOURCE: only successful tagged-speech positions synchronize animation; event fallback remains audio-only");
    return;
mismatch:
    _log_print(LT_WARN,"VOICECLOCK: native layout/arena mismatch; original speech clock retained");
}
