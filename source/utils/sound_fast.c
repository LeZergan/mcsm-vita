/* Two loops of the sound library, in NEON. First its three-band equalizer.
 *
 * In heavy scenes mixing took 23 to 31 ms of every 42.7 ms of sound, on a core
 * the game needs, ahead of the game's own threads. The largest part of the slow
 * mixes was this equalizer in its 24 dB setting: eight filters of the second
 * order for each sample of each channel, one operation after the other, every
 * number read from memory and written back each time.
 *
 *   low:   x -> L1 -> L2                 out = low*a + high*c + mid*b
 *   mid:   x -> M1 -> M2 -> M3 -> M4
 *   high:  x -> H1 -> H2
 *
 * Here two channels and two filters share a vector: [L1 M1], [L2 M2] over a
 * block of samples, then [H1 M3], [H2 M4]. The second vector of each pass works
 * one sample behind the first, so that neither waits for the other. The filters
 * keep their two past values where the library keeps them, so both versions can
 * take turns. Numbers differ from the library's in the last bit or so: it does
 * not add in the same order everywhere itself.
 *
 * The other two settings (12 and 48 dB) stay with the library. */
#include <arm_neon.h>
#include <kubridge.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <psp2/io/stat.h>
#include "sound_fast.h"
#include "logger.h"

extern uintptr_t so_alloc_arena(so_module *, uintptr_t, uintptr_t, size_t);

typedef struct { float past[2]; const float *number; uint32_t unused; } Filter; /* number[4..8]: b0 b1 b2 a1 a2 */
#define BLOCK 256u
typedef struct { float32x4_t b0, b1, b2, a1, a2, one, two; } Four;
static int (*process_native)(uint8_t *, const float *, float *, unsigned, unsigned);

#define FILTER(f, in, out) do { \
        const float32x4_t now = vmlsq_f32(vmlsq_f32((in), (f).two, (f).a2), (f).one, (f).a1); \
        (out) = vmlaq_f32(vmlaq_f32(vmulq_f32((f).two, (f).b2), (f).one, (f).b1), now, (f).b0); \
        (f).two = (f).one; (f).one = now; \
    } while (0)

/* Filters p and q, each for two channels; `right` is the same as left for a lone channel. */
static inline float32x4_t numbers(const Filter *p, const Filter *pr, const Filter *q, const Filter *qr, unsigned i) {
    const float v[4] = { p->number[i], pr->number[i], q->number[i], qr->number[i] };
    return vld1q_f32(v);
}
static inline Four load(const Filter *p, const Filter *q, unsigned next) {
    const Filter *pr = p + next, *qr = q + next;
    Four f = { numbers(p, pr, q, qr, 4), numbers(p, pr, q, qr, 5), numbers(p, pr, q, qr, 6), numbers(p, pr, q, qr, 7), numbers(p, pr, q, qr, 8),
               { p->past[0], pr->past[0], q->past[0], qr->past[0] }, { p->past[1], pr->past[1], q->past[1], qr->past[1] } };
    return f;
}
static inline void keep(const Four *f, Filter *p, Filter *q, unsigned next) {
    /* The right one first: without a right channel both are the same place. */
    p[next].past[0] = vgetq_lane_f32(f->one, 1); q[next].past[0] = vgetq_lane_f32(f->one, 3);
    p[next].past[1] = vgetq_lane_f32(f->two, 1); q[next].past[1] = vgetq_lane_f32(f->two, 3);
    p->past[0] = vgetq_lane_f32(f->one, 0); q->past[0] = vgetq_lane_f32(f->one, 2);
    p->past[1] = vgetq_lane_f32(f->two, 0); q->past[1] = vgetq_lane_f32(f->two, 2);
}
static inline float32x2_t sample(const float *in, unsigned next) { return next ? vld1_f32(in) : vld1_dup_f32(in); }

/* One or two channels of an equalizer, starting at channel c. */
static void equalize(uint8_t *eq, const float *in, float *out, unsigned count, unsigned step, unsigned c, unsigned next) {
    Filter *const l = (Filter *)(eq + 960) + c, *const h = (Filter *)(eq + 7104) + c;
    Filter *const m = (Filter *)(eq + 3008) + c, *const n = (Filter *)(eq + 5056) + c;
    const float a = *(const float *)(eq + 9156), b = *(const float *)(eq + 9176), z = *(const float *)(eq + 9196);
    Four l1m1 = load(l, m, next), l2m2 = load(l + 32, m + 32, next), h1m3 = load(h, n, next), h2m4 = load(h + 32, n + 32, next);
    float32x4_t middle[BLOCK]; /* low, finished, and the middle band half way */
    in += c; out += c;
    while (count) {
        const unsigned many = count < BLOCK ? count : BLOCK;
        const float *from = in;
        {
            Four f = l1m1, g = l2m2;
            float32x4_t half, done;
            float32x2_t x = sample(from, next);
            FILTER(f, vcombine_f32(x, x), half);
            for (unsigned i = 1; i < many; ++i) {
                from += step;
                x = sample(from, next);
                const float32x4_t behind = half;
                FILTER(f, vcombine_f32(x, x), half);
                FILTER(g, behind, done);
                middle[i - 1] = done;
            }
            FILTER(g, half, done);
            middle[many - 1] = done;
            l1m1 = f; l2m2 = g;
        }
        {
            Four f = h1m3, g = h2m4;
            float32x4_t half, done;
            float32x2_t low = vget_low_f32(middle[0]);
            FILTER(f, vcombine_f32(sample(in, next), vget_high_f32(middle[0])), half);
            for (unsigned i = 1; i <= many; ++i) {
                const float32x4_t behind = half;
                const float32x2_t under = low;
                if (i < many) {
                    in += step;
                    low = vget_low_f32(middle[i]);
                    FILTER(f, vcombine_f32(sample(in, next), vget_high_f32(middle[i])), half);
                }
                FILTER(g, behind, done);
                const float32x2_t sum = vmla_n_f32(vmla_n_f32(vmul_n_f32(under, a), vget_low_f32(done), z), vget_high_f32(done), b);
                if (next) vst1_f32(out, sum); else vst1_lane_f32(out, sum, 0);
                out += step;
            }
            in += step;
            h1m3 = f; h2m4 = g;
        }
        count -= many;
    }
    keep(&l1m1, l, m, next); keep(&l2m2, l + 32, m + 32, next); keep(&h1m3, h, n, next); keep(&h2m4, h + 32, n + 32, next);
}
static int process(uint8_t *eq, const float *in, float *out, unsigned count, unsigned channels) {
    if (*(const uint32_t *)(eq + 9228) != 1u || !count || channels > 32u) return process_native(eq, in, out, count, channels);
    for (unsigned c = 0; c < channels; c += 2) equalize(eq, in, out, count, channels, c, c + 1u < channels);
    return 0;
}

/* The transform of the Vorbis decoder: N = 128 or 1024 numbers, in place. It is
 * a cosine transform (DCT-IV), with the second half of the result first and the
 * first half after it, negated:
 *
 *   d[k] = sum over i of x[i] * cos(pi/N * (k + 1/2) * (i + 1/2))
 *
 * The library works it out one number at a time. Here it becomes a complex
 * Fourier transform of N/2 points with a turn before and after, four at a time;
 * each step writes its results in order, so nothing has to be sorted. */
#define POINTS 512u
typedef struct {
    unsigned points;
    float turn_re[POINTS], turn_im[POINTS]; /* exp(-i pi (4k + 1/2) / 4N) */
    float root[6][POINTS / 4];              /* w^p, w^2p, w^3p: re, im */
} Turns;
static Turns turns[2] __attribute__((aligned(16)));

static void make_turns(Turns *t, unsigned points) {
    const double pi = 3.14159265358979323846;
    t->points = points;
    for (unsigned k = 0; k < points; ++k) {
        const double angle = -pi * (4.0 * k + 0.5) / (8.0 * points);
        t->turn_re[k] = (float)cos(angle); t->turn_im[k] = (float)sin(angle);
    }
    for (unsigned p = 0; p < points / 4u; ++p)
        for (unsigned k = 0; k < 3u; ++k) {
            const double angle = -2.0 * pi * (k + 1u) * p / points;
            t->root[2 * k][p] = (float)cos(angle); t->root[2 * k + 1][p] = (float)sin(angle);
        }
}
typedef struct { float32x4_t re, im; } Pair;
static inline __attribute__((always_inline)) Pair turned(float32x4_t re, float32x4_t im, float32x4_t c, float32x4_t s) {
    return (Pair){ vmlsq_f32(vmulq_f32(re, c), im, s), vmlaq_f32(vmulq_f32(im, c), re, s) };
}
/* Four points into four, before their turns. */
static inline __attribute__((always_inline)) void cross(const float *re, const float *im, unsigned apart, Pair o[4]) {
    const float32x4_t ar = vld1q_f32(re), ai = vld1q_f32(im), br = vld1q_f32(re + apart), bi = vld1q_f32(im + apart);
    const float32x4_t cr = vld1q_f32(re + 2 * apart), ci = vld1q_f32(im + 2 * apart), dr = vld1q_f32(re + 3 * apart), di = vld1q_f32(im + 3 * apart);
    const float32x4_t sr = vaddq_f32(ar, cr), si = vaddq_f32(ai, ci), tr = vsubq_f32(ar, cr), ti = vsubq_f32(ai, ci);
    const float32x4_t ur = vaddq_f32(br, dr), ui = vaddq_f32(bi, di), vr = vsubq_f32(br, dr), vi = vsubq_f32(bi, di);
    o[0] = (Pair){ vaddq_f32(sr, ur), vaddq_f32(si, ui) };
    o[1] = (Pair){ vaddq_f32(tr, vi), vsubq_f32(ti, vr) };
    o[2] = (Pair){ vsubq_f32(sr, ur), vsubq_f32(si, ui) };
    o[3] = (Pair){ vsubq_f32(tr, vi), vaddq_f32(ti, vr) };
}
static inline float32x4_t backwards(float32x4_t v) { v = vrev64q_f32(v); return vcombine_f32(vget_high_f32(v), vget_low_f32(v)); }

static void transform(int large, float *x) {
    const Turns *const t = &turns[large != 0];
    const unsigned points = t->points, quarter = points / 4u;
    float room[4][POINTS] __attribute__((aligned(16)));
    float *re = room[0], *im = room[1], *re2 = room[2], *im2 = room[3];
    for (unsigned k = 0; k < points; k += 4) {
        const float32x4_t even = vld2q_f32(x + 2 * k).val[0], odd = backwards(vld2q_f32(x + 2 * (points - 4u - k)).val[1]);
        const Pair v = turned(even, odd, vld1q_f32(t->turn_re + k), vld1q_f32(t->turn_im + k));
        vst1q_f32(re + k, v.re); vst1q_f32(im + k, v.im);
    }
    for (unsigned p = 0; p < quarter; p += 4) {
        Pair o[4];
        cross(re + p, im + p, quarter, o);
        for (unsigned k = 0; k < 3u; ++k) o[k + 1] = turned(o[k + 1].re, o[k + 1].im, vld1q_f32(t->root[2 * k] + p), vld1q_f32(t->root[2 * k + 1] + p));
        vst4q_f32(re2 + 4 * p, ((float32x4x4_t){ { o[0].re, o[1].re, o[2].re, o[3].re } }));
        vst4q_f32(im2 + 4 * p, ((float32x4x4_t){ { o[0].im, o[1].im, o[2].im, o[3].im } }));
    }
    unsigned run = 4;
    for (; run * 4u <= points; run *= 4u) {
        float *s = re; re = re2; re2 = s;
        s = im; im = im2; im2 = s;
        for (unsigned p = 0; p * run < quarter; ++p) {
            const float *const a = re + p * run, *const b = im + p * run;
            float *const c = re2 + 4 * p * run, *const d = im2 + 4 * p * run;
            float32x4_t w[6];
            for (unsigned k = 0; k < 6u; ++k) w[k] = vdupq_n_f32(t->root[k][p * run]);
            for (unsigned q = 0; q < run; q += 4) {
                Pair o[4];
                cross(a + q, b + q, quarter, o);
                vst1q_f32(c + q, o[0].re); vst1q_f32(d + q, o[0].im);
                for (unsigned k = 1; k < 4u; ++k) {
                    if (p) o[k] = turned(o[k].re, o[k].im, w[2 * k - 2], w[2 * k - 1]);
                    vst1q_f32(c + k * run + q, o[k].re); vst1q_f32(d + k * run + q, o[k].im);
                }
            }
        }
    }
    const unsigned pairs = run < points ? points / 2u : 0; /* 512 is not a power of four */
    for (unsigned q = 0; q < pairs; q += 4) {
        const float32x4_t ar = vld1q_f32(re2 + q), ai = vld1q_f32(im2 + q), br = vld1q_f32(re2 + pairs + q), bi = vld1q_f32(im2 + pairs + q);
        vst1q_f32(re2 + q, vaddq_f32(ar, br)); vst1q_f32(im2 + q, vaddq_f32(ai, bi));
        vst1q_f32(re2 + pairs + q, vsubq_f32(ar, br)); vst1q_f32(im2 + pairs + q, vsubq_f32(ai, bi));
    }
    for (unsigned k = 0; k < points / 2u; k += 4) {
        const unsigned m = points - 4u - k;
        const Pair u = turned(vld1q_f32(re2 + k), vld1q_f32(im2 + k), vld1q_f32(t->turn_re + k), vld1q_f32(t->turn_im + k));
        const Pair v = turned(vld1q_f32(re2 + m), vld1q_f32(im2 + m), vld1q_f32(t->turn_re + m), vld1q_f32(t->turn_im + m));
        /* d[2k] = re u[k], d[2k + 1] = -im u[points - 1 - k] */
        vst2q_f32(x + points + 2 * k, ((float32x4x2_t){ { vnegq_f32(u.re), backwards(v.im) } }));
        vst2q_f32(x + points - 8u - 2 * k, ((float32x4x2_t){ { v.re, vnegq_f32(backwards(u.im)) } }));
    }
}

#define TRANSFORM_BYTES 0xdc8u
#define TRANSFORM_MARK 0xf0e0727du
static uint32_t mark(uintptr_t at, unsigned bytes) {
    uint32_t h = 2166136261u;
    for (unsigned i = 0; i < bytes; ++i) h = (h ^ ((const uint8_t *)at)[i]) * 16777619u;
    return h;
}
#ifdef DEBUG_SOLOADER
static int left_out(const char *file) { SceIoStat st; return sceIoGetstat(file, &st) >= 0; }
#else
#define left_out(file) 0
#endif
void mcsm_sound_fast_patch(so_module *m) {
    if (!m || process_native) return;
    const uintptr_t eq = m->text_base + 0xa1780u, turn = m->text_base + 0xe8168u;
    if (!so_text_range_valid(m, eq, 0x29a0u) || !so_text_range_valid(m, turn, TRANSFORM_BYTES)) return;
    int parts = 0;
    if (mark(eq, 0x1a4u) == 0xaec94801u && mark(m->text_base + 0xa3470u, 0x9a4u) == 0xcd17fadfu && !left_out("ux0:data/mcsm/tune/soundeq_0")) {
        /* push; sub sp: both can run anywhere. */
        const uintptr_t original = so_alloc_arena(m, 0, eq, 16);
        if (original && !(original & 3u)) {
            const uint32_t code[4] = { ((const uint32_t *)eq)[0], ((const uint32_t *)eq)[1], 0xe51ff004u, (uint32_t)(eq + 8u) };
            kuKernelCpuUnrestrictedMemcpy((void *)original, code, sizeof(code)); kuKernelFlushCaches((void *)original, sizeof(code));
            process_native = (int (*)(uint8_t *, const float *, float *, unsigned, unsigned))original;
            (void)hook_addr(eq, (uintptr_t)process);
            kuKernelFlushCaches((void *)eq, 8);
            parts |= 1;
        }
    }
    if (mark(turn, TRANSFORM_BYTES) == TRANSFORM_MARK && !left_out("ux0:data/mcsm/tune/soundturn_0")) {
        make_turns(&turns[0], 64); make_turns(&turns[1], 512);
        (void)hook_addr(turn, (uintptr_t)transform);
        kuKernelFlushCaches((void *)turn, 8);
        parts |= 2;
    }
    _log_print(LT_INFO, "SOUND: faster parts in use=%d (equalizer=1 transform=2)", parts);
}
