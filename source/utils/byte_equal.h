#ifndef MCSM_BYTE_EQUAL_H
#define MCSM_BYTE_EQUAL_H

#include <arm_neon.h>
#include <stddef.h>
#include <stdint.h>

/* Equality only: the linked libc memcmp compares four bytes per iteration.
 * Check the first vector separately so animated data can reject immediately;
 * unchanged spans then use 64-byte batches. Unaligned loads are intentional.
 * Every load stays inside the caller's span, including short and odd tails. */
static inline unsigned mcsm_vector_any(uint8x16_t value) {
    const uint32x4_t words = vreinterpretq_u32_u8(value);
    const uint32x2_t pair = vorr_u32(vget_low_u32(words), vget_high_u32(words));
    return vget_lane_u32(pair, 0) | vget_lane_u32(pair, 1);
}

static inline int mcsm_bytes_equal(const void *left, const void *right, size_t bytes) {
    const uint8_t *a = (const uint8_t *)left;
    const uint8_t *b = (const uint8_t *)right;
    if (a == b) return 1;
    if (bytes >= 16u) {
        if (mcsm_vector_any(veorq_u8(vld1q_u8(a), vld1q_u8(b)))) return 0;
        a += 16u; b += 16u; bytes -= 16u;
    }
    while (bytes >= 64u) {
        uint8x16_t diff = veorq_u8(vld1q_u8(a), vld1q_u8(b));
        diff = vorrq_u8(diff, veorq_u8(vld1q_u8(a + 16u), vld1q_u8(b + 16u)));
        diff = vorrq_u8(diff, veorq_u8(vld1q_u8(a + 32u), vld1q_u8(b + 32u)));
        diff = vorrq_u8(diff, veorq_u8(vld1q_u8(a + 48u), vld1q_u8(b + 48u)));
        if (mcsm_vector_any(diff)) return 0;
        a += 64u; b += 64u; bytes -= 64u;
    }
    while (bytes >= 16u) {
        if (mcsm_vector_any(veorq_u8(vld1q_u8(a), vld1q_u8(b)))) return 0;
        a += 16u; b += 16u; bytes -= 16u;
    }
    while (bytes--) if (*a++ != *b++) return 0;
    return 1;
}

#endif
