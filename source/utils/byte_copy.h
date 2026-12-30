#ifndef MCSM_BYTE_COPY_H
#define MCSM_BYTE_COPY_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Exact, bounded copies between disjoint CPU cache buffers. Callers retain
 * their existing ownership/range/alias checks; this is not GPU lifetime logic.
 * Explicit post-increment NEON loads/stores avoid the separate address
 * calculations generated for four independent vld1q/vst1q intrinsics.
 * Only caller-saved d16..d23 are clobbered (AAPCS softfp). No prefetch/overread. */
__attribute__((always_inline))
static inline void mcsm_copy_bytes(void *destination, const void *source, size_t bytes) {
#if defined(__ARM_NEON)
    unsigned char *dst=destination;
    const unsigned char *src=source;
    while (bytes>=64u) {
        __asm__ volatile(
            "vld1.8 {d16-d19}, [%[src]]!\n"
            "vld1.8 {d20-d23}, [%[src]]!\n"
            "vst1.8 {d16-d19}, [%[dst]]!\n"
            "vst1.8 {d20-d23}, [%[dst]]!\n"
            : [src] "+&r" (src), [dst] "+&r" (dst)
            : : "d16","d17","d18","d19","d20","d21","d22","d23","memory");
        bytes-=64u;
    }
    while (bytes>=16u) {
        __asm__ volatile(
            "vld1.8 {d16-d17}, [%[src]]!\n"
            "vst1.8 {d16-d17}, [%[dst]]!\n"
            : [src] "+&r" (src), [dst] "+&r" (dst)
            : : "d16","d17","memory");
        bytes-=16u;
    }
    if (bytes>=8u) {
        __asm__ volatile(
            "vld1.8 {d16}, [%[src]]!\n"
            "vst1.8 {d16}, [%[dst]]!\n"
            : [src] "+&r" (src), [dst] "+&r" (dst)
            : : "d16","memory");
        bytes-=8u;
    }
    if (bytes>=4u) {
        __asm__ volatile(
            "vld1.32 {d16[0]}, [%[src]]!\n"
            "vst1.32 {d16[0]}, [%[dst]]!\n"
            : [src] "+&r" (src), [dst] "+&r" (dst)
            : : "d16","memory");
        bytes-=4u;
    }
    while (bytes--) *dst++=*src++;
#else
    memcpy(destination,source,bytes);
#endif
}

#endif
