#pragma once
#include <stddef.h>
/* Small allocations of the game, served without a lock. See small_blocks.c. */
void mcsm_small_init(void);
void *mcsm_small_alloc(size_t size);            /* NULL: use the normal heap */
int mcsm_small_free(void *ptr);                 /* 0: not ours */
size_t mcsm_small_size(const void *ptr);        /* 0: not ours */
void mcsm_small_report(void);
