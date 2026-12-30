/* Reuse packed GXM uniform bytes while retaining every native ring allocation.
 *
 * The pinned vitaGL glUseProgram dirties both stages. Its custom draw helpers
 * consequently call sceGxmSetUniformDataF for every live uniform after each
 * program switch, even when the game's source values are unchanged.
 *
 * Capture CURRENT setter arguments/data inside the two exact custom helpers.
 * At the stage boundary, replay all calls in order on a miss, or copy a cached
 * complete packed stage on an exact hit. No old source pointer is dereferenced;
 * no GPU pointer is retained across draws; no dirty flag is changed. Native
 * reservation, binding, draw order and GPU lifetime remain intact.
 *
 * All captured native setter return values are ignored by these pinned helpers.
 * Flush before the next reservation (the 2 MiB ring may wrap), before the next
 * default-buffer bind, and before returning to the caller that submits the draw.
 * MultiDraw submits inside its helper and therefore remains entirely native.
 * The GL state is serialized by its caller, as required by this vitaGL context.
 */
#include <vitaGL.h>
#include <psp2/gxm.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "utils/byte_equal.h"
#include "utils/byte_copy.h"
#include "utils/perf_trace.h"
#include "utils/uniform_pack.h"
#include "utils/gpu_completion.h"
#include "utils/logger.h"

#define PACK_PROGRAMS 1024u
#define PACK_SLOTS (PACK_PROGRAMS * 2u)
#define PACK_CALLS 128u
#define PACK_BYTES 8192u
#define PACK_BUDGET (256u * 1024u)
#define PACK_MIN_CALLS 4u
#define PACK_MISS_LIMIT 4u
#define PACK_COOLDOWN 32u
#define PACK_DISJOINT_VEC4 2u
#define PACK_DIRECT_ARRAY 4u
#define PACK_DIRECT_FLAGS (PACK_DISJOINT_VEC4 | PACK_DIRECT_ARRAY)

typedef struct {
    const SceGxmProgramParameter *parameter;
    /* Native scalar offset in pending/cold records. In an entry carrying
     * PACK_DIRECT_FLAGS, offset is the validated destination BYTE offset and
     * data_offset holds the original native scalar offset, not a snapshot index.
     * Such entries never enter deferred comparison/replay without invalidation. */
    unsigned offset, count, data_offset;
} PackCall;
_Static_assert(sizeof(PackCall) == 16u, "pinned uniform-call metadata");

typedef struct PackEntry {
    GLuint program;
    unsigned epoch, calls, data_bytes, packed_bytes, capacity;
    unsigned miss_streak, cooldown;
    unsigned char *bytes;
    int valid;
    struct PackEntry *older, *newer;
} PackEntry;

typedef struct {
    void *buffer;
    PackEntry *entry;
    unsigned stage, packed_bytes, count, data_bytes;
    unsigned matching_prefix, prefix_bytes;
    unsigned matching_calls, unchanged[PACK_CALLS / 32u];
    int layout_matches;
    int active;
    int direct_mode;
    PackCall calls[PACK_CALLS];
    unsigned char data[PACK_BYTES] __attribute__((aligned(16)));
} PackPending;

extern GLuint cur_program;
extern void *__real_vglReserveUniformCircularPoolBuffer(unsigned bytes);
extern int __real_sceGxmSetUniformDataF(void *, const SceGxmProgramParameter *,
                                      unsigned, unsigned, const float *);
extern int __real_sceGxmSetVertexDefaultUniformBuffer(SceGxmContext *, const void *);
extern int __real_sceGxmSetFragmentDefaultUniformBuffer(SceGxmContext *, const void *);

/* These argument counts are from the pinned archive, not newer vitaGL source.
 * Returning r0 also preserves callers that consume a result; ordinary draw
 * callers ignore it. All arguments are integer/pointer registers (softfp). */
extern uintptr_t __real__glDrawArrays_CustomShadersIMPL(uintptr_t, uintptr_t, uintptr_t);
extern uintptr_t __real__glDrawElements_CustomShadersIMPL(uintptr_t, uintptr_t,
                                                       uintptr_t, uintptr_t);
extern void __real_glLinkProgram(GLuint);
extern void __real_glProgramBinary(GLuint, GLenum, const void *, GLsizei);
extern void __real_glDeleteProgram(GLuint);
extern void __real_glAttachShader(GLuint, GLuint);
extern void __real_glCompileShader(GLuint);
extern void __real_glShaderBinary(GLsizei, const GLuint *, GLenum, const void *, GLsizei);

static PackEntry entries[PACK_SLOTS];
static PackPending pending;
static unsigned scope_depth, cache_bytes;
typedef struct { unsigned char *bytes; unsigned capacity; } SparePayload;
static SparePayload spare_payloads[8];
static unsigned spare_count,spare_bytes;
static PackEntry *oldest_payload, *newest_payload;
static GLuint draw_program;
static void *last_reservation;
static unsigned last_reservation_bytes;
static unsigned uniform_epoch = 1u;
#ifdef DEBUG_SOLOADER
static unsigned window_hits, window_misses, window_avoided, window_bypass;
static unsigned partial_stages, metadata_evictions, payload_evictions;
static unsigned baseline_reuses, baseline_copy_bytes;
static unsigned capture_calls_avoided, capture_bytes_avoided;
static atomic_uint published_capture_calls, published_capture_bytes;
static atomic_uint published_baseline_reuses, published_baseline_copy_bytes;
static atomic_uint published_partial, published_metadata_evictions, published_payload_evictions, published_bytes;
#define PACK_STAT(expression) ((void)(expression))
#else
#define PACK_STAT(expression) ((void)0)
#endif

static PackEntry *find_entry(GLuint program, unsigned stage, int create) {
    /* The PINNED glCreateProgram returns array indices 1..1024, unlike VBO
     * names which are pointers. r193 shifted these IDs by four and recorded
     * 982,288 collisions. Give each native ID/stage its own metadata slot.
     * Payload storage remains independently limited to 256 KiB. */
    if (!program || program > PACK_PROGRAMS || stage > 1u) return NULL;
    PackEntry *e = &entries[(program - 1u) * 2u + stage];
    if (!e->program) {
        if (!create) return NULL;
        e->program = program;
    }
    /* Compile/binary changes can affect every attached program in this driver.
     * Invalidate once globally, then repair each actually used slot lazily.
     * The old stage member duplicated the slot index; reuse its four bytes. */
    if (e->epoch != uniform_epoch) {
        e->epoch = uniform_epoch;
        e->valid = 0;
        e->miss_streak = e->cooldown = 0;
    }
    return e;
}

/* Only payload owners are linked, on the serialized GL thread. Eviction is
 * constant-time even when a crowded scene churns through many shader stages. */
static void unlink_payload(PackEntry *e) {
    if (e->older) e->older->newer = e->newer;
    else oldest_payload = e->newer;
    if (e->newer) e->newer->older = e->older;
    else newest_payload = e->older;
    e->older = e->newer = NULL;
}
static void append_payload(PackEntry *e) {
    e->older = newest_payload;
    e->newer = NULL;
    if (newest_payload) newest_payload->newer = e;
    else oldest_payload = e;
    newest_payload = e;
}
static void touch_payload(PackEntry *e) {
    if (!e->capacity || newest_payload == e) return;
    unlink_payload(e);
    append_payload(e);
}
static void release_payload(PackEntry *e) {
    if (!e->capacity) return;
    unlink_payload(e);
    cache_bytes -= e->capacity;
    /* All spare storage remains CPU-owned, with no program/GPU pointer retained.
     * Count it against the SAME payload budget; retain at most eight/64 KiB. */
    if(spare_count<8u && e->capacity<=65536u-spare_bytes) {
        spare_payloads[spare_count++]=(SparePayload){e->bytes,e->capacity};
        spare_bytes+=e->capacity;
    } else free(e->bytes);
    e->bytes = NULL;
    e->capacity = 0;
    e->valid = 0;
}
static int take_spare(PackEntry *entry,unsigned bytes) {
    unsigned best=spare_count;
    for(unsigned i=0;i<spare_count;++i)
        if(spare_payloads[i].capacity>=bytes &&
            (best==spare_count || spare_payloads[i].capacity<spare_payloads[best].capacity))best=i;
    if(best==spare_count)return 0;
    SparePayload p=spare_payloads[best];
    spare_payloads[best]=spare_payloads[--spare_count];spare_bytes-=p.capacity;
    entry->bytes=p.bytes;entry->capacity=p.capacity;cache_bytes+=p.capacity;
    append_payload(entry);return 1;
}
static void trim_spare(void) {
    SparePayload p=spare_payloads[--spare_count];spare_bytes-=p.capacity;free(p.bytes);
}
static int reserve_entry(PackEntry *entry, unsigned bytes) {
    if (entry->capacity >= bytes) return 1;
    /* Matching inputs have already been materialized before this function.
     * Release the old ownership first, then use the smallest fitting spare. */
    release_payload(entry);
    for(;;) {
        if(take_spare(entry,bytes))return 1;
        while(spare_count && cache_bytes+spare_bytes+bytes>PACK_BUDGET)trim_spare();
        if(cache_bytes+spare_bytes+bytes<=PACK_BUDGET)break;
        PackEntry *victim = oldest_payload;
        if (!victim) return 0;
        PACK_STAT(++payload_evictions);
        release_payload(victim);
        /* Releasing payload must not erase a hot stage's bypass history. */
        victim->cooldown = PACK_COOLDOWN;
    }
    /* A failed allocation merely leaves this stage on the native path. */
    entry->bytes = malloc(bytes);
    if (!entry->bytes) return 0;
    entry->capacity = bytes;
    cache_bytes += bytes;
    append_payload(entry);
    return 1;
}

/* Matching inputs remain owned by the entry until this stage is finished.
 * Compare at capture time, without saving caller pointers. Replay must use the
 * OLD entry's metadata length even when a later call changes the stage layout. */
static const float *pending_values(unsigned index) {
    const PackCall *call = &pending.calls[index];
    const unsigned char *base = index < pending.matching_prefix
        ? pending.entry->bytes + pending.entry->calls * sizeof(PackCall)
        : pending.data;
    return (const float *)(base + call->data_offset);
}

/* A cold layout proves each setter independently over the complete reserved
 * stage. Generated bone banks can reserve 8 KiB with 128 vec4 setters: checking
 * untouched bytes one at a time made this safety check scan a million bytes
 * through a scalar branch loop. Compare bounded vectors, including every tail
 * byte, without weakening the no-other-writes proof or adding scratch storage.
 * The ranges can start at any word boundary, so loads are intentionally unaligned.
 */
static int probe_untouched(const unsigned char *data,unsigned bytes) {
    const uint8x16_t sentinel=vdupq_n_u8(0xa5);
    while (bytes>=64u) {
        uint8x16_t changed=veorq_u8(vld1q_u8(data),sentinel);
        changed=vorrq_u8(changed,veorq_u8(vld1q_u8(data+16u),sentinel));
        changed=vorrq_u8(changed,veorq_u8(vld1q_u8(data+32u),sentinel));
        changed=vorrq_u8(changed,veorq_u8(vld1q_u8(data+48u),sentinel));
        if (mcsm_vector_any(changed)) return 0;
        data+=64u;bytes-=64u;
    }
    while (bytes>=16u) {
        if (mcsm_vector_any(veorq_u8(vld1q_u8(data),sentinel))) return 0;
        data+=16u;bytes-=16u;
    }
    while (bytes--) if (*data++!=0xa5) return 0;
    return 1;
}

/* Generated U*_* banks contain FP32 vec4 parameters and vec4 arrays. Prove the
 * WHOLE set of written ranges is disjoint before replacing native packing.
 * Other types and overlapping ranges retain the original ordered-prefix path.
 * Default uniform resource indices and setter offsets count 32-bit words;
 * require every range to fit both its array and the native reservation.
 * The layout is checked only when committing a new baseline, never per draw.
 */
static int disjoint_vec4_layout(void) {
    unsigned starts[PACK_CALLS];
    const unsigned words = pending.packed_bytes / sizeof(float);
    unsigned max_count = 0;
    if (!pending.count || words < 4u) return 0;
    for (unsigned i = 0; i < pending.count; ++i) {
        const PackCall *c = &pending.calls[i];
        if (!c->count ||
            sceGxmProgramParameterGetCategory(c->parameter) != SCE_GXM_PARAMETER_CATEGORY_UNIFORM ||
            sceGxmProgramParameterGetType(c->parameter) != SCE_GXM_PARAMETER_TYPE_F32 ||
            sceGxmProgramParameterGetComponentCount(c->parameter) != 4u) return 0;
        const unsigned array_size = sceGxmProgramParameterGetArraySize(c->parameter);
        if (!array_size || array_size > PACK_BYTES / 16u ||
            c->offset >= array_size * 4u || c->count > array_size * 4u - c->offset ||
            c->count > words) return 0;
        const unsigned resource = sceGxmProgramParameterGetResourceIndex(c->parameter);
        if (resource > words - c->count || c->offset > words - c->count - resource) return 0;
        const unsigned start = resource + c->offset;
        for (unsigned j = 0; j < i; ++j)
            if (start < starts[j] + pending.calls[j].count && starts[j] < start + c->count) return 0;
        starts[i] = start;
        if (max_count < c->count) max_count = c->count;
    }
    /* Check the SDK's actual packing once for this complete layout. A plain
     * CPU scratch buffer suffices: SetUniformDataF has no context/GPU argument.
     * Distinct finite values expose reordering, padding, conversion or a wrong
     * resource-index interpretation. Never enable sparse reuse on that layout
     * if the native writes differ from the predicted disjoint byte ranges.
     */
    const unsigned sample_offset = (pending.packed_bytes + 3u) & ~3u;
    unsigned char *probe = malloc(sample_offset + max_count * sizeof(float));
    if (!probe) return 0;
    /* Verify raw FP32 packing too: signed zero, infinity and NaN payloads may
     * never be normalized by our memcpy path. Use byte data under -ffast-math. */
    static const uint32_t values[][4] = {
        {0x3fa00000u,0xc0200000u,0x3e800000u,0x42804000u},
        {0x80000000u,0x7f800000u,0x7fc12345u,0xff800000u},
        {0x00000001u,0x007fffffu,0xffcabcdeu,0x00000000u}
    };
    uint32_t *sample_values = (uint32_t *)(probe + sample_offset);
    int valid = 1;
    for (unsigned i = 0; i < pending.count && valid; ++i)for(unsigned sample=0;sample<3 && valid;++sample) {
        memset(probe, 0xa5, pending.packed_bytes);
        const unsigned start = starts[i] * sizeof(float);
        const PackCall *c = &pending.calls[i];
        const unsigned bytes = c->count * sizeof(float);
        /* Different bits in every vector expose array replication/reordering.
         * The first vector also retains the exact IEEE edge patterns above. */
        for (unsigned j = 0; j < c->count; ++j)
            sample_values[j] = values[sample][j % 4u] ^ ((j / 4u) * 0x00010101u);
        if (__real_sceGxmSetUniformDataF(probe, pending.calls[i].parameter,
                                       c->offset, c->count, (const float *)sample_values) < 0 ||
            memcmp(probe + start, sample_values, bytes)) { valid = 0; break; }
        if (!probe_untouched(probe,start) ||
            !probe_untouched(probe+start+bytes,
                pending.packed_bytes-start-bytes)) valid=0;
    }
    free(probe);
    return valid;
}

__attribute__((noinline))
static void finish_stage_captured(void) {
    /* Each admitted direct call already wrote exactly its native FP32 range.
     * No value capture, complete-stage copy or deferred replay is required. */
    if(pending.entry->valid & PACK_DIRECT_ARRAY) {
        pending.entry->miss_streak=0;
        PACK_STAT(++window_hits);
        PACK_STAT(window_avoided+=pending.count);
        return;
    }
    const unsigned meta_bytes = pending.count * sizeof(PackCall);
    const unsigned inputs = meta_bytes + pending.data_bytes;
    PackEntry *e = pending.entry;
    unsigned first_changed = 0;
    const int same_layout = pending.count >= PACK_MIN_CALLS && pending.layout_matches &&
        e->valid && e->calls == pending.count && e->data_bytes == pending.data_bytes &&
        e->packed_bytes == pending.packed_bytes;
    if (same_layout) {
        /* A moving object often changes a suffix (world/bone matrices) while
         * earlier lighting/material values stay constant. Reuse that prefix
         * immediately, without waiting for the entire animated stage to stop.
         * Replay EVERY setter from the first change onward in original order:
         * this remains correct even if two setters' packed ranges overlap. */
        first_changed = pending.matching_prefix;
    }
    if (first_changed == pending.count && same_layout) {
        memcpy(pending.buffer, e->bytes + inputs, pending.packed_bytes);
        touch_payload(e);
        e->miss_streak = 0;
        PACK_STAT(++window_hits);
        PACK_STAT(window_avoided += pending.count);
        return;
    }

    /* Crowded animated scenes often change bones in the middle of an otherwise
     * constant bank. For a proven disjoint vec4 layout, reconstruct the baseline
     * and replay EVERY changed setter in its native order. Unchanged suffixes
     * need no upload. Aliased/unknown layouts still replay the entire suffix.
     */
    if (same_layout && (e->valid & PACK_DISJOINT_VEC4) &&
        pending.matching_calls >= PACK_MIN_CALLS) {
        memcpy(pending.buffer, e->bytes + inputs, pending.packed_bytes);
        int failed=0;
        for (unsigned i = 0; i < pending.count; ++i) {
            if (pending.unchanged[i / 32u] & (1u << (i % 32u))) continue;
            const PackCall *c = &pending.calls[i];
            if(__real_sceGxmSetUniformDataF(pending.buffer,c->parameter,
                c->offset,c->count,pending_values(i))<0)failed=1;
        }
        if(failed){e->valid=0;e->cooldown=PACK_COOLDOWN;return;}
        PACK_STAT(window_avoided += pending.matching_calls);
        PACK_STAT(++partial_stages);
        e->miss_streak = 0;
        touch_payload(e);
        PACK_STAT(++baseline_reuses);
        PACK_STAT(baseline_copy_bytes += inputs + pending.packed_bytes);
        return;
    }

    /* Small prefixes do not justify copying a complete packed stage. */
    if (first_changed < PACK_MIN_CALLS) first_changed = 0;
    if (first_changed) {
        memcpy(pending.buffer, e->bytes + inputs, pending.packed_bytes);
        PACK_STAT(window_avoided += first_changed);
        PACK_STAT(++partial_stages);
    }
    int failed = 0;
    for (unsigned i = first_changed; i < pending.count; ++i) {
        const PackCall *call = &pending.calls[i];
        if (__real_sceGxmSetUniformDataF(pending.buffer, call->parameter,
              call->offset, call->count,
              pending_values(i)) < 0) failed = 1;
    }
    /* Even a single array can use a verified direct plan. Unsupported short
     * stages still bypass deferred caching; it cannot amortize their capture. */
    unsigned layout_flags = same_layout ? (e->valid & PACK_DIRECT_FLAGS)
        : (!failed && disjoint_vec4_layout() ? PACK_DISJOINT_VEC4 : 0u);
    if (layout_flags == PACK_DISJOINT_VEC4 && pending.count < PACK_MIN_CALLS)
        layout_flags=PACK_DIRECT_ARRAY;
    if (layout_flags == PACK_DISJOINT_VEC4)
        for (unsigned i=0;i<pending.count;++i)
            if (pending.calls[i].offset || pending.calls[i].count!=4u ||
                sceGxmProgramParameterGetArraySize(pending.calls[i].parameter)!=1u) {
                layout_flags=PACK_DIRECT_ARRAY;
                break;
            }
    if (pending.count < PACK_MIN_CALLS && !layout_flags) {
        e->valid = 0;
        e->cooldown = PACK_COOLDOWN;
        e->miss_streak = 0;
        PACK_STAT(++window_bypass);
        return;
    }
    PACK_STAT(++window_misses);
    /* Frequently changing matrices/skinning stay native after four misses.
     * Probe one in 33 subsequent uploads; an exact hit restores normal reuse. */
    if (first_changed) e->miss_streak = 0;
    else if (e->miss_streak < PACK_MISS_LIMIT) ++e->miss_streak;
    if (e->miss_streak == PACK_MISS_LIMIT) e->cooldown = PACK_COOLDOWN;
    if (failed) { e->valid = 0; e->cooldown = PACK_COOLDOWN; return; }
    /* A partial hit already proved that this layout and its prefix match the
     * cached baseline. The copied packed bytes plus EVERY suffix setter above
     * fully define the current result, including overlapping writes. Keep that
     * baseline for the next draw instead of copying metadata, input values and
     * the packed stage back on every animated object. Future comparisons still
     * inspect all current inputs; a changed prefix takes the ordinary miss path.
     * Never retain the native ring pointer, and never skip a changed setter. */
    if (first_changed) {
        touch_payload(e);
        PACK_STAT(++baseline_reuses);
        PACK_STAT(baseline_copy_bytes += inputs + pending.packed_bytes);
        return;
    }
    /* A short prefix or changed layout takes a full miss. Materialize its
     * matching bytes before reserve_entry can release or resize the old entry.
     * Full/partial hits above need no scratch copy of their matching inputs. */
    if (pending.prefix_bytes) {
        memcpy(pending.data, e->bytes + e->calls * sizeof(PackCall), pending.prefix_bytes);
        PACK_STAT(capture_bytes_avoided -= pending.prefix_bytes);
        PACK_STAT(capture_calls_avoided -= pending.matching_prefix);
    }
    if (!reserve_entry(e, inputs + pending.packed_bytes)) {
        e->cooldown = PACK_COOLDOWN;
        return;
    }
    memcpy(e->bytes, pending.calls, meta_bytes);
    memcpy(e->bytes + meta_bytes, pending.data, pending.data_bytes);
    memcpy(e->bytes + inputs, pending.buffer, pending.packed_bytes);
    if(layout_flags&PACK_DIRECT_FLAGS) {
        PackCall *plan=(PackCall *)e->bytes;
        for(unsigned i=0;i<pending.count;++i) {
            const unsigned native_offset = plan[i].offset;
            plan[i].offset=(sceGxmProgramParameterGetResourceIndex(plan[i].parameter)+native_offset)*sizeof(float);
            plan[i].data_offset=native_offset;
        }
    }
    e->calls = pending.count;
    e->data_bytes = pending.data_bytes;
    e->packed_bytes = pending.packed_bytes;
    touch_payload(e);
    e->valid = 1u | layout_flags;
}

/* Leave the frequent register-only stage boundary small enough to inline.
 * Deferred capture/probing and array handling retain their own cold frame. */
__attribute__((always_inline))
static inline void finish_stage(void) {
    if (!pending.active) return;
    pending.active=0;
    if(pending.direct_mode) {
        pending.entry->miss_streak=0;
        PACK_STAT(++window_hits);
        PACK_STAT(window_avoided+=pending.count);
        return;
    }
    finish_stage_captured();
}

static void begin_stage(const void *buffer, unsigned stage, int bind_result) {
    if (scope_depth != 1) return;
    if (bind_result < 0 || !draw_program || !buffer || buffer != last_reservation ||
        !last_reservation_bytes || last_reservation_bytes > PACK_BYTES) {
        PACK_STAT(++window_bypass);
        last_reservation = NULL;
        return;
    }
    pending.buffer = (void *)buffer;
    PackEntry *e = find_entry(draw_program, stage, 1);
    if (!e) { PACK_STAT(++window_bypass); last_reservation = NULL; return; }
    touch_payload(e);
    if (e->cooldown) {
        --e->cooldown;
        PACK_STAT(++window_bypass);
        last_reservation = NULL;
        return;
    }
    pending.entry = e;
    pending.stage = stage;
    pending.packed_bytes = last_reservation_bytes;
    if((e->valid&PACK_DISJOINT_VEC4) && e->packed_bytes!=pending.packed_bytes)
        e->valid=0; /* encoded direct-plan offsets cannot enter deferred replay */
    pending.direct_mode=(e->valid&PACK_DISJOINT_VEC4) &&
        e->packed_bytes==pending.packed_bytes;
    pending.active=1;
    pending.count=0;
    if(pending.direct_mode) {last_reservation=NULL;return;}
    if(e->valid&PACK_DIRECT_ARRAY) {
        if(e->packed_bytes==pending.packed_bytes) {last_reservation=NULL;return;}
        e->valid=0;
    }
    pending.count = pending.data_bytes = 0;
    pending.matching_prefix = pending.prefix_bytes = 0;
    pending.matching_calls = 0;
    memset(pending.unchanged, 0, sizeof(pending.unchanged));
    pending.layout_matches = e->valid;
    pending.active = 1;
    last_reservation = NULL;
}

#ifdef DEBUG_SOLOADER
/* The pinned ring is 2 MiB and wraps without consulting the GPU. Account for
 * every reservation, including the tail lost at each wrap, and report any that
 * lands on bytes belonging to a frame the GPU has not finished. */
#define RING_BYTES (2u * 1024u * 1024u)
extern uint32_t vgl_framecount;
static uint64_t ring_position, ring_frame_start[16];
static uint32_t ring_frame;
static unsigned ring_index, ring_peak, ring_overlaps, ring_overlap_draws_logged;
static void ring_audit(unsigned bytes) {
    const uint32_t frame = vgl_framecount;
    if (frame != ring_frame) {
        const uint64_t used = ring_position - ring_frame_start[ring_frame & 15u];
        if (used > ring_peak && used < 64u * 1024u * 1024u) ring_peak = (unsigned)used;
        ring_frame = frame;
        ring_frame_start[frame & 15u] = ring_position;
        if (!(frame & 1023u))
            _log_print(LT_INFO, "URING peak_frame=%uKB overlaps=%u", ring_peak / 1024u, ring_overlaps);
    }
    if (ring_index + bytes >= RING_BYTES) {
        ring_position += RING_BYTES - ring_index;
        ring_index = 0;
    }
    ring_index += bytes;
    ring_position += bytes;
    uint32_t pending_frame;
    if (frame < 4u || ring_position < RING_BYTES ||
        ring_position - RING_BYTES <= ring_frame_start[(frame - 3u) & 15u]) return;
    if (!mcsm_gpu_completed_before(frame, &pending_frame)) pending_frame = frame - 3u;
    if (ring_position - RING_BYTES <= ring_frame_start[pending_frame & 15u]) return;
    if (!ring_overlaps++ || (ring_overlap_draws_logged != frame && !(ring_overlaps & 63u))) {
        ring_overlap_draws_logged = frame;
        _log_print(LT_WARN, "URING OVERLAP frame=%u unfinished=%u count=%u", frame, pending_frame, ring_overlaps);
    }
}
#endif

void *__wrap_vglReserveUniformCircularPoolBuffer(unsigned bytes) {
    finish_stage(); /* complete old contents BEFORE a possible native ring wrap */
#ifdef DEBUG_SOLOADER
    ring_audit(bytes);
#endif
    void *result = __real_vglReserveUniformCircularPoolBuffer(bytes);
    if (scope_depth == 1) {
        last_reservation = result;
        last_reservation_bytes = bytes;
    }
    return result;
}

int __wrap_sceGxmSetVertexDefaultUniformBuffer(SceGxmContext *context, const void *buffer) {
    finish_stage();
    const int rc = __real_sceGxmSetVertexDefaultUniformBuffer(context, buffer);
    begin_stage(buffer, 0, rc);
    return rc;
}

int __wrap_sceGxmSetFragmentDefaultUniformBuffer(SceGxmContext *context, const void *buffer) {
    finish_stage();
    const int rc = __real_sceGxmSetFragmentDefaultUniformBuffer(context, buffer);
    begin_stage(buffer, 1, rc);
    return rc;
}

__attribute__((noinline))
static int uniform_pack_capture(void *buffer, const SceGxmProgramParameter *parameter,
                               unsigned offset, unsigned count, const float *data) {
    if (scope_depth == 1 && pending.active) {
        if (buffer == pending.buffer && parameter && data && count &&
            pending.count < PACK_CALLS && count <= (PACK_BYTES - pending.data_bytes) / 4u) {
            const unsigned index = pending.count++;
            PackCall *call = &pending.calls[index];
            call->parameter = parameter;
            call->offset = offset;
            call->count = count;
            call->data_offset = pending.data_bytes;
            PackEntry *e = pending.entry;
            /* Validate each layout record exactly, even after the first value
             * changes. A late layout change requires replay of the whole stage.
             * Matching prefix values are already an immutable byte snapshot. */
            if (pending.layout_matches) {
                if (index >= e->calls) pending.layout_matches = 0;
                else {
                    const PackCall *expected = (const PackCall *)e->bytes + index;
                    if (expected->parameter != parameter || expected->offset != offset ||
                        expected->count != count || expected->data_offset != pending.data_bytes)
                        pending.layout_matches = 0;
                }
            }
            const int same = pending.layout_matches &&
                (pending.matching_prefix == index || (e->valid & PACK_DISJOINT_VEC4)) &&
                    mcsm_bytes_equal(e->bytes + e->calls * sizeof(PackCall) + pending.data_bytes,
                                     data, count * 4u);
            if (same) {
                ++pending.matching_calls;
                pending.unchanged[index / 32u] |= 1u << (index % 32u);
            }
            if (same && pending.matching_prefix == index) {
                ++pending.matching_prefix;
                pending.prefix_bytes += count * 4u;
                PACK_STAT(++capture_calls_avoided);
                PACK_STAT(capture_bytes_avoided += count * 4u);
            } else {
                memcpy(pending.data + pending.data_bytes, data, count * 4u);
            }
            pending.data_bytes += count * 4u;
            return 0; /* pinned custom helper ignores each setter result */
        }
        /* Unknown or oversized stage: preserve all prior writes before this call,
         * then forward the remainder immediately. Never cache a partial stage. */
        const unsigned saved_count = pending.count;
        /* Suppress cache commit/hit by replaying this prefix directly. */
        pending.active = 0;
        pending.entry->valid = 0;
        pending.entry->cooldown = PACK_COOLDOWN;
        for (unsigned i = 0; i < saved_count; ++i) {
            const PackCall *call = &pending.calls[i];
            __real_sceGxmSetUniformDataF(pending.buffer, call->parameter,
                call->offset, call->count, pending_values(i));
        }
        PACK_STAT(++window_bypass);
    }
    return __real_sceGxmSetUniformDataF(buffer, parameter, offset, count, data);
}

/* Keep the large copy loop and its register saves off the common vec4 path.
 * A source overlapping its destination resumes native packing: a forward byte
 * copy must not invent a different result for an aliased native setter. */
__attribute__((noinline))
static int direct_array_copy(unsigned char *dst, const unsigned char *src, unsigned bytes) {
    const uintptr_t d = (uintptr_t)dst, s = (uintptr_t)src;
    if (d >= s ? d - s < bytes : s - d < bytes) return 0;
    mcsm_copy_bytes(dst,src,bytes);
    return 1;
}

__attribute__((noinline))
static int uniform_pack_array_direct(void *buffer, const SceGxmProgramParameter *parameter,
                                    unsigned offset, unsigned count, const float *data) {
    PackEntry *e=pending.entry;
    const unsigned index=pending.count;
    if(buffer==pending.buffer && data && index<e->calls) {
        const PackCall *expected=(const PackCall *)e->bytes+index;
        if(expected->parameter==parameter && expected->data_offset==offset && expected->count==count &&
            direct_array_copy((unsigned char *)buffer+expected->offset,
                              (const unsigned char *)data,count*sizeof(float))) {
            pending.count=index+1u;
            return 0;
        }
    }
    pending.active=0;e->valid=0;e->miss_streak=e->cooldown=0;
    return uniform_pack_capture(buffer,parameter,offset,count,data);
}

/* Arrays dispatch off the small-register hot path. In particular, adding
 * offset/count checks and a copy call to that path made GCC spill its argument
 * registers on every vec4 upload. Keep its original small function body. */
__attribute__((noinline))
static int uniform_pack_deferred(void *buffer, const SceGxmProgramParameter *parameter,
                                 unsigned offset, unsigned count, const float *data) {
    if(scope_depth==1 && pending.active && (pending.entry->valid&PACK_DIRECT_ARRAY))
        return uniform_pack_array_direct(buffer,parameter,offset,count,data);
    return uniform_pack_capture(buffer,parameter,offset,count,data);
}

int __wrap_sceGxmSetUniformDataF(void *buffer, const SceGxmProgramParameter *parameter,
                               unsigned offset, unsigned count, const float *data) {
    if(scope_depth==1 && pending.active && pending.direct_mode) {
            PackEntry *e=pending.entry;
            const unsigned index=pending.count;
            if(buffer==pending.buffer && data && index<e->calls) {
                const PackCall *expected=(const PackCall *)e->bytes+index;
                if(expected->parameter==parameter && !offset && count==4u) {
                    /* A cold native probe validated this exact immutable
                     * parameter. Preserve current ring padding and source bits. */
                    vst1q_u8((unsigned char *)buffer+expected->offset,
                        vld1q_u8((const unsigned char *)data));
                    pending.count=index+1u;
                    return 0;
                }
            }
            /* Earlier direct writes are native-equivalent and in order. Resume
             * native packing for the changed sequence without replay/undo. */
            pending.active=0;e->valid=0;e->miss_streak=e->cooldown=0;
    }
    return uniform_pack_deferred(buffer,parameter,offset,count,data);
}

static void enter_custom_draw(void) {
    finish_stage();
    ++scope_depth;
    if (scope_depth == 1) draw_program = cur_program;
    last_reservation = NULL;
}

static void leave_custom_draw(void) {
    finish_stage();
    last_reservation = NULL;
    --scope_depth;
    if (!scope_depth) draw_program = 0;
}

uintptr_t __wrap__glDrawArrays_CustomShadersIMPL(uintptr_t first, uintptr_t count,
                                               uintptr_t instanced) {
    extern int mcsm_framebuffer_draw_valid(void);
    if (!mcsm_framebuffer_draw_valid()) return 0;
    enter_custom_draw();
    uintptr_t result = __real__glDrawArrays_CustomShadersIMPL(first, count, instanced);
    leave_custom_draw();
    return result;
}

uintptr_t __wrap__glDrawElements_CustomShadersIMPL(uintptr_t indices, uintptr_t count,
                                                 uintptr_t top_index, uintptr_t source) {
    extern int mcsm_framebuffer_draw_valid(void);
    if (!mcsm_framebuffer_draw_valid()) return 0;
    enter_custom_draw();
    uintptr_t result = __real__glDrawElements_CustomShadersIMPL(indices, count, top_index, source);
    leave_custom_draw();
    return result;
}

static void forget_program(GLuint program) {
    finish_stage();
    for (unsigned stage = 0; stage < 2; ++stage) {
        PackEntry *e = find_entry(program, stage, 0);
        if (!e) continue;
        e->valid = 0;
        e->miss_streak = e->cooldown = 0;
    }
    last_reservation = NULL;
}

static void forget_all_programs(void) {
    finish_stage();
    if (++uniform_epoch == 0u) {
        /* Only four billion invalidations can reach this path. Never let an
         * ancient epoch match after wrap, even for a slot unused for years. */
        for (unsigned i = 0; i < PACK_SLOTS; ++i) entries[i].epoch = 0;
        uniform_epoch = 1u;
    }
    last_reservation = NULL;
}

void __wrap_glLinkProgram(GLuint program) {
    forget_program(program);
    __real_glLinkProgram(program);
}

void __wrap_glProgramBinary(GLuint program, GLenum format, const void *binary, GLsizei bytes) {
    forget_program(program);
    __real_glProgramBinary(program, format, binary, bytes);
}

void __wrap_glDeleteProgram(GLuint program) {
    forget_program(program);
    for (unsigned stage = 0; stage < 2; ++stage) {
        PackEntry *e = find_entry(program, stage, 0);
        if (e) release_payload(e);
    }
    __real_glDeleteProgram(program);
}

/* The pinned driver can replace attached shader pointers immediately, before
 * link. Binary load/compile can affect several programs sharing the shader.
 * These rare lifecycle operations conservatively invalidate prior layouts. */
void __wrap_glAttachShader(GLuint program, GLuint shader) {
    forget_program(program);
    __real_glAttachShader(program, shader);
}

void __wrap_glCompileShader(GLuint shader) {
    forget_all_programs();
    __real_glCompileShader(shader);
}

void __wrap_glShaderBinary(GLsizei count, const GLuint *shaders, GLenum format,
                           const void *binary, GLsizei bytes) {
    forget_all_programs();
    __real_glShaderBinary(count, shaders, format, binary, bytes);
}

#ifdef DEBUG_SOLOADER
void mcsm_uniform_pack_publish(void) {
    mcsm_perf_uniform_cache(window_hits, window_misses, window_avoided, window_bypass);
    window_hits = window_misses = window_avoided = window_bypass = 0;
    atomic_store_explicit(&published_partial,partial_stages,memory_order_relaxed);
    atomic_store_explicit(&published_metadata_evictions,metadata_evictions,memory_order_relaxed);
    atomic_store_explicit(&published_payload_evictions,payload_evictions,memory_order_relaxed);
    atomic_store_explicit(&published_bytes,cache_bytes+spare_bytes,memory_order_relaxed);
    atomic_store_explicit(&published_baseline_reuses,baseline_reuses,memory_order_relaxed);
    atomic_store_explicit(&published_baseline_copy_bytes,baseline_copy_bytes,memory_order_relaxed);
    atomic_store_explicit(&published_capture_calls,capture_calls_avoided,memory_order_relaxed);
    atomic_store_explicit(&published_capture_bytes,capture_bytes_avoided,memory_order_relaxed);
}

void mcsm_uniform_capture_snapshot(unsigned values[2]) {
    values[0]=atomic_load_explicit(&published_capture_calls,memory_order_relaxed);
    values[1]=atomic_load_explicit(&published_capture_bytes,memory_order_relaxed);
}

void mcsm_uniform_baseline_snapshot(unsigned values[2]) {
    values[0]=atomic_load_explicit(&published_baseline_reuses,memory_order_relaxed);
    values[1]=atomic_load_explicit(&published_baseline_copy_bytes,memory_order_relaxed);
}

void mcsm_uniform_pack_detail_snapshot(unsigned values[4]) {
    atomic_uint *fields[]={&published_partial,&published_metadata_evictions,&published_payload_evictions,&published_bytes};
    for (unsigned i=0;i<4;++i) values[i]=atomic_load_explicit(fields[i],memory_order_relaxed);
}
#endif
