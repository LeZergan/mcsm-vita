#ifndef MCSM_GPU_MEMORY_H
#define MCSM_GPU_MEMORY_H
#include <stddef.h>

/* Query one mapped VRAM/RAM/PHYCONT pool. A valid empty pool returns zero.
 * Unknown statistics return false and SIZE_MAX, never invented headroom or
 * pressure. The caller must test validity before making a quality decision. */
int mcsm_gpu_memory_free(unsigned pool, size_t *free_bytes);

/* Video memory kept for the pictures the game draws into (GL thread only). */
enum { MCSM_TARGET_COLOR, MCSM_TARGET_DEPTH, MCSM_TARGET_STENCIL, MCSM_TARGET_KINDS };
void mcsm_targets_start(unsigned width, unsigned height);
void mcsm_target_begin(unsigned kind);
void mcsm_target_end(void);
int mcsm_target_spare(unsigned kind);
void mcsm_targets_frame(void);
void *mcsm_target_take(unsigned kind, size_t size);
#endif
