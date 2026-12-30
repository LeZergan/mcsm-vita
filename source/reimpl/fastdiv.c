/* 64-bit division for the engine.
 *
 * The Vita's CPU has no divide instruction, so the engine's 64-bit divisions
 * go to libgcc, which works one bit at a time. DataStream_Container::Read and
 * AsyncRead divide a file offset by the chunk size three times on every read,
 * and a scene load makes thousands of those reads on the game thread. Nearly
 * every one has a divisor that is a power of two, or both numbers below 4 GB.
 * Those two cases are answered here in a few instructions; everything else
 * still goes to libgcc.
 *
 * A self test compares both routines at start. If any answer differs, the
 * fast routine passes every call straight to libgcc. */
#include <stdint.h>
#include "fastdiv.h"
#include "../utils/logger.h"

extern void __aeabi_uldivmod(void);
volatile uint32_t mcsm_fastdiv_on;

__attribute__((naked)) void mcsm_aeabi_uldivmod(void) {
    __asm__ volatile(
        ".syntax unified\n"
        "ldr   ip, =mcsm_fastdiv_on\n"
        "ldr   ip, [ip]\n"
        "cmp   ip, #0\n"
        "beq   9f\n"
        "cmp   r3, #0\n"          /* divisor of 4 GB or more */
        "bne   9f\n"
        "subs  ip, r2, #1\n"      /* divisor - 1; no borrow unless it is 0 */
        "bcc   9f\n"              /* divisor 0: libgcc's division by zero */
        "tst   r2, ip\n"
        "bne   5f\n"
        /* Power of two: shift and mask. k = 31 - clz(divisor). */
        "clz   r3, r2\n"
        "rsb   r3, r3, #31\n"
        "and   r2, r0, ip\n"      /* remainder, low word */
        "lsr   r0, r0, r3\n"
        "rsb   ip, r3, #32\n"     /* 32 when k is 0: a register shift by 32 gives 0 */
        "lsl   ip, r1, ip\n"
        "orr   r0, r0, ip\n"
        "lsr   r1, r1, r3\n"
        "movs  r3, #0\n"
        "bx    lr\n"
        "5:\n"
        "cmp   r1, #0\n"          /* numerator of 4 GB or more */
        "bne   9f\n"
        "push  {r4, lr}\n"
        "mov   r1, r2\n"
        "bl    __aeabi_uidivmod\n" /* r0 quotient, r1 remainder */
        "mov   r2, r1\n"
        "movs  r1, #0\n"
        "movs  r3, #0\n"
        "pop   {r4, pc}\n"
        "9:\n"
        "b.w   __aeabi_uldivmod\n"
        ".ltorg\n");
}

/* Both routines take the numerator in r0:r1 and the divisor in r2:r3 and give
 * back the quotient in r0:r1 and the remainder in r2:r3. */
static void call(void (*fn)(void), uint64_t n, uint64_t d, uint64_t *q, uint64_t *r) {
    register uint32_t r0 __asm__("r0") = (uint32_t)n, r1 __asm__("r1") = (uint32_t)(n >> 32);
    register uint32_t r2 __asm__("r2") = (uint32_t)d, r3 __asm__("r3") = (uint32_t)(d >> 32);
    __asm__ volatile("blx %4" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3) : "r"(fn) : "ip", "lr", "cc", "memory");
    *q = (uint64_t)r1 << 32 | r0;
    *r = (uint64_t)r3 << 32 | r2;
}

void mcsm_fastdiv_init(void) {
    uint32_t seed = 0x9e3779b9u;
    unsigned bad = 0, tried = 0;
    mcsm_fastdiv_on = 1;
    for (unsigned i = 0; i < 4096 && !bad; ++i) {
        seed = seed * 1664525u + 1013904223u; const uint32_t a = seed;
        seed = seed * 1664525u + 1013904223u; const uint32_t b = seed;
        seed = seed * 1664525u + 1013904223u; const uint32_t c = seed;
        uint64_t n, d;
        switch (i & 7u) {
        case 0: n = a; d = 1u << (b & 31u); break;                          /* power of two */
        case 1: n = (uint64_t)a << 32 | b; d = 1u << (c & 31u); break;       /* large, power of two */
        case 2: n = a; d = b >> (c & 31u); if (!d) d = 1; break;             /* both small */
        case 3: n = (uint64_t)a << 32 | b; d = c >> (a & 31u); if (!d) d = 3; break; /* libgcc */
        case 4: n = (uint64_t)a << 32 | b; d = (uint64_t)c << 32 | a; break; /* libgcc */
        case 5: n = a & 0xffffu; d = (b & 0xffffu) + 1u; break;
        case 6: n = i; d = 1; break;
        default: n = 0xffffffffu - (a & 15u); d = 0x80000000u >> (b & 31u); break;
        }
        uint64_t q1, r1, q2, r2;
        call(mcsm_aeabi_uldivmod, n, d, &q1, &r1);
        call(__aeabi_uldivmod, n, d, &q2, &r2);
        if (q1 != q2 || r1 != r2 || q2 != n / d) ++bad;
        ++tried;
    }
    mcsm_fastdiv_on = bad ? 0 : 1;
    if (bad) l_warn("FASTDIV: self test failed after %u cases; using libgcc for every division", tried);
    else l_info("FASTDIV: self test passed (%u cases); fast 64-bit division on", tried);
}

/* Exact quotients by constants for the clock functions, without dividing:
 * q = high64(n * M) >> s, checked against real division in the offline test. */
static inline uint64_t high64(uint64_t a, uint64_t b) {
    const uint64_t al = (uint32_t)a, ah = a >> 32, bl = (uint32_t)b, bh = b >> 32;
    const uint64_t ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
    const uint64_t mid = (ll >> 32) + (uint32_t)lh + (uint32_t)hl;
    return hh + (lh >> 32) + (hl >> 32) + (mid >> 32);
}
uint64_t mcsm_div_1000000(uint64_t n) { return high64(n >> 6, 0x8637BD05AF6C69B6ull) >> 13; }
uint64_t mcsm_div_1000(uint64_t n) { return high64(n >> 3, 0x83126E978D4FDF3Cull) >> 6; }
