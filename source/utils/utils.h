/*
 * Copyright (C) 2021      Rinnegatamante
 * Copyright (C) 2022-2024 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

/**
 * @file  utils.h
 * @brief Common helper utilities.
 */

#ifndef SOLOADER_UTILS_H
#define SOLOADER_UTILS_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/types.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/**
 * Get Unix timestamp in milliseconds.
 *
 * @return Number of milliseconds that have elapsed since January 1, 1970.
 */
uint64_t current_timestamp_ms();

/**
 * Create a copy of a file.
 *
 * If the file specified by `destination` already exists, it will be
 * overwritten. If a parent directory or directories of the file specified by
 * `destination` do not exist, they will be created automatically.
 *
 * @warning The function will fail if the size of the source file specified by
 *          `path` exceeds the amount of free memory available.
 *
 * @param[in] path        Full path of the source file.
 * @param[in] destination Full path of the destination file.
 *
 * @return `true` on success, `false` otherwise.
 */
bool file_copy(const char * path, const char * destination);

/* Serialize deterministic .new/.old transactions across native save commits and
 * loader mirrors. Release before invoking a mirror that starts another save. */
void mcsm_save_transaction_lock(void);
void mcsm_save_transaction_unlock(void);

/**
 * Check whether a file exists.
 *
 * @param path Full path of the file to look for.
 *
 * @return `true` if file exists, `false` otherwise.
 */
bool file_exists(const char * path);

/**
 * Size of a file in bytes.
 *
 * Distinguishes "missing" from "present but empty", which file_exists() cannot:
 * a zero-byte placeholder passes an existence check while carrying no data, and
 * that difference decides whether a seeded file is usable.
 *
 * @param path Full path of the file to measure.
 *
 * @return byte count, or -1 if the file does not exist.
 */
long long file_size(const char * path);

/**
 * Open a user tunable, preferring ux0:data/mcsm/settings/ and falling back to the
 * data root ux0:data/mcsm/.
 *
 * ★ THE FALLBACK IS NOT OPTIONAL. It was removed once on the reasoning that "two
 * locations create invisible precedence", and the result was the exact opposite of
 * what that was meant to prevent: a player who dropped graphics.txt in
 * ux0:data/mcsm/ -- the folder every other instruction in this project calls "the
 * data folder", and where all the pre-consolidation tunables used to live -- got a
 * file that was never opened, no warning, and a game that ignored every setting.
 * Precedence is settings/ first, root second, and mcsm_setting_source() reports
 * which one actually answered so it can be read out of the log.
 *
 * @param basename Bare file name (graphics.txt / game.txt).
 * @param mode     fopen mode (these tunables are read-only in practice).
 *
 * @return open FILE*, or NULL when neither location has the file.
 */
FILE * mcsm_open_setting(const char * basename, const char * mode);

/**
 * Build the `slot`-th candidate path for a settings file, in search order:
 * 0 = ux0:data/mcsm/settings/<basename>, 1 = ux0:data/mcsm/<basename>.
 *
 * This is the ONLY definition of where settings live. Callers that cannot use
 * mcsm_open_setting() (config.c mcsm_flag_raw uses sceIoOpen so it can run before the
 * logger exists) loop over it rather than rebuilding the paths, because the two
 * hand-written copies of this rule had already drifted apart once.
 *
 * @return 1 if `slot` names a candidate and `out` was filled, 0 once past the last one.
 */
int mcsm_setting_path(const char * basename, int slot, char * out, size_t out_sz);

/**
 * Full path of the file mcsm_open_setting() most recently opened, or "" if the last
 * lookup found nothing. Purely for logging.
 *
 * ☠ Valid only until the next mcsm_open_setting() call — copy it if you need it later.
 */
const char * mcsm_setting_source(void);

/**
 * Create ux0:data/mcsm/settings/{graphics.txt,game.txt} with documented, commented
 * defaults when neither settings/ nor the data root already has them.
 *
 * A player cannot edit a settings file that does not exist, and an install produced
 * by anything other than the data-builder has none -- which reads from the outside as
 * "the txt settings do nothing", indistinguishable from a parser that ignores them.
 * Writing them once, at boot, means the knobs are always discoverable. Existing files
 * are NEVER touched.
 */
void mcsm_write_default_settings(void);

/*
 * Clock + governor bounds, DERIVED FROM graphics.txt. Not a file of its own.
 *
 * ☠ THIS BLOCK USED TO DOCUMENT A `clock.txt` WITH off/min/max/gpu TOKENS AND CALL
 * ITSELF "the ONE doc read by BOTH the boot clock and the governor". No such file is
 * ever opened: mcsm_read_clock_cfg() reads mcsm_cfg() (graphics.txt) and nothing in
 * the tree parses clock.txt -- a grep finds only comments. A user who created it to
 * pin their clock or raise the GPU got no effect and no warning. Corrected rather
 * than implemented, because graphics.txt is already the consolidated settings file
 * and a second one would recreate the split this project deliberately removed.
 *
 * The real knobs, both in graphics.txt:
 *   clock = adaptive|battery  -> governor ON, floor 266, ceiling clock_mhz
 *   clock = <MHz>             -> governor OFF, ARM pinned to that value (111..600;
 *                                above 444 needs a CPU overclock plugin, otherwise
 *                                the kernel clamps and the CLOCK log line shows it)
 */
typedef struct {
    int arm_min;        /* governor floor, MHz   (== arm_max when pinned) */
    int arm_max;        /* governor ceiling AND boot ARM clock, MHz */
    int gpu;            /* GPU clock, MHz. Always 222 -- there is no config knob for
                         * it; kept so callers have one place to change if one lands */
} McsmClockCfg;

void mcsm_read_clock_cfg(McsmClockCfg * cfg);

/**
 * Load file contents into memory.
 *
 * @param[in]  path   Full path of the source file.
 * @param[out] buffer Output buffer address, allocated by the function. Must be
 *                    freed by the caller if the function returns `true`.
 * @param[out] size   Output buffer size.
 *
 * @return `true` on success, `false` otherwise.
 */
bool file_load(const char * path, uint8_t ** buffer, size_t * size);

/**
 * Create directories leading to file.
 *
 * @param[in] path Full path of the target file.
 * @param[in] mode Permissions to set for new directories (if any).
 *
 * @return `true` on success, `false` otherwise.
 */
bool file_mkpath(const char * path, mode_t mode);

/**
 * Save buffer contents into a file.
 *
 * @param[in] path   Full path of the target file.
 * @param[in] buffer Buffer containing data to save.
 * @param[in] size   Size of the buffer (in bytes).
 *
 * @return `true` on success, `false` otherwise.
 */
bool file_save(const char * path, const uint8_t * buffer, size_t size);

/**
 * Save buffer contents into a file, committing by rename.
 *
 * Unlike file_save(), an interrupted call cannot leave the destination truncated:
 * the data is staged in a `<path>.new` sidecar, its size verified on the card, and
 * only then renamed into place. Use this for anything the player would notice
 * losing -- save bundles, event logs, property sets.
 *
 * @param[in] path   Full path of the target file.
 * @param[in] buffer Buffer containing data to save.
 * @param[in] size   Size of the buffer (in bytes).
 *
 * @return `true` on success, `false` otherwise. On `false` the previous contents of
 *         `path` are left untouched wherever the filesystem allowed it.
 */
bool file_save_atomic(const char * path, const uint8_t * buffer, size_t size);

/**
 * Check whether specified path is a directory.
 *
 * @param[in] path Target path.
 *
 * @return `true` if path is a directory, `false` otherwise.
 */
bool is_dir(const char * path);

/**
 * Check whether system module is loaded.
 *
 * @param[in] name Name of the system module to look for.
 *
 * @return `true` if the module is loaded, `false` otherwise.
 */
bool module_loaded(const char * name);

/**
 * Do nothing, return 0. Useful for stubbing.
 * @return 0
 */
int ret0(void);

/**
 * Check whether a string starts with a substring.
 *
 * @param[in] str    Target string.
 * @param[in] prefix Substring to look for.
 *
 * @return `true` if the string starts with the substring, `false` otherwise.
 */
bool str_starts_with(const char * str, const char * prefix);

/**
 * Get SHA1 hash of a string or byte array.
 *
 * @param[in] str  Source string or byte array.
 * @param[in] size Length of the source string or byte array. If `0` is
 *                 specified, `str` is treated as a null-terminated string.
 *
 * @return 40-char long null-terminated string containing SHA1 hash. Can be
 *         NULL in case of an error. Must be freed by the caller.
 */
char * str_sha1sum(const char * str, size_t size);

#ifdef __cplusplus
};
#endif

#endif // SOLOADER_UTILS_H
