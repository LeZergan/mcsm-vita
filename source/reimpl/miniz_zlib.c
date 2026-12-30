#include "reimpl/miniz_zlib.h"

#if MINIZ_USE_UNALIGNED_LOADS_AND_STORES && MINIZ_LITTLE_ENDIAN && defined(MINIZ_UNALIGNED_USE_MEMCPY)
/* miniz_common.h is #pragma once and already included above, so these
 * replacements are what the miniz sources below see. See miniz_zlib.h. */
#include <string.h>
static inline mz_uint32 mcsm_mz_read_le16(const void *p) { mz_uint16 v; memcpy(&v, p, sizeof(v)); return v; }
static inline mz_uint32 mcsm_mz_read_le32(const void *p) { mz_uint32 v; memcpy(&v, p, sizeof(v)); return v; }
#undef MZ_READ_LE16
#undef MZ_READ_LE32
#define MZ_READ_LE16(p) mcsm_mz_read_le16(p)
#define MZ_READ_LE32(p) mcsm_mz_read_le32(p)
#endif

#if defined(__ARM_NEON)
#include <arm_neon.h>

static inline mz_uint32 mcsm_sum4(uint32x4_t v) {
    uint32x2_t pair = vadd_u32(vget_low_u32(v), vget_high_u32(v));
    return vget_lane_u32(vpadd_u32(pair, pair), 0);
}

/* Both the public zlib entry and tinfl's streaming checksum use this path.
 * For a 32-byte group each byte contributes once to A and (32 - index)
 * times to B. Each preceding group contributes another 32 times its sum.
 * Accumulate the columns independently and apply the weights just once per
 * chunk. 173 groups fit the Adler 5552-byte bound, even for an all-FF chunk
 * and a 16-bit incoming A. Each u16 column holds at most 173 * 255. */
static mz_uint32 mcsm_adler32(mz_uint32 adler, const mz_uint8 *p, size_t len) {
    static const mz_uint16 weights[32] = {
        32,31,30,29,28,27,26,25, 24,23,22,21,20,19,18,17,
        16,15,14,13,12,11,10,9, 8,7,6,5,4,3,2,1
    };
    mz_uint32 a = adler & 0xffffu, b = adler >> 16;
    while (len >= 32) {
        const size_t count = MZ_MIN(len / 32, 173u);
        uint16x8_t c0 = vdupq_n_u16(0), c1 = c0, c2 = c0, c3 = c0;
        uint32x4_t sum = vdupq_n_u32(0), previous = sum;
        for (size_t j = 0; j < count; ++j, p += 32) {
            uint8x16_t x = vld1q_u8(p), y = vld1q_u8(p + 16);
            previous = vaddq_u32(previous, sum);
            c0 = vaddw_u8(c0, vget_low_u8(x));
            c1 = vaddw_u8(c1, vget_high_u8(x));
            c2 = vaddw_u8(c2, vget_low_u8(y));
            c3 = vaddw_u8(c3, vget_high_u8(y));
            sum = vpadalq_u16(sum, vaddq_u16(vpaddlq_u8(x), vpaddlq_u8(y)));
        }
        uint32x4_t weighted = vshlq_n_u32(previous, 5);
        weighted = vmlal_u16(weighted, vget_low_u16(c0), vld1_u16(weights));
        weighted = vmlal_u16(weighted, vget_high_u16(c0), vld1_u16(weights + 4));
        weighted = vmlal_u16(weighted, vget_low_u16(c1), vld1_u16(weights + 8));
        weighted = vmlal_u16(weighted, vget_high_u16(c1), vld1_u16(weights + 12));
        weighted = vmlal_u16(weighted, vget_low_u16(c2), vld1_u16(weights + 16));
        weighted = vmlal_u16(weighted, vget_high_u16(c2), vld1_u16(weights + 20));
        weighted = vmlal_u16(weighted, vget_low_u16(c3), vld1_u16(weights + 24));
        weighted = vmlal_u16(weighted, vget_high_u16(c3), vld1_u16(weights + 28));
        b = (b + (mz_uint32)(count * 32) * a + mcsm_sum4(weighted)) % 65521u;
        a = (a + mcsm_sum4(sum)) % 65521u;
        len -= count * 32;
    }
    if (len) {
        do {
            a += *p++;
            b += a;
        } while (--len);
        a %= 65521u;
        b %= 65521u;
    }
    return (b << 16) | a;
}
#define MCSM_ADLER32 mcsm_adler32
#endif

#include "../../third_party/miniz/miniz_tdef.c"
#include "../../third_party/miniz/miniz_tinfl.c"
#include "../../third_party/miniz/miniz.c"
