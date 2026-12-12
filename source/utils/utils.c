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

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include <strings.h>
#include <pthread.h>
#include <dirent.h>
#include <errno.h>
#include <malloc.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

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

/* A newlib fd is not a SceUID. If the driver lacks per-file sync, flush
 * the configured mount. Never let a successful mount sync hide an earlier
 * writeback error, or report success after both barriers failed. */
static int sync_mount(const char *path) {
    char mount[16];
    const char *colon = strchr(path, ':');
    if (!colon || colon == path || (size_t)(colon - path) >= sizeof(mount) - 1) {
        errno = EINVAL;
        return -1;
    }
    const size_t n = (size_t)(colon - path) + 1;
    memcpy(mount, path, n);
    mount[n] = '\0';
    int rc = sceIoSync(mount, 0);
    if (rc < 0) {
        l_error("SAVEIO: sync of %s failed (0x%08X)", mount, (unsigned)rc);
        errno = EIO;
        return -1;
    }
    return 0;
}

int file_sync_save_fd(int fd) {
    int rc;
    do { errno = 0; rc = fsync(fd); } while (rc < 0 && errno == EINTR);
    if (rc == 0) return 0;
    const int err = errno;
    if (!err || err == ENOSYS || err == EINVAL || err == ENOTTY
#ifdef ENOTSUP
        || err == ENOTSUP
#endif
#ifdef EOPNOTSUPP
        || err == EOPNOTSUPP
#endif
       ) return sync_mount(DATA_PATH);
    errno = err ? err : EIO;
    return -1;
}

static pthread_mutex_t commit_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Called with the stage closed. Vita may refuse a rename over an existing
 * file. Move that file aside instead of unlinking it. An interruption in
 * the second rename leaves a complete .mcsm-prev for boot recovery. */
static int commit_staged_locked(const char *staged, const char *path) {
    if (!staged || !path) { errno = EINVAL; return -1; }
    if (!strcmp(staged, path)) return rename(staged, path);
    char prev[1056];
    if ((size_t)snprintf(prev, sizeof(prev), "%s.mcsm-prev", path) >= sizeof(prev)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int rc = -1;
    struct stat src, dst;
    if (stat(staged, &src) < 0) goto done;
    /* Not a staged file (e.g. a save-named directory): plain rename, as before. */
    if (!S_ISREG(src.st_mode)) { rc = rename(staged, path); goto done; }
    /* Use the boot repair floors even on a slot's very first publication. */
    const char *ext = strrchr(path, '.');
    off_t minimum = ext && !strcasecmp(ext, ".bundle") ? 40 : 1;
    if (src.st_size < minimum && ext &&
        (!strcasecmp(ext, ".bundle") || !strcasecmp(ext, ".estore") ||
         !strcasecmp(ext, ".epage") || !strcasecmp(ext, ".prop"))) {
        errno = EIO;
        goto done;
    }
    if (stat(path, &dst) < 0) {
        if (errno != ENOENT) goto done;
        rc = rename(staged, path);
        if (rc == 0 && file_size(path) != (long long)src.st_size) {
            /* No previous copy. Preserve the only file if moving it back
             * fails, but never claim that publication was verified. */
            if (rename(path, staged) != 0)
                l_error("SAVEIO: could not verify new file at %s", path);
            errno = EIO;
            rc = -1;
        }
        goto done;
    }
    if (!S_ISREG(dst.st_mode)) { errno = EISDIR; goto done; }
    /* A rollback left by an earlier failed cleanup or restore would block
     * every later commit to this name for the rest of the session. Retire
     * it under the boot pass's rule: while the live file is intact, or when
     * the rollback is itself short and so no better than the live file. Only
     * a complete rollback beside a short live file is kept for the boot pass. */
    if (file_exists(prev) &&
        ((dst.st_size < minimum && file_size(prev) >= (long long)minimum) ||
         remove(prev) != 0)) {
        errno = EBUSY;
        goto done;
    }
    if (rename(path, prev) != 0) goto done;
    rc = rename(staged, path);
    if (rc == 0 && file_size(path) != (long long)src.st_size) {
        /* Keep the previous copy if publication cannot be confirmed. If the
         * unverified file cannot be moved back, drop it: left at the live path
         * it would look intact to the boot pass, which then retires the good
         * .mcsm-prev. */
        if (rename(path, staged) != 0 && remove(path) != 0) {
            l_error("SAVEIO: size verification failed, rollback retained at %s", prev);
            errno = EIO;
            rc = -1;
            goto done;
        }
        errno = EIO;
        rc = -1;
    }
    if (rc != 0) {
        int err = errno;
        if (rename(prev, path) != 0)
            l_error("SAVEIO: restore failed, previous file retained at %s", prev);
        errno = err;
    } else if (remove(prev) != 0) {
        l_warn("SAVEIO: rollback copy remains at %s", prev);
    }
done:
    return rc;
}

int file_commit_staged(const char *staged, const char *path) {
    if (pthread_mutex_lock(&commit_mutex)) { errno = EBUSY; return -1; }
    int rc = commit_staged_locked(staged, path);
    int err = errno;
    pthread_mutex_unlock(&commit_mutex);
    errno = err;
    return rc;
}

/* Mirror and backup already serialize on copy_mutex. Reuse two fixed blocks
 * rather than allocating on every preference close or during a low-memory save. */
static pthread_mutex_t copy_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint8_t copy_in[8192], copy_out[8192];

/* With copy_mutex held, compare the actual names on disk. A descriptor opened
 * before a rename can still read the old version even if every byte matches. */
static bool verify_copy(const char *path, const char *source, const uint8_t *data, size_t size) {
    FILE *check = fopen(path, "rb");
    if (!check) return false;
    FILE *src = source ? fopen(source, "rb") : NULL;
    if (source && !src) { fclose(check); return false; }
    size_t pos = 0;
    while (pos < size) {
        size_t n = size - pos > sizeof(copy_in) ? sizeof(copy_in) : size - pos;
        if (src && fread(copy_in, 1, n, src) != n) break;
        if (fread(copy_out, 1, n, check) != n ||
            memcmp(copy_out, src ? copy_in : data + pos, n)) break;
        pos += n;
    }
    bool ok = pos == size && fgetc(check) == EOF && !ferror(check) &&
              (!src || (fgetc(src) == EOF && !ferror(src)));
    if (src && fclose(src)) ok = false;
    if (fclose(check)) ok = false;
    return ok;
}

static bool stage_copy(const char *path, const uint8_t *data, size_t size, const char *source) {
    char tmp[1056];
    if (!path || (!source && !data && size)) { errno = EINVAL; return false; }
    if ((size_t)snprintf(tmp, sizeof(tmp), "%s.mcsm-copy", path) >= sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return false;
    }
    if (source && !strcasecmp(tmp, source)) { errno = EINVAL; return false; }
    if (!file_mkpath(path, 0755) || pthread_mutex_lock(&copy_mutex)) return false;
    bool ok = false, created = false;
    FILE *src = NULL;
    if (source) {
        long long length = file_size(source);
        if (length < 0 || (uint64_t)length > SIZE_MAX) goto done;
        size = (size_t)length;
        src = fopen(source, "rb");
        if (!src) goto done;

        /* Frequent unchanged preference closes should cost two short reads,
         * no writeback, device flush or timestamp change. Compare the bytes
         * even when a choice changed within the same filesystem tick. */
        const char *ext = strrchr(path, '.');
        if (size && size <= sizeof(copy_in) && ext && !strcasecmp(ext, ".prop")) {
            bool complete = fread(copy_in, 1, size, src) == size &&
                            fgetc(src) == EOF && !ferror(src);
            if (fclose(src)) complete = false;
            src = NULL;
            if (!complete) goto done;
            data = copy_in;
            if (verify_copy(path, NULL, data, size)) { ok = true; goto done; }
        }
    }

    FILE *out = fopen(tmp, "wb");
    if (!out) goto done;
    created = true;
    size_t pos = 0;
    while (pos < size) {
        size_t n = size - pos > sizeof(copy_in) ? sizeof(copy_in) : size - pos;
        if (src && fread(copy_in, 1, n, src) != n) break;
        if (fwrite(src ? copy_in : data + pos, 1, n, out) != n) break;
        pos += n;
    }
    bool complete = pos == size && !ferror(out);
    if (src) {
        if (fgetc(src) != EOF || ferror(src)) complete = false;
        if (fclose(src)) complete = false;
        src = NULL;
    }
    if (complete) complete = fflush(out) == 0 && file_sync_save_fd(fileno(out)) == 0;
    if (fclose(out) != 0 || !complete) goto done;

    /* Exclude engine save renames between reopening the source and publishing
     * the verified copy. No lock is held on the rename path during the flush. */
    if (pthread_mutex_lock(&commit_mutex)) goto done;
    ok = verify_copy(tmp, source, data, size) && commit_staged_locked(tmp, path) == 0;
    pthread_mutex_unlock(&commit_mutex);
done:
    if (src) fclose(src);
    if (!ok) {
        if (created) remove(tmp);
        l_error("SAVEIO: copy or verification failed for %s", path);
    }
    pthread_mutex_unlock(&copy_mutex);
    return ok;
}

bool file_copy(const char *path, const char *destination) {
    if (!path || !destination) return false;
    return stage_copy(destination, NULL, 0, path);
}

bool file_save_atomic(const char *path, const uint8_t *buffer, size_t size) {
    return stage_copy(path, buffer, size, NULL);
}

bool file_exists(const char * path) {
    SceIoStat stat;
    return sceIoGetstat(path, &stat) >= 0;
}

long long file_size(const char * path) {
    SceIoStat stat;
    if (sceIoGetstat(path, &stat) < 0) {
        return -1;
    }
    return (long long)stat.st_size;
}

FILE * mcsm_open_setting(const char * basename, const char * mode) {
    char path[256];
    /* All user configuration has one canonical home. Do not fall back to the data
     * root: duplicate flat files create invisible precedence and make a builder-made
     * profile appear to ignore the user's edits. */
    snprintf(path, sizeof(path), DATA_PATH "settings/%s", basename);
    return fopen(path, mode);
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

bool file_load(const char * path, uint8_t ** buffer, size_t * size) {
    if (!buffer || !size) {
        l_error("file_load: Invalid argument(s).");
        return false;
    }

    *buffer = NULL;
    *size = 0;
    if (!path || !*path) return false;

#ifdef USE_SCELIBC_IO
    FILE * f = sceLibcBridge_fopen(path, "rb");
#else
    FILE * f = fopen(path, "rb");
#endif

    if (!f) {
        l_error("file_load: Could not open the specified "
                "source path \"%s\".", path);
        return false;
    }

#ifdef USE_SCELIBC_IO
    long length = sceLibcBridge_fseek(f, 0, SEEK_END) == 0 ? sceLibcBridge_ftell(f) : -1;
    int ready = length > 0 && sceLibcBridge_fseek(f, 0, SEEK_SET) == 0;
#else
    long length = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    int ready = length > 0 && fseek(f, 0, SEEK_SET) == 0;
#endif

    if (!ready) {
        l_error("file_load: empty file or seek failure: %s", path);
    #ifdef USE_SCELIBC_IO
        sceLibcBridge_fclose(f);
    #else
        fclose(f);
    #endif
        return false;
    }

    *size = (size_t)length;
    *buffer = malloc(*size);

    if (!*buffer) {
        /* The size argument was MISSING here: two conversions, one argument, so
         * %d printed `path` as an integer and %s then dereferenced whatever was in
         * the next vararg slot. That faults in the one situation this line exists
         * to describe -- malloc failure -- so the loader's OOM report was itself
         * liable to crash and destroy the evidence. `*size` is size_t, hence %u
         * with an explicit cast rather than %d. */
        l_error("file_load: Unable to allocate %u bytes of memory to load "
                "the specified source file \"%s\".", (unsigned)*size, path);
    #ifdef USE_SCELIBC_IO
        sceLibcBridge_fclose(f);
    #else
        fclose(f);
    #endif
        return false;
    }

#ifdef USE_SCELIBC_IO
    const size_t got = sceLibcBridge_fread(*buffer, 1, *size, f);
    sceLibcBridge_fclose(f);
#else
    const size_t got = fread(*buffer, 1, *size, f);
    fclose(f);
#endif

    /* A short read used to pass silently: the buffer stayed *size bytes long with an
     * uninitialised tail, and file_copy would then write that tail out as if it were
     * file content. Refuse the load instead -- a caller that gets `false` keeps the
     * destination it already had. */
    if (got != *size) {
        l_error("file_load: short read on \"%s\" (%u of %u bytes) — refusing to "
                "hand back a partially filled buffer", path, (unsigned)got, (unsigned)*size);
        free(*buffer);
        *buffer = NULL;
        *size = 0;
        return false;
    }

    return true;
}

bool file_mkpath(const char * path, mode_t mode) {
    if (!path || !*path) {
        l_error("file_mkpath: Invalid argument.");
        return false;
    }

    /* A save or shader dump usually targets an existing directory. Check
     * the immediate parent first instead of walking every prefix on the card. */
    const char *last = strrchr(path, '/');
    if (!last || last == path) return true;
    const size_t parent_len = (size_t)(last - path);
    char parent[256];
    if (parent_len < sizeof(parent)) {
        memcpy(parent, path, parent_len);
        parent[parent_len] = '\0';
        if (path_is_dir(parent)) return true;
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
        const int synced = sync_rc >= 0 || sync_mount(open_path) == 0;
        const int close_rc = sceIoClose(fd);
        if (!synced || close_rc < 0) return false;
        if (open_path != path) {
            l_info("file_save_sceio: wrote \"%s\" via alternate path for \"%s\".", open_path, path);
        }
        return true;
    }

    return false;
}

bool file_save(const char * path, const uint8_t * buffer, size_t size) {
    if (!path || !*path || (!buffer && size)) { errno = EINVAL; return false; }
    if (!file_mkpath(path, 0755)) {
        l_error("file_save: Could not create parent directories for \"%s\".", path);
        return false;
    }

#ifdef USE_SCELIBC_IO
    FILE * f = sceLibcBridge_fopen(path, "wb");
#else
    FILE * f = fopen(path, "wb");
#endif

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
    const int failed = sceLibcBridge_ferror(f) || sceLibcBridge_fflush(f) != 0;
    const int close_rc = sceLibcBridge_fclose(f);
#else
    const size_t put = want ? fwrite(buffer, 1, want, f) : 0;
    const int failed = ferror(f) || fflush(f) != 0 || file_sync_save_fd(fileno(f)) != 0;
    const int close_rc = fclose(f);
#endif

    if (failed || put != want || close_rc != 0) {
        l_error("file_save: short write on \"%s\" (%u of %u bytes, fclose=%d) — the "
                "file on the card is incomplete",
                path, (unsigned)put, (unsigned)want, close_rc);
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
