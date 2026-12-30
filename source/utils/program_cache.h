#ifndef MCSM_PROGRAM_CACHE_H
#define MCSM_PROGRAM_CACHE_H
#include <stdint.h>
#include "utils/utils.h"

#define MCSM_CACHE_DIR DATA_PATH "cache"
#define MCSM_PROGRAM_CACHE_PATH MCSM_CACHE_DIR "/programs.bin"
#define MCSM_LEGACY_CACHE_DIR MCSM_CACHE_DIR "/legacy"

/* prepare runs before the GL owner starts. Load/store are GL-owner-only. */
void mcsm_program_cache_prepare(void);
/* Initialize the user-replaceable programs.bin during automatic startup. */
void mcsm_program_cache_start(void);
/* Cache maintenance worker only: flush committed records off the GL thread. */
void mcsm_program_cache_flush(void);
void mcsm_program_cache_recovery_snapshot(unsigned values[2]);
void mcsm_program_cache_write_snapshot(unsigned values[7]);
void mcsm_program_cache_starter_snapshot(unsigned values[2]);
const char *mcsm_program_cache_directory(void);
int mcsm_program_cache_load(uint64_t key, uint32_t *format, void **data, uint32_t *size);
/* With the IO worker active, success means an owned copy was queued, not synced.
 * Loads prefer the latest queued copy; completed records publish on this owner.
 * A full/over-budget/OOM queue skips optional persistence without stalling GL. */
int mcsm_program_cache_store(uint64_t key, uint32_t format, const void *data, uint32_t size);
#endif
