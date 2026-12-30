/* Software skinning, two or four vertices at a time.
 *
 * The engine's loops (RenderObject_Mesh::DoSkinning<1-4>_N1_Neon) work on one
 * vertex in four-wide registers: a quarter of every operation goes into a w
 * that is always the same, every factor is copied into its own register first,
 * and each step waits for the one before. Here every register holds one
 * coordinate of several vertices. Each value goes through the same
 * multiplications and additions in the same order, so the result has the same
 * bits; only what runs side by side is different.
 *
 * Vertex in:  float x, y, z; signed bytes nx, ny, nz, nw; unsigned shorts, the weights
 * Vertex out: float x, y, z; signed bytes nx, ny, nz, nw */
#include "skin_fast.h"
#include <arm_neon.h>

#define INLINE static inline __attribute__((always_inline))
/* About how far ahead the source is fetched: main memory takes some 150 cycles. */
enum { AHEAD = 192 };

/* With zeros in the last column nw comes out as it went in, and x, y and z do
 * not depend on it. */
static int affine(const float *m) {
    const uint32_t *w = (const uint32_t *)m;
    return !((w[3] | w[7] | w[11]) << 1);
}

typedef struct { float32x2_t x, y, z, nx, ny, nz; uint32x2_t word; } Pair;
INLINE Pair load_pair(const char *a, const char *b) {
    Pair p;
    const float32x4_t va = vld1q_f32((const float *)a), vb = vld1q_f32((const float *)b);
    const float32x2x2_t xy = vtrn_f32(vget_low_f32(va), vget_low_f32(vb)), zn = vtrn_f32(vget_high_f32(va), vget_high_f32(vb));
    p.x = xy.val[0]; p.y = xy.val[1]; p.z = zn.val[0];
    p.word = vreinterpret_u32_f32(zn.val[1]);
    const int16x8_t n = vmovl_s8(vreinterpret_s8_u32(p.word));
    const int16x4x2_t t = vtrn_s16(vget_low_s16(n), vget_high_s16(n)); /* x x z z, y y w w */
    const float32x4_t xz = vcvtq_n_f32_s32(vmovl_s16(t.val[0]), 7);
    p.nx = vget_low_f32(xz); p.nz = vget_high_f32(xz);
    p.ny = vcvt_n_f32_s32(vget_low_s32(vmovl_s16(t.val[1])), 7);
    return p;
}
INLINE void store_pair(char *a, char *b, float32x2_t x, float32x2_t y, float32x2_t z, float32x2_t nx, float32x2_t ny, float32x2_t nz, uint32x2_t word) {
    const int16x4_t xz = vqmovn_s32(vcvtq_n_s32_f32(vcombine_f32(nx, nz), 7)); /* x x z z */
    const int16x4_t yy = vqmovn_s32(vcvtq_n_s32_f32(vcombine_f32(ny, ny), 7));
    const int16x4x2_t t = vtrn_s16(xz, yy);                                    /* x y z y of each */
    const uint32x2_t n = vreinterpret_u32_s8(vqmovn_s16(vcombine_s16(t.val[0], t.val[1])));
    const float32x2_t packed = vreinterpret_f32_u32(vbsl_u32(vdup_n_u32(0x00ffffffu), n, word));
    const float32x2x2_t xy = vtrn_f32(x, y), zn = vtrn_f32(z, packed);
    vst1q_f32((float *)a, vcombine_f32(xy.val[0], zn.val[0]));
    vst1q_f32((float *)b, vcombine_f32(xy.val[1], zn.val[1]));
}

/* One bone: the matrix stays in registers, four vertices share every step. */
__attribute__((noinline)) static void one_bone(char *out, const char *in, uint32_t is, uint32_t os, const float *m, uint32_t count) {
    const float32x2_t a = vld1_f32(m), b = vld1_f32(m + 4), c = vld1_f32(m + 8), d = vld1_f32(m + 12);
    const float32x2_t ab = vset_lane_f32(m[6], vld1_dup_f32(m + 2), 1), cd = vset_lane_f32(m[14], vld1_dup_f32(m + 10), 1);
    const uint8x16_t keep = vreinterpretq_u8_u32(vdupq_n_u32(0x00ffffffu));
    for (;;) {
        /* A short last group does its last vertex again, onto itself. */
        const uint32_t i1 = count > 1, i2 = count > 2 ? 2 : i1, i3 = count > 3 ? 3 : i2;
        const char *s1 = in + i1 * is, *s2 = in + i2 * is, *s3 = in + i3 * is;
        const float32x4_t v0 = vld1q_f32((const float *)in), v1 = vld1q_f32((const float *)s1),
                          v2 = vld1q_f32((const float *)s2), v3 = vld1q_f32((const float *)s3);
        __builtin_prefetch(in + AHEAD); __builtin_prefetch(in + AHEAD + 32);
        __builtin_prefetch(in + AHEAD + 64);
        const float32x4x2_t t0 = vtrnq_f32(v0, v1), t1 = vtrnq_f32(v2, v3);
        const float32x4_t x = vcombine_f32(vget_low_f32(t0.val[0]), vget_low_f32(t1.val[0])), y = vcombine_f32(vget_low_f32(t0.val[1]), vget_low_f32(t1.val[1])),
                          z = vcombine_f32(vget_high_f32(t0.val[0]), vget_high_f32(t1.val[0]));
        const uint32x4_t word = vreinterpretq_u32_f32(vcombine_f32(vget_high_f32(t0.val[1]), vget_high_f32(t1.val[1])));
        /* The bytes of each word, spread out as numbers over 128. */
        const int32x4_t w = vreinterpretq_s32_u32(word);
        const float32x4_t nx = vcvtq_n_f32_s32(vshrq_n_s32(vshlq_n_s32(w, 24), 24), 7), ny = vcvtq_n_f32_s32(vshrq_n_s32(vshlq_n_s32(w, 16), 24), 7),
                          nz = vcvtq_n_f32_s32(vshrq_n_s32(vshlq_n_s32(w, 8), 24), 7);
        float32x4_t px = vmulq_lane_f32(x, a, 0), py = vmulq_lane_f32(x, a, 1), pz = vmulq_lane_f32(x, ab, 0);
        float32x4_t qx = vmulq_lane_f32(nx, a, 0), qy = vmulq_lane_f32(nx, a, 1), qz = vmulq_lane_f32(nx, ab, 0);
        px = vmlaq_lane_f32(px, y, b, 0); py = vmlaq_lane_f32(py, y, b, 1); pz = vmlaq_lane_f32(pz, y, ab, 1);
        qx = vmlaq_lane_f32(qx, ny, b, 0); qy = vmlaq_lane_f32(qy, ny, b, 1); qz = vmlaq_lane_f32(qz, ny, ab, 1);
        px = vmlaq_lane_f32(px, z, c, 0); py = vmlaq_lane_f32(py, z, c, 1); pz = vmlaq_lane_f32(pz, z, cd, 0);
        qx = vmlaq_lane_f32(qx, nz, c, 0); qy = vmlaq_lane_f32(qy, nz, c, 1); qz = vmlaq_lane_f32(qz, nz, cd, 0);
        px = vaddq_f32(px, vdupq_lane_f32(d, 0)); py = vaddq_f32(py, vdupq_lane_f32(d, 1)); pz = vaddq_f32(pz, vdupq_lane_f32(cd, 1));
        /* Saturate to a byte, exactly like the two narrowing steps of the engine. */
        const int16x8_t nxy = vcombine_s16(vqmovn_s32(vcvtq_n_s32_f32(qx, 7)), vqmovn_s32(vcvtq_n_s32_f32(qy, 7)));
        const int16x4_t nzz = vqmovn_s32(vcvtq_n_s32_f32(qz, 7));
        const int8x8_t bxy = vqmovn_s16(nxy), bz = vqmovn_s16(vcombine_s16(nzz, nzz)); /* xxxx yyyy, zzzz */
        const int8x8x2_t xy8 = vzip_s8(bxy, vext_s8(bxy, bxy, 4));                  /* xyxyxyxy */
        const int8x8x2_t zz8 = vzip_s8(bz, bz);
        const int16x4x2_t all = vzip_s16(vreinterpret_s16_s8(xy8.val[0]), vreinterpret_s16_s8(zz8.val[0]));
        const uint8x16_t bytes = vreinterpretq_u8_s16(vcombine_s16(all.val[0], all.val[1]));
        const float32x4_t n = vreinterpretq_f32_u8(vbslq_u8(keep, bytes, vreinterpretq_u8_u32(word)));
        const float32x4x2_t o0 = vtrnq_f32(px, py), o1 = vtrnq_f32(pz, n);
        char *o_1 = out + i1 * os, *o_2 = out + i2 * os, *o_3 = out + i3 * os;
        vst1q_f32((float *)out, vcombine_f32(vget_low_f32(o0.val[0]), vget_low_f32(o1.val[0])));
        vst1q_f32((float *)o_1, vcombine_f32(vget_low_f32(o0.val[1]), vget_low_f32(o1.val[1])));
        vst1q_f32((float *)o_2, vcombine_f32(vget_high_f32(o0.val[0]), vget_high_f32(o1.val[0])));
        vst1q_f32((float *)o_3, vcombine_f32(vget_high_f32(o0.val[1]), vget_high_f32(o1.val[1])));
        if (count <= 4) return;
        count -= 4; in += 4 * is; out += 4 * os;
    }
}

/* Several bones: the matrices are blended for each vertex, two at a time. */
INLINE void many_bones(unsigned n, char *out, const char *in, uint32_t is, uint32_t os, const float *const *m, uint32_t count) {
    float32x2_t e[4][6];
    /* Row r of a bone: x and y together; the z values of rows 0/1 and 2/3 together. */
    for (unsigned k = 0; k < n; ++k) {
        for (unsigned r = 0; r < 4; ++r) e[k][r] = vld1_f32(m[k] + 4 * r);
        e[k][4] = vset_lane_f32(m[k][6], vld1_dup_f32(m[k] + 2), 1);
        e[k][5] = vset_lane_f32(m[k][14], vld1_dup_f32(m[k] + 10), 1);
    }
    for (;;) {
        const char *b = count > 1 ? in + is : in;
        char *ob = count > 1 ? out + os : out;
        const Pair v = load_pair(in, b);
        const uint32x4_t wa = vmovl_u16(vld1_u16((const uint16_t *)(in + 16))), wb = vmovl_u16(vld1_u16((const uint16_t *)(b + 16)));
        __builtin_prefetch(in + AHEAD); __builtin_prefetch(in + AHEAD + 32);
        const uint32x2x2_t w01 = vtrn_u32(vget_low_u32(wa), vget_low_u32(wb));
        float32x2_t w[4];
        w[0] = vcvt_n_f32_u32(w01.val[0], 16); w[1] = vcvt_n_f32_u32(w01.val[1], 16);
        if (n > 2) {
            const uint32x2x2_t w23 = vtrn_u32(vget_high_u32(wa), vget_high_u32(wb));
            w[2] = vcvt_n_f32_u32(w23.val[0], 16);
            if (n > 3) w[3] = vcvt_n_f32_u32(w23.val[1], 16);
        }
        float32x2_t r[4][3];
#define FIRST(R, C, D, L) r[R][C] = vmul_lane_f32(w[0], e[0][D], L)
#define MORE(K, R, C, D, L) r[R][C] = vmla_lane_f32(r[R][C], w[K], e[K][D], L)
        FIRST(0, 0, 0, 0); FIRST(0, 1, 0, 1); FIRST(1, 0, 1, 0); FIRST(1, 1, 1, 1); FIRST(0, 2, 4, 0); FIRST(1, 2, 4, 1);
        FIRST(2, 0, 2, 0); FIRST(2, 1, 2, 1); FIRST(3, 0, 3, 0); FIRST(3, 1, 3, 1); FIRST(2, 2, 5, 0); FIRST(3, 2, 5, 1);
#define BONE(K) MORE(K, 0, 0, 0, 0); MORE(K, 0, 1, 0, 1); MORE(K, 1, 0, 1, 0); MORE(K, 1, 1, 1, 1); MORE(K, 0, 2, 4, 0); MORE(K, 1, 2, 4, 1); \
                MORE(K, 2, 0, 2, 0); MORE(K, 2, 1, 2, 1); MORE(K, 3, 0, 3, 0); MORE(K, 3, 1, 3, 1); MORE(K, 2, 2, 5, 0); MORE(K, 3, 2, 5, 1)
        BONE(1);
        if (n > 2) { BONE(2); }
        if (n > 3) { BONE(3); }
        float32x2_t px = vmul_f32(v.x, r[0][0]), py = vmul_f32(v.x, r[0][1]), pz = vmul_f32(v.x, r[0][2]);
        float32x2_t qx = vmul_f32(v.nx, r[0][0]), qy = vmul_f32(v.nx, r[0][1]), qz = vmul_f32(v.nx, r[0][2]);
        px = vmla_f32(px, v.y, r[1][0]); py = vmla_f32(py, v.y, r[1][1]); pz = vmla_f32(pz, v.y, r[1][2]);
        qx = vmla_f32(qx, v.ny, r[1][0]); qy = vmla_f32(qy, v.ny, r[1][1]); qz = vmla_f32(qz, v.ny, r[1][2]);
        px = vmla_f32(px, v.z, r[2][0]); py = vmla_f32(py, v.z, r[2][1]); pz = vmla_f32(pz, v.z, r[2][2]);
        qx = vmla_f32(qx, v.nz, r[2][0]); qy = vmla_f32(qy, v.nz, r[2][1]); qz = vmla_f32(qz, v.nz, r[2][2]);
        px = vadd_f32(px, r[3][0]); py = vadd_f32(py, r[3][1]); pz = vadd_f32(pz, r[3][2]);
        store_pair(out, ob, px, py, pz, qx, qy, qz, v.word);
        if (count <= 2) return;
        count -= 2; in += 2 * is; out += 2 * os;
    }
}
__attribute__((noinline)) static void two_bones(char *o, const char *i, uint32_t is, uint32_t os, const float *const *m, uint32_t n) { many_bones(2, o, i, is, os, m, n); }
__attribute__((noinline)) static void three_bones(char *o, const char *i, uint32_t is, uint32_t os, const float *const *m, uint32_t n) { many_bones(3, o, i, is, os, m, n); }
__attribute__((noinline)) static void four_bones(char *o, const char *i, uint32_t is, uint32_t os, const float *const *m, uint32_t n) { many_bones(4, o, i, is, os, m, n); }

int mcsm_skin_run(unsigned used, char *out, const char *in, uint32_t is, uint32_t os, const float *bones, uint32_t count, const SkinRun *run) {
    const float *m[4];
    /* The engine's code traps on these addresses or handles them itself. */
    if (((uintptr_t)out & 7u) || (os & 7u) || ((uintptr_t)in & 3u) || (is & 3u)) return 0;
    for (unsigned k = 0; k < used; ++k) {
        m[k] = bones + run->bone[k] * 16u;
        if (!affine(m[k])) return 0;
    }
    if (!count) return 1;
    switch (used) {
        case 1: one_bone(out, in, is, os, m[0], count); return 1;
        case 2: two_bones(out, in, is, os, m, count); return 1;
        case 3: three_bones(out, in, is, os, m, count); return 1;
        case 4: four_bones(out, in, is, os, m, count); return 1;
    }
    return 0;
}
