#ifndef MCSM_FUTEX_H
#define MCSM_FUTEX_H
#include <stdint.h>
#include <time.h>
/* Process-local Android FUTEX_WAIT/WAKE, including FUTEX_PRIVATE_FLAG. */
long mcsm_futex_wait(uint32_t *address, uint32_t expected,
                     const struct timespec *relative);
long mcsm_futex_wake(uint32_t *address, int count);
#endif
