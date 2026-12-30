/*
 * Copyright (C) 2021      Rinnegatamante
 * Copyright (C) 2022-2024 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "utils/utils.h"
#include "utils/logger.h"
#include "utils/config.h"
#include "utils/boot_settings.h"
#include "utils/game_data.h"
#include "reimpl/io.h"

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include <dirent.h>
#include <errno.h>
#include <malloc.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <psp2/kernel/threadmgr.h>

#include <sha1/sha1.h>

#ifdef USE_SCELIBC_IO
#include <libc_bridge/libc_bridge.h>
#endif

uint64_t current_timestamp_ms() {
    struct timeval te;
    gettimeofday(&te, NULL);
    return (te.tv_sec * 1000LL + te.tv_usec / 1000);
}

static bool path_is_dir(const char *path) {
    if (!path || !*path) {
        return false;
    }

    SceIoStat stat;
    memset(&stat, 0, sizeof(stat));
    return sceIoGetstat(path, &stat) >= 0 && SCE_S_ISDIR(stat.st_mode);
}

static int make_dir_if_missing(const char *path, mode_t mode, int *mkdir_errno) {
    if (path_is_dir(path)) {
        return 0;
    }

    errno = 0;
    if (mkdir(path, mode) == 0 || path_is_dir(path)) {
        return 0;
    }

    if (mkdir_errno) {
        *mkdir_errno = errno;
    }

    int sce_rc = sceIoMkdir(path, (SceMode)mode);
    if (sce_rc >= 0 || path_is_dir(path)) {
        return 0;
    }

    return sce_rc;
}

/* Save copies use a complete read and a durable atomic replacement. */
bool file_copy(const char * path, const char * destination) {
    if (!file_exists(path)) {
        l_error("file_copy: Specified source path \"%s\" "
                "does not exist.", path);
        return false;
    }

    if (!file_mkpath(destination, 0755)) {
        l_error("file_copy: Could not create parent directories for the "
                "specified destination path \"%s\".", destination);
        return false;
    }

    uint8_t * buffer;
    size_t    size;

    if (!file_load(path, &buffer, &size)) {
        l_error("file_copy: Failed to read data from "
                "the source path \"%s\".", path);
        return false;
    }

    if (!file_save_atomic(destination, buffer, size)) {
        l_error("file_copy: Failed to write data to the specified "
                "destination path \"%s\".", destination);
        free(buffer);   /* the failure path leaked the whole source file */
        return false;
    }

    free(buffer);
    return true;
}

/* Commit-by-rename. The destination is never observed half-written: either the
 * previous contents are intact or the complete new contents are in place.
 *
 * The rename is attempted BEFORE any remove(), so the window in which the
 * destination does not exist at all is entered only on a filesystem that refuses to
 * rename over an existing name -- and even then the finished data is already sitting
 * in the sidecar, so the boot-time recovery pass can still find it. */
static bool file_save_atomic_body(const char * path, const uint8_t * buffer, size_t size) {
    if (!path || (!buffer && size > 0)) {
        l_error("file_save_atomic: Invalid argument(s).");
        return false;
    }

    char tmp[512];
    char old[512];
    if ((size_t)snprintf(tmp, sizeof(tmp), "%s.new", path) >= sizeof(tmp) ||
        (size_t)snprintf(old, sizeof(old), "%s.old", path) >= sizeof(old)) {
        /* A logged failure preserves the previous generation. Falling back to an
         * in-place truncating write would make an unusual long path the one path that
         * can destroy its destination on interruption. */
        l_error("file_save_atomic: \"%s\" is too long for transaction sidecars — "
                "refusing an unsafe in-place write", path);
        return false;
    }

    remove(tmp);
    if (!file_save(tmp, buffer, size)) {
        l_error("file_save_atomic: could not stage \"%s\".", tmp);
        remove(tmp);
        return false;
    }

    /* Verify the staged copy on the card rather than trusting the write calls: this
     * is the last point at which a short write can still be caught for free. */
    const long long staged = file_size(tmp);
    if (staged != (long long)size) {
        l_error("file_save_atomic: staged \"%s\" is %lld bytes, expected %u — "
                "discarding rather than committing a truncated file",
                tmp, staged, (unsigned)size);
        remove(tmp);
        return false;
    }

    if (rename(tmp, path) == 0) {
        return true;
    }

    /* Vita's rename refuses an existing destination. Never delete that destination
     * and then fall back to an in-place write: if the retry also fails, that destroys
     * the previous generation and the only complete staged generation in one path.
     *
     * Move the old live file aside first. At every interruption point at least one
     * complete generation remains recoverable:
     *   before live->old: live + new
     *   after  live->old: old  + new
     *   after  new->live: live + old
     * The boot save guard understands both sidecars. */
    if (!file_exists(path)) {
        l_warn("file_save_atomic: rename(%s -> %s) failed errno=%d with no live "
               "destination. Leaving the complete .new sidecar for boot recovery.",
               tmp, path, errno);
        return false;
    }

    /* A live file exists, so an older .old sidecar is stale by definition. */
    remove(old);
    if (rename(path, old) != 0) {
        l_warn("file_save_atomic: could not preserve live generation %s -> %s "
               "(errno=%d). Leaving live and .new untouched.", path, old, errno);
        return false;
    }

    if (rename(tmp, path) == 0) {
        remove(old);
        return true;
    }

    const int commit_errno = errno;
    /* Best-effort rollback. Even if this rename fails, .old and .new are both kept
     * for the boot recovery pass; never discard either complete generation here. */
    const int rollback_rc = file_exists(path) ? 0 : rename(old, path);
    l_warn("file_save_atomic: commit %s -> %s failed errno=%d; rollback=%d. "
           "Keeping every surviving sidecar for boot recovery.",
           tmp, path, commit_errno, rollback_rc);
    return false;
}

/* The sidecars are deterministic names. Serialize the entire transaction so
 * concurrent preference mirrors cannot remove or truncate another staged save.
 * This also covers different spellings of the same destination. These are rare
 * durable writes; contended callers sleep rather than spinning a CPU core. */
static atomic_flag atomic_save_busy = ATOMIC_FLAG_INIT;
void mcsm_save_transaction_lock(void) {
    while (atomic_flag_test_and_set_explicit(&atomic_save_busy, memory_order_acquire))
        sceKernelDelayThread(1000);
}
void mcsm_save_transaction_unlock(void) {
    atomic_flag_clear_explicit(&atomic_save_busy, memory_order_release);
}
bool file_save_atomic(const char *path, const uint8_t *buffer, size_t size) {
    mcsm_save_transaction_lock();
    const bool saved = file_save_atomic_body(path, buffer, size);
    mcsm_save_transaction_unlock();
    return saved;
}

bool file_exists(const char * path) {
    struct stat st;
    return mcsm_data_stat(path, &st) >= 0;
}

long long file_size(const char * path) {
    struct stat st;
    if (mcsm_data_stat(path, &st) < 0) {
        return -1;
    }
    return (long long)st.st_size;
}

/* Path of the file the last successful lookup used. Reported by the CONFIG log lines
 * so "which graphics.txt is the game actually reading" is answerable from a log. */
static __thread char g_setting_source[256] = "";

const char * mcsm_setting_source(void) { return g_setting_source; }

/* ★ THE ONE PLACE THAT KNOWS WHERE SETTINGS LIVE.
 *
 * The precedence rule -- settings/ first, data root second -- was written out by hand
 * in three separate functions (mcsm_open_setting, config.c mcsm_flag_raw, and
 * write_default_setting below), which is how the parsed settings and the raw flags came
 * to disagree for a player whose graphics.txt sat in the data root. Anything that needs
 * a settings file asks here.
 *
 * `slot` selects which candidate to build: 0 = the canonical settings/ location, 1 = the
 * data-root fallback. Returns 0 when `slot` is past the end, so callers can loop. */
int mcsm_setting_path(const char * basename, int slot, char * out, size_t out_sz) {
    if (slot == 0) {
        snprintf(out, out_sz, DATA_PATH "settings/%s", basename);
        return 1;
    }
    if (slot == 1) {
        snprintf(out, out_sz, DATA_PATH "%s", basename);
        return 1;
    }
    return 0;
}

FILE * mcsm_open_setting(const char * basename, const char * mode) {
    char path[256];

    for (int slot = 0; mcsm_setting_path(basename, slot, path, sizeof(path)); ++slot) {
        FILE * f = fopen(path, mode);
        if (f) {
            snprintf(g_setting_source, sizeof(g_setting_source), "%s", path);
            return f;
        }
    }

    g_setting_source[0] = '\0';
    return NULL;
}

/* First boot creates the editable files; later boots only write changed values. */
void mcsm_write_default_settings(void) {
    mcsm_boot_settings_prepare();
}

void mcsm_read_clock_cfg(McsmClockCfg * cfg) {
    if (!cfg) return;
    /* Pinned 444 by default (arm_min == arm_max -> governor idle -> steadiest
     * fps). The battery profile sets clock=adaptive, dropping the floor to 266 so
     * the governor can downclock light frames to save power. */
    cfg->gpu = 222;   /* no config knob exists for the GPU clock; see utils.h */
    /* OVERCLOCK SUPPORT (2026-07-25). This used to hard-code 444 (stock max), so a
     * console running a CPU-overclock plugin gained nothing: the game simply never
     * asked for more. That mattered because the workload is ~70% SIM-bound, where
     * ARM MHz is close to a linear multiplier -- it is the single biggest remaining
     * performance lever, and it was capped by us rather than by the hardware.
     * `clock = <MHz>` in graphics.txt is now honoured (clamped to a sane 111..600).
     * With no OC plugin the kernel just clamps the request back to 444, so asking
     * for more is harmless -- the CLOCK: log line reports what was actually granted
     * ("got=") so it is obvious whether the plugin took effect. */
    const int want = mcsm_cfg()->clock_mhz;
    const int arm  = (want >= 111 && want <= 600) ? want : 444;
    if (mcsm_cfg()->clock_adaptive) { cfg->arm_min = 266; cfg->arm_max = arm; }
    else                            { cfg->arm_min = arm; cfg->arm_max = arm; }
}

/* Publish a buffer only after a complete read. Opening directly also avoids
 * repeating metadata probes before every shader/cache/save read. */
bool file_load(const char *path, uint8_t **buffer, size_t *size) {
    if(!buffer || !size)return false;
    *buffer=NULL;*size=0;
    if(!path || !*path)return false;
#ifdef USE_SCELIBC_IO
    FILE *f=sceLibcBridge_fopen(path,"rb");
#else
    FILE *f=mcsm_data_fopen(path);
#endif
    if(!f){l_error("file_load: Could not open %s",path);return false;}
#ifdef USE_SCELIBC_IO
    int seek=sceLibcBridge_fseek(f,0,SEEK_END);
    long length=seek==0?sceLibcBridge_ftell(f):-1;
    if(length>0)seek=sceLibcBridge_fseek(f,0,SEEK_SET);
#else
    int seek=fseek(f,0,SEEK_END);
    long length=seek==0?ftell(f):-1;
    if(length>0)seek=fseek(f,0,SEEK_SET);
#endif
    uint8_t *data=length>0 && seek==0?malloc((size_t)length):NULL;
    size_t got=0;
#ifdef USE_SCELIBC_IO
    if(data)got=sceLibcBridge_fread(data,1,(size_t)length,f);
    int closed=sceLibcBridge_fclose(f);
#else
    if(data)got=fread(data,1,(size_t)length,f);
    int closed=fclose(f);
#endif
    if(!data || got!=(size_t)length || closed!=0) {
        l_error("file_load: Could not read %s completely (length=%ld, read=%u)",path,length,(unsigned)got);
        free(data);return false;
    }
    *buffer=data;*size=(size_t)length;return true;
}

bool file_mkpath(const char * path, mode_t mode) {
    if (!path || !*path) {
        l_error("file_mkpath: Invalid argument.");
        return false;
    }

    char * file_path = strdup(path);
    if (!file_path) {
        l_error("file_mkpath: Unable to duplicate path \"%s\".", path);
        return false;
    }

    for (char* p = strchr(file_path + 1, '/'); p; p = strchr(p + 1, '/')) {
        *p = '\0';
        int mkdir_errno = 0;
        int sce_rc = make_dir_if_missing(file_path, mode, &mkdir_errno);
        if (sce_rc < 0) {
            l_error("file_mkpath: Unable to create directory \"%s\" "
                    "(mkdir errno=%d/%s, sceIoMkdir=0x%08X).",
                    file_path, mkdir_errno, strerror(mkdir_errno), (unsigned)sce_rc);
            free(file_path);
            return false;
        }
        *p = '/';
    }

    free(file_path);
    return true;
}

static bool file_save_sceio(const char *path, const uint8_t *buffer, size_t size) {
    if (!path || (!buffer && size > 0)) {
        l_error("file_save_sceio: Invalid argument(s).");
        return false;
    }

    char alt_path[512];
    const char *paths[2] = { path, NULL };
    if ((strncmp(path, "ux0:/", 5) == 0 || strncmp(path, "ur0:/", 5) == 0) && strlen(path) < sizeof(alt_path)) {
        snprintf(alt_path, sizeof(alt_path), "%.4s%s", path, path + 5);
        paths[1] = alt_path;
    } else if ((strncmp(path, "ux0:", 4) == 0 || strncmp(path, "ur0:", 4) == 0) &&
               path[4] != '/' &&
               strlen(path) + 1 < sizeof(alt_path)) {
        snprintf(alt_path, sizeof(alt_path), "%.4s/%s", path, path + 4);
        paths[1] = alt_path;
    }

    for (int path_index = 0; path_index < 2 && paths[path_index]; ++path_index) {
        const char *open_path = paths[path_index];
        if (!file_mkpath(open_path, 0755)) {
            l_error("file_save_sceio: Could not create parent directories for \"%s\".", open_path);
            continue;
        }

        SceUID fd = sceIoOpen(open_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0644);
        if (fd < 0) {
            l_error("file_save_sceio: Could not open \"%s\" (0x%08X).", open_path, (unsigned)fd);
            continue;
        }

        size_t written = 0;
        while (written < size) {
            int chunk = sceIoWrite(fd, buffer + written, size - written);
            if (chunk < 0) {
                l_error("file_save_sceio: Write failed for \"%s\" at %u/%u (0x%08X).",
                        open_path,
                        (unsigned)written,
                        (unsigned)size,
                        (unsigned)chunk);
                sceIoClose(fd);
                return false;
            }
            if (chunk == 0) {
                l_error("file_save_sceio: Short write for \"%s\" at %u/%u.",
                        open_path,
                        (unsigned)written,
                        (unsigned)size);
                sceIoClose(fd);
                return false;
            }
            written += (size_t)chunk;
        }

        const int sync_rc = sceIoSyncByFd(fd, 0);
        const int close_rc = sceIoClose(fd);
        if (sync_rc < 0 || close_rc < 0) {
            l_error("file_save_sceio: durability failed for \"%s\" "
                    "(sync=0x%08X close=0x%08X).",
                    open_path, (unsigned)sync_rc, (unsigned)close_rc);
            return false;
        }
        if (open_path != path) {
            l_info("file_save_sceio: wrote \"%s\" via alternate path for \"%s\".", open_path, path);
        }
        return true;
    }

    return false;
}

bool file_save(const char * path, const uint8_t * buffer, size_t size) {
    if (!file_mkpath(path, 0755)) {
        l_error("file_save: Could not create parent directories for \"%s\".", path);
        return false;
    }

#ifdef USE_SCELIBC_IO
    FILE * f = sceLibcBridge_fopen(path, "wb");
#else
    FILE * f = fopen(path, "wb");
#endif
    /* Out of files: the game files kept open for speed make room, as they do when
     * the engine itself opens one. */
    static const unsigned keep_open[] = { 8u, 0u };
    for (unsigned i = 0; i < 2u && !f && (errno == EMFILE || errno == ENFILE); ++i) {
        asset_vfd_trim_cached_fds(keep_open[i]);
#ifdef USE_SCELIBC_IO
        f = sceLibcBridge_fopen(path, "wb");
#else
        f = fopen(path, "wb");
#endif
    }

    if (!f) {
        if (file_save_sceio(path, buffer, size)) {
            l_info("file_save: wrote \"%s\" via sceIo fallback.", path);
            return true;
        }
        l_error("file_save: Could not open the specified target path \"%s\".", path);
        return false;
    }

    /* fwrite(buffer, size, 1, f) counts ITEMS, so a partial write of a single big
     * item returns 0 and the old code discarded that. Write byte-wise so a short
     * write is a number we can compare, and check fclose too -- the buffered tail is
     * flushed there, so a card that fills up fails at fclose and nowhere else. */
    const size_t want = size;
#ifdef USE_SCELIBC_IO
    const size_t put = want ? sceLibcBridge_fwrite(buffer, 1, want, f) : 0;
    const int flush_rc = sceLibcBridge_fflush(f);
    const int stream_fd = sceLibcBridge_fileno(f);
    const int sync_rc = (flush_rc == 0 && stream_fd >= 0) ? fsync(stream_fd) : -1;
    const int close_rc = sceLibcBridge_fclose(f);
#else
    const size_t put = want ? fwrite(buffer, 1, want, f) : 0;
    /* Durability barrier before the handle goes away: this port is force-quit
     * routinely, and an unflushed memory-card write does not survive that. */
    const int flush_rc = fflush(f);
    const int stream_fd = fileno(f);
    const int sync_rc = (flush_rc == 0 && stream_fd >= 0) ? fsync(stream_fd) : -1;
    const int close_rc = fclose(f);
#endif

    if (put != want || flush_rc != 0 || sync_rc != 0 || close_rc != 0) {
        l_error("file_save: incomplete/durable-write failure on \"%s\" (%u of %u "
                "bytes, fflush=%d fsync=%d fclose=%d) — the "
                "file on the card is incomplete",
                path, (unsigned)put, (unsigned)want, flush_rc, sync_rc, close_rc);
        return false;
    }

    return true;
}

bool is_dir(const char * path) {
    if (path_is_dir(path)) {
        return true;
    }

    DIR* d = opendir(path);

    if (d != NULL) {
        closedir(d);
        return true;
    }

    return false;
}

SceUID _vshKernelSearchModuleByName(const char *, int *);

bool module_loaded(const char * name) {
    int search_unk[2];
    return _vshKernelSearchModuleByName(name, search_unk) >= 0;
}

int ret0(void) {
    return 0;
}

bool str_starts_with(const char * str, const char * prefix) {
    char cp;
    char cs;

    if (!*prefix)
        return true;

    while ((cp = *prefix++) && (cs = *str++)) {
        if (cp != cs)
            return false;
    }

    if (!cs)
        return false;

    return true;
}

char * str_sha1sum(const char * str, size_t size) {
    if (size == 0) {
        size = strlen(str);
    }

    uint8_t sha1[20];
    SHA1_CTX ctx;
    sha1_init(&ctx);
    sha1_update(&ctx, (uint8_t *)str, size);
    sha1_final(&ctx, (uint8_t *)sha1);

    static const char hex[] = "0123456789ABCDEF";
    char *hash = malloc(41);
    if (!hash) return NULL;
    for (int i = 0; i < 20; ++i) {
        hash[2 * i] = hex[sha1[i] >> 4];
        hash[2 * i + 1] = hex[sha1[i] & 15];
    }
    hash[40] = '\0';
    return hash;
}
