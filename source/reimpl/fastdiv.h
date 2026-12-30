#ifndef MCSM_FASTDIV_H
#define MCSM_FASTDIV_H
#include <stdint.h>
/* The engine's __aeabi_uldivmod: fast for power-of-two divisors and for
 * numbers below 4 GB, libgcc for the rest. */
void mcsm_aeabi_uldivmod(void);
/* Compares the fast routine with libgcc; turns it off on any difference. */
void mcsm_fastdiv_init(void);
uint64_t mcsm_div_1000000(uint64_t n);
uint64_t mcsm_div_1000(uint64_t n);
#endif
