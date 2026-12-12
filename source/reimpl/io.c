/*
 * Copyright (C) 2021      Andy Nguyen
 * Copyright (C) 2022      Rinnegatamante
 * Copyright (C) 2022-2024 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "reimpl/io.h"

#include <string.h>
#include <sys/stat.h>
#include <sys/unistd.h>
#include <stdlib.h>
#include <dirent.h>
#include <stdarg.h>
#include <errno.h>
#include <stdint.h>
#include <limits.h>
#include <stdatomic.h>
#include <utime.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>

#ifdef USE_SCELIBC_IO
#include <libc_bridge/libc_bridge.h>
#endif

#include "utils/logger.h"
#include "utils/utils.h"

// --- OBB file I/O diagnostics ---------------------------------------------
// The engine opens the .obb archive and reads script/resource entries from it
// via read()/lseek(). Track those fds and log the reads so we can see whether
// the OBB entry reads succeed, fail, or return short (the "Couldn't read file"
// boot failure). Throttled to avoid log spam.
#ifdef DEBUG_SOLOADER
/* Store fd+1 so zero-initialized slots are empty. */
static atomic_uint g_obb_fds[8];
static void obb_track_fd(const char *path, int fd) {
    if (fd < 0 || !path || !strstr(path, ".obb")) return;
    for (unsigned i = 0; i < sizeof(g_obb_fds) / sizeof(g_obb_fds[0]); ++i) {
        unsigned empty = 0;
        if (atomic_compare_exchange_strong(&g_obb_fds[i], &empty, (unsigned)fd + 1u)) break;
    }
}
static void obb_forget_fd(int fd) {
    if (fd < 0) return;
    for (unsigned i = 0; i < sizeof(g_obb_fds) / sizeof(g_obb_fds[0]); ++i) {
        unsigned key = (unsigned)fd + 1u;
        if (atomic_load_explicit(&g_obb_fds[i], memory_order_relaxed) == key)
            atomic_compare_exchange_strong(&g_obb_fds[i], &key, 0u);
    }
}
int obb_is_fd(int fd) {
    if (fd < 0) return 0;
    for (unsigned i = 0; i < sizeof(g_obb_fds) / sizeof(g_obb_fds[0]); ++i)
        if (atomic_load_explicit(&g_obb_fds[i], memory_order_relaxed) == (unsigned)fd + 1u) return 1;
    return 0;
}
#else
int obb_is_fd(int fd) { (void)fd; return 0; }
#endif

typedef struct SaveDataFd {
    int fd;
    int wrote;
    int error; /* A later successful close must not hide a failed write. */
    int pref;
} SaveDataFd;

/* Only writable save descriptors need durability tracking. Paths are
 * classified once on open, never retained or copied on close. */
#define SAVEDATA_FD_MAX 256

static SaveDataFd g_savedata_fds[SAVEDATA_FD_MAX];
static int g_savedata_fd_count = 0;
static atomic_flag g_savedata_lock = ATOMIC_FLAG_INIT;
static int g_savedata_overflow_warned = 0;

static void savedata_lock(void) {
    while (atomic_flag_test_and_set_explicit(&g_savedata_lock, memory_order_acquire)) {
        /* The critical sections are a handful of comparisons; never spin a core. */
        sceKernelDelayThread(50);
    }
}

static void savedata_unlock(void) {
    atomic_flag_clear_explicit(&g_savedata_lock, memory_order_release);
}

static int path_has_extension(const char *path, const char *ext) {
    const size_t plen = strlen(path);
    const size_t elen = strlen(ext);
    return plen >= elen && strcmp(path + plen - elen, ext) == 0;
}

static int path_is_savedata_bundle(const char *path) {
    if (!path) {
        return 0;
    }
    return strstr(path, "save.bundle") ||
           strstr(path, "slot.bundle") ||
           strstr(path, "saveSlot") ||
           strstr(path, "saveslot") ||
           strstr(path, "autosave") ||
           strstr(path, "user.prop") ||
           strstr(path, "prefs.prop") ||
           /* Also trace the property sets that carry player selections (chosen
            * Jesse model, choice records). Without these in the filter their
            * writes were invisible in the log, which is why "SavePrefs ran but
            * nothing was written" took a full session to spot. */
           strstr(path, "choice.prop") ||
           strstr(path, "choicestats.prop") ||
           /* By EXTENSION, not by slot name. These are the event log -- the record
            * of what the player actually chose -- and matching them on the substring
            * "saveslot" only worked because of how slots happen to be named today. */
           strstr(path, ".estore.") || strstr(path, ".epage.") ||
           strstr(path, ".bundle.") || path_has_extension(path, ".estore") ||
           path_has_extension(path, ".epage") ||
           path_has_extension(path, ".bundle");
}

/* Keep the identity of the three mirrored preferences, not a path
 * buffer for each descriptor. The engine can close them after SavePrefs. */
static const char *const pref_paths[][2] = {
    { DATA_PATH "prefs.prop", DATA_PATH "Temp/prefs.prop" },
    { DATA_PATH "user.prop", DATA_PATH "Temp/user.prop" },
    { DATA_PATH "game_prefs.prop", DATA_PATH "Temp/game_prefs.prop" }
};

static int pref_id(const char *path) {
    for (unsigned i = 0; i < sizeof(pref_paths) / sizeof(pref_paths[0]); ++i)
        for (unsigned j = 0; j < 2; ++j)
            if (!strcmp(path, pref_paths[i][j])) return 1 + (int)(i * 2 + j);
    return 0;
}

static int mirror_closed_pref(int id) {
    if (!id) return 0;
    const char *const *pair = pref_paths[(id - 1) / 2];
    int side = (id - 1) & 1;
    if (file_size(pair[side]) <= 0 || !file_copy(pair[side], pair[!side])) {
        l_error("SAVEIO: could not verify preference mirror for %s", pair[side]);
        errno = EIO;
        return -1;
    }
    return 0;
}

/* Callers below hold the lock. */
static int savedata_find_fd_locked(int fd) {
    for (int i = 0; i < g_savedata_fd_count; ++i) {
        if (g_savedata_fds[i].fd == fd) {
            return i;
        }
    }
    return -1;
}

static void savedata_track_fd(const char *path, int fd, int flags, int dirty) {
    if (fd < 0 || !(flags & (O_WRONLY | O_RDWR | O_TRUNC)) || !path_is_savedata_bundle(path)) {
        return;
    }

    const int pref = pref_id(path);
    savedata_lock();
    const int existing = savedata_find_fd_locked(fd);
    if (existing >= 0) {
        g_savedata_fds[existing] = (SaveDataFd){fd, dirty, 0, pref};
        savedata_unlock();
        l_info("SAVEIO open existing fd=%d flags=0x%X path=%s", fd, flags, path);
        return;
    }

    int overflowed = 0;
    if (g_savedata_fd_count < SAVEDATA_FD_MAX) {
        SaveDataFd *slot = &g_savedata_fds[g_savedata_fd_count++];
        *slot = (SaveDataFd){fd, dirty, 0, pref};
    } else if (!g_savedata_overflow_warned) {
        g_savedata_overflow_warned = 1;
        overflowed = 1;
    }
    savedata_unlock();

    if (overflowed) {
        /* Never let this be silent again: from here on some save writes close
         * without a durability barrier, and that is exactly the shape of "my
         * choices survive a few reboots and then vanish". */
        l_warn("SAVEIO: save-fd table FULL at %d entries — '%s' will close WITHOUT "
               "an fsync. Save writes from here on may not survive a force-quit.",
               SAVEDATA_FD_MAX, path);
    }
    l_info("SAVEIO open fd=%d flags=0x%X path=%s", fd, flags, path);
}

static int savedata_note_write_fd(int fd, int changed, int err) {
    savedata_lock();
    int idx = savedata_find_fd_locked(fd);
    if (idx >= 0 && changed) g_savedata_fds[idx].wrote = 1;
    if (idx >= 0 && err && !g_savedata_fds[idx].error) g_savedata_fds[idx].error = err;
    savedata_unlock();
    return idx >= 0;
}

/* Consume the record before the OS can reuse the descriptor. */
static SaveDataFd savedata_take_fd(int fd) {
    savedata_lock();
    int idx = savedata_find_fd_locked(fd);
    SaveDataFd result = {0};
    if (idx >= 0) {
        result = g_savedata_fds[idx];
        g_savedata_fds[idx] = g_savedata_fds[--g_savedata_fd_count];
    }
    savedata_unlock();
    return result;
}

static int sync_save(int fd) {
    int rc = file_sync_save_fd(fd);
    if (rc < 0) {
        int err = errno;
        l_error("SAVEIO fsync failed fd=%d errno=%d", fd, err);
        errno = err;
    }
    return rc;
}

/* is_opensl_library_path() and stat_virtual_opensl_library() lived here to make
 * access()/stat() claim libOpenSLES.so existed. Both call sites went away with the
 * OpenSL removal on 2026-07-29 and the functions were left behind as dead code;
 * -Wall found them once warnings were finally switched on. */

static int write_text_file_if_missing(const char *path, const char *content) {
    FILE *fp = fopen(path, "rb");
    if (fp) {
        fclose(fp);
        return 1;
    }

    fp = fopen(path, "wb");
    if (!fp) {
        l_warn("Android virtual file create failed: %s", path ? path : "(null)");
        return 0;
    }
    fputs(content, fp);
    fclose(fp);
    l_info("Android virtual file created: %s", path);
    return 1;
}

static int write_auxv_file_if_missing(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (fp) {
        fclose(fp);
        return 1;
    }

    fp = fopen(path, "wb");
    if (!fp) {
        l_warn("Android virtual auxv create failed: %s", path ? path : "(null)");
        return 0;
    }

    /* 32-bit Linux auxv pairs. FMOD probes this for ARM HWCAP/NEON. */
    const uint32_t auxv[] = {
        16U, (1U << 6) | (1U << 12), /* AT_HWCAP: VFP | NEON */
        0U, 0U,                      /* AT_NULL */
    };
    fwrite(auxv, sizeof(auxv[0]), sizeof(auxv) / sizeof(auxv[0]), fp);
    fclose(fp);
    l_info("Android virtual file created: %s", path);
    return 1;
}

static const char *ensure_android_virtual_file(const char *path) {

    if (!path) {
        return NULL;
    }
    if (strcmp(path, "/proc/cpuinfo") == 0) {
        const char *local_path = DATA_PATH "cpuinfo";
        write_text_file_if_missing(local_path,
            "Processor\t: ARMv7 Processor rev 4 (v7l)\n"
            "processor\t: 0\n"
            "BogoMIPS\t: 1000.00\n"
            "Features\t: swp half thumb fastmult vfp edsp neon vfpv3 tls\n"
            "CPU implementer\t: 0x41\n"
            "CPU architecture: 7\n"
            "CPU variant\t: 0x0\n"
            "CPU part\t: 0xc09\n"
            "CPU revision\t: 4\n"
            "Hardware\t: PlayStation Vita\n");
        return local_path;
    }
    if (strcmp(path, "/proc/meminfo") == 0) {
        const char *local_path = DATA_PATH "meminfo";
        write_text_file_if_missing(local_path,
            "MemTotal:         512000 kB\n"
            "MemFree:          256000 kB\n"
            "MemAvailable:     256000 kB\n");
        return local_path;
    }
    if (strcmp(path, "/sys/devices/system/cpu/present") == 0) {
        const char *local_path = DATA_PATH "cpu_present";
        write_text_file_if_missing(local_path, "0-3\n");
        return local_path;
    }
    if (strcmp(path, "/sys/devices/system/cpu/possible") == 0) {
        const char *local_path = DATA_PATH "cpu_possible";
        write_text_file_if_missing(local_path, "0-3\n");
        return local_path;
    }
    if (strcmp(path, "/sys/devices/system/cpu/online") == 0) {
        const char *local_path = DATA_PATH "cpu_online";
        write_text_file_if_missing(local_path, "0-3\n");
        return local_path;
    }
    if (strcmp(path, "/proc/self/auxv") == 0) {
        const char *local_path = DATA_PATH "auxv";
        write_auxv_file_if_missing(local_path);
        return local_path;
    }
    if (strcmp(path, "/usr/local/ssl/openssl.cnf") == 0 ||
        strcmp(path, "/etc/ssl/openssl.cnf") == 0) {
        const char *local_path = DATA_PATH "openssl.cnf";
        write_text_file_if_missing(local_path, "");
        return local_path;
    }
    return NULL;
}

// Includes the following inline utilities:
// int oflags_musl_to_newlib(int flags);
// dirent64_bionic * dirent_newlib_to_bionic(struct dirent* dirent_newlib);
// void stat_newlib_to_bionic(struct stat * src, stat64_bionic * dst);
#include "reimpl/bits/_struct_converters.c"

#define ASSET_VFD_BASE 0x40000000
#define ASSET_VFD_MAX 512
/* Cached raw ttarch fds kept open for pread reuse. RAISED 16->32->96 (2026-07-17):
 * the hardware log shows a PEAK of ~151 concurrently-open virtual archives, so a
 * 32-slot cache left ~119 archives on the slow open()+lseek()+read()+close() path
 * (4 SD syscalls per read). 96 keeps almost the whole steady-state working set on
 * the fast pread path. Combined with the slow-path fd PROMOTION below (a trimmed
 * archive re-caches its fd on the next read instead of paying open/close forever),
 * this removes essentially all redundant open/close churn during loads. The
 * RETRY_TARGET path still trims to 8 if the OS ever refuses a new fd (EMFILE), so
 * raising this is safe — worst case it degrades to the old behavior. */
#define ASSET_VFD_RAW_CACHE_SOFT_MAX 48u   /* LOWERED 96->48 (2026-07-22): 96 cached fds + the
                                            * game's own + concurrent reads overran the OS fd
                                            * limit once Chapter 2+ archives were added (EMFILE ->
                                            * infinite loading). 48 leaves headroom for all
                                            * chapters; the EMFILE trim+retry in the read paths is
                                            * the safety net. Slightly more re-open churn on CH1. */
#define ASSET_VFD_RAW_CACHE_RETRY_TARGET 8u

enum {
    ASSET_VFD_FREE = 0,
    ASSET_VFD_OPEN = 1,
    ASSET_VFD_CLOSING = 2,
};

typedef struct AssetVfd {
    int used;       /* ASSET_VFD_* state; CLOSING rejects new operations. */
    /* 512 (was PATH_MAX=4096) x ASSET_VFD_MAX slots. Real asset paths
     * (ux0:data/mcsm/Android/obb/<pkg>/NNN.ttarch2:<res>) are ~150 chars; 512 keeps a
     * 3x margin. All writes here use sizeof(path), so shrinking cannot overflow —
     * this reclaims ~1.8MB of BSS that was reserved for paths that never occur. */
    char path[512];
    off_t pos;
    off_t length;
    int raw_fd;   /* cached real fd: opened once, reused via pread (HUGE: avoids
                   * an open()+close() per read, which was the 20-min-load killer) */
    unsigned int busy;       /* in-flight open/read/pread operations */
    unsigned int generation; /* protects completions from slot reuse (ABA) */
    unsigned int last_used;
} AssetVfd;

static AssetVfd g_asset_vfds[ASSET_VFD_MAX];
/* Publish one process-wide kernel mutex on first use. A failed mutex allocation
 * permanently selects the yielding fallback, so lock/unlock can never switch
 * mechanisms halfway through a critical section. */
#define ASSET_VFD_MUTEX_UNINITIALIZED (-1)
#define ASSET_VFD_MUTEX_FALLBACK      (-2)
static atomic_int g_asset_vfd_mutex = ATOMIC_VAR_INIT(ASSET_VFD_MUTEX_UNINITIALIZED);
static atomic_flag g_asset_vfd_fallback_lock = ATOMIC_FLAG_INIT;
static unsigned int g_asset_vfd_live_raw = 0;
static unsigned int g_asset_vfd_clock = 0;
#ifdef DEBUG_SOLOADER
static unsigned int g_asset_vfd_open_count = 0;
static unsigned int g_asset_vfd_trim_log_count = 0;
#endif

static int asset_vfd_get_mutex(void) {
    int mutex = atomic_load_explicit(&g_asset_vfd_mutex, memory_order_acquire);
    if (mutex != ASSET_VFD_MUTEX_UNINITIALIZED) {
        return mutex;
    }

    const SceUID created = sceKernelCreateMutex("mcsm_asset_vfd", 0, 0, NULL);
    const int published = created >= 0 ? created : ASSET_VFD_MUTEX_FALLBACK;
    int expected = ASSET_VFD_MUTEX_UNINITIALIZED;
    if (!atomic_compare_exchange_strong_explicit(&g_asset_vfd_mutex,
                                                  &expected,
                                                  published,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire)) {
        if (created >= 0) {
            sceKernelDeleteMutex(created);
        }
        return expected;
    }
    return published;
}

static void asset_vfd_lock(void) {
    const int mutex = asset_vfd_get_mutex();
    if (mutex >= 0) {
        /* A valid mutex should not fail. Yield and retry instead of proceeding
         * unlocked if the scheduler temporarily interrupts the call. */
        while (sceKernelLockMutex(mutex, 1, NULL) < 0) {
            sceKernelDelayThread(100);
        }
        return;
    }

    while (atomic_flag_test_and_set_explicit(&g_asset_vfd_fallback_lock,
                                              memory_order_acquire)) {
        /* Never burn an entire Vita core waiting for a short metadata section. */
        sceKernelDelayThread(100);
    }
}

static void asset_vfd_unlock(void) {
    const int mutex = atomic_load_explicit(&g_asset_vfd_mutex, memory_order_acquire);
    if (mutex >= 0) {
        sceKernelUnlockMutex(mutex, 1);
        return;
    }
    atomic_flag_clear_explicit(&g_asset_vfd_fallback_lock, memory_order_release);
}

/* Called with the table lock held after the final user of a closing slot leaves.
 * The raw fd is returned for close() outside the critical section. Generation is
 * intentionally retained and incremented on the next allocation. */
static int asset_vfd_finalize_close_locked(int slot) {
    AssetVfd *vfd = &g_asset_vfds[slot];
    if (vfd->used != ASSET_VFD_CLOSING || vfd->busy != 0) {
        return -1;
    }

    const int raw_fd = vfd->raw_fd;
    if (raw_fd >= 0 && g_asset_vfd_live_raw > 0) {
        g_asset_vfd_live_raw -= 1;
    }
    vfd->used = ASSET_VFD_FREE;
    vfd->path[0] = '\0';
    vfd->pos = 0;
    vfd->length = 0;
    vfd->raw_fd = -1;
    vfd->busy = 0;
    vfd->last_used = 0;
    return raw_fd;
}

static int asset_vfd_release_locked(int slot, unsigned int generation) {
    AssetVfd *vfd = &g_asset_vfds[slot];
    if (vfd->generation != generation || vfd->busy == 0) {
        return -1;
    }
    vfd->busy -= 1;
    return asset_vfd_finalize_close_locked(slot);
}

/* ★ 2026-08-06 — PROGRESSIVE fd-exhaustion recovery.
 *
 * Running out of real file descriptors is THE documented cause of "a chapter
 * loads forever and nothing appears": an asset open fails, the engine gets a
 * short/failed read for a resource it needs, and its loader never completes.
 *
 * Both open sites previously did ONE trim to 8 and ONE retry. That is enough for
 * a mild squeeze, but not for a burst -- and a burst is exactly what a chapter
 * transition is, with several .ttarch2 archives being probed at once while the
 * engine still holds its own descriptors. If that single retry also failed the
 * open returned -1 and the load hung.
 *
 * Now: trim progressively harder and retry after each step, ending at 0 (close
 * EVERY cached fd that no read is using). Dropping the cache entirely is cheap
 * and safe -- each entry is lazily reopened by asset_vfd_cold_pread on its next
 * read -- so failing an open while reclaimable descriptors are still parked in
 * the cache is never the right outcome. ENFILE (system-wide limit) is handled
 * alongside EMFILE (per-process); only EMFILE was checked before. */
static int asset_vfd_open_real(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd >= 0 || (errno != EMFILE && errno != ENFILE)) {
        return fd;
    }

    static const unsigned int targets[] = { 16u, 8u, 4u, 0u };
    for (unsigned int i = 0; i < sizeof(targets) / sizeof(targets[0]); ++i) {
        asset_vfd_trim_cached_fds(targets[i]);
        fd = open(path, O_RDONLY);
        if (fd >= 0) {
            l_warn("[ASSETVFD] fd exhaustion recovered after trimming to %u cached fds "
                   "(path=%s)", targets[i], path);
            return fd;
        }
        if (errno != EMFILE && errno != ENFILE) {
            return -1;
        }
    }
    l_error("[ASSETVFD] OUT OF FILE DESCRIPTORS even with the whole cache dropped "
            "(errno=%d path=%s) — a load will stall here", errno, path);
    return -1;
}

static int asset_vfd_slot(int fd) {
    if (fd < ASSET_VFD_BASE) {
        return -1;
    }
    int slot = fd - ASSET_VFD_BASE;
    if (slot < 0 || slot >= ASSET_VFD_MAX) {
        return -1;
    }
    return slot;
}

void asset_vfd_trim_cached_fds(unsigned int target_open) {
    for (;;) {
        int close_fd = -1;
#ifdef DEBUG_SOLOADER
        char close_path[sizeof(g_asset_vfds[0].path)];
        close_path[0] = '\0';
#endif

        asset_vfd_lock();
        if (g_asset_vfd_live_raw <= target_open) {
            asset_vfd_unlock();
            return;
        }

        int best = -1;
        unsigned int best_use = UINT_MAX;
        for (int i = 0; i < ASSET_VFD_MAX; ++i) {
            if (g_asset_vfds[i].used != ASSET_VFD_OPEN ||
                g_asset_vfds[i].raw_fd < 0 ||
                g_asset_vfds[i].busy != 0) {
                continue;
            }
            if (g_asset_vfds[i].last_used < best_use) {
                best = i;
                best_use = g_asset_vfds[i].last_used;
            }
        }

        if (best < 0) {
            asset_vfd_unlock();
            return;
        }

        close_fd = g_asset_vfds[best].raw_fd;
#ifdef DEBUG_SOLOADER
        sceClibSnprintf(close_path, sizeof(close_path), "%s", g_asset_vfds[best].path);
#endif
        g_asset_vfds[best].raw_fd = -1;
        if (g_asset_vfd_live_raw > 0) {
            g_asset_vfd_live_raw -= 1;
        }
        asset_vfd_unlock();

        if (close_fd >= 0) {
            close(close_fd);
#ifdef DEBUG_SOLOADER
            if (g_asset_vfd_trim_log_count++ < 24u) {
                l_info("[ASSETVFD] trim cached raw fd=%d target=%u path=%s",
                       close_fd, target_open, close_path);
            }
#endif
        }
    }
}

static int asset_vfd_snapshot(int fd, char *path, size_t path_size, off_t *pos, off_t *length) {
    int slot = asset_vfd_slot(fd);
    if (slot < 0) {
        errno = EBADF;
        return -1;
    }

    asset_vfd_lock();
    if (g_asset_vfds[slot].used != ASSET_VFD_OPEN) {
        asset_vfd_unlock();
        errno = EBADF;
        return -1;
    }

    if (path && path_size > 0) {
        sceClibSnprintf(path, path_size, "%s", g_asset_vfds[slot].path);
    }
    if (pos) {
        *pos = g_asset_vfds[slot].pos;
    }
    if (length) {
        *length = g_asset_vfds[slot].length;
    }
    asset_vfd_unlock();
    return slot;
}

int asset_vfd_open(const char *path, off_t length) {
    if (!path || !*path) {
        errno = EINVAL;
        return -1;
    }
    size_t path_len = strlen(path);
    if (path_len >= sizeof(g_asset_vfds[0].path)) {
        errno = ENAMETOOLONG;
        return -1;
    }


    asset_vfd_lock();
    int slot = -1;
    for (int i = 0; i < ASSET_VFD_MAX; ++i) {
        if (g_asset_vfds[i].used == ASSET_VFD_FREE) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        /* Report the table's composition, not just "full". OPEN slots are live
         * handles the engine still owns; a large CLOSING count means handles were
         * closed while reads were in flight and the last reader never released
         * them, which is a leak rather than genuine demand -- and the two need
         * completely different fixes. Without this the log said only "no free
         * slots" and the difference was unknowable. */
        unsigned int n_open = 0, n_closing = 0, n_raw = 0;
        for (int i = 0; i < ASSET_VFD_MAX; ++i) {
            if (g_asset_vfds[i].used == ASSET_VFD_OPEN)         n_open++;
            else if (g_asset_vfds[i].used == ASSET_VFD_CLOSING) n_closing++;
            if (g_asset_vfds[i].raw_fd >= 0)                    n_raw++;
        }
        asset_vfd_unlock();
        errno = EMFILE;
        l_error("[ASSETVFD] virtual fd table FULL (%d slots: %u open, %u closing, "
                "%u holding a real fd, live_raw=%u) for %s — a load will stall here",
                ASSET_VFD_MAX, n_open, n_closing, n_raw, g_asset_vfd_live_raw, path);
        return -1;
    }

    AssetVfd *vfd = &g_asset_vfds[slot];
    vfd->generation += 1;
    if (vfd->generation == 0) {
        vfd->generation = 1;
    }
    const unsigned int generation = vfd->generation;
    vfd->used = ASSET_VFD_OPEN;
    vfd->pos = 0;
    vfd->length = length >= 0 ? length : 0;
    memcpy(vfd->path, path, path_len + 1);
    vfd->raw_fd = -1;
    /* Reserve one operation while the slow memory-card open runs unlocked. */
    vfd->busy = 1;
    vfd->last_used = ++g_asset_vfd_clock;
    int fd = ASSET_VFD_BASE + slot;
#ifdef DEBUG_SOLOADER
    unsigned int open_count = ++g_asset_vfd_open_count;
#endif
    asset_vfd_unlock();

    /* Never hold the global table lock across memory-card I/O. The generation
     * check below prevents a late result from attaching to a recycled slot. */
    int raw_fd = asset_vfd_open_real(path);
    const int raw_errno = raw_fd < 0 ? errno : 0;
    int attached = 0;
    int deferred_close_fd = -1;
    asset_vfd_lock();
    vfd = &g_asset_vfds[slot];
    if (vfd->used == ASSET_VFD_OPEN &&
        vfd->generation == generation &&
        vfd->raw_fd < 0 &&
        raw_fd >= 0) {
        vfd->raw_fd = raw_fd;
        g_asset_vfd_live_raw += 1;
        vfd->last_used = ++g_asset_vfd_clock;
        attached = 1;
    }
    deferred_close_fd = asset_vfd_release_locked(slot, generation);
    asset_vfd_unlock();

    if (raw_fd >= 0 && !attached) {
        close(raw_fd);
    }
    if (deferred_close_fd >= 0) {
        close(deferred_close_fd);
    }

    if (raw_fd < 0) {
        l_warn("[ASSETVFD] raw open failed fd=%d errno=%d path=%s", fd, raw_errno, path);
        errno = raw_errno;
    } else {
        asset_vfd_trim_cached_fds(ASSET_VFD_RAW_CACHE_SOFT_MAX);
    }

    /* Gate to the first 64 opens (matching the read/pread logs below): during a
     * scene load hundreds of archives open and l_info is compiled-in for logging
     * builds, so an ungated vsnprintf+buffered write per open self-slows the load.
     * Failures are already surfaced by the l_warn above. */
#ifdef DEBUG_SOLOADER
    if (open_count <= 64u) {
        l_info("[ASSETVFD] open #%u fd=%d len=%lld path=%s",
               open_count, fd, (long long)length, path);
    }
#endif
    return fd;
}

int asset_vfd_is(int fd) {
    /* Virtual descriptors live in a range no native fd can reach. The operation
     * itself validates slot liveness, so dispatch does not need a spinlock too. */
    return asset_vfd_slot(fd) >= 0;
}

/* The busy reference pins the slot and its immutable path across the
 * unlocked open/read. Close cannot clear it until release_locked. */
__attribute__((noinline))
static ssize_t asset_vfd_cold_pread(int slot, int fd, void *buf, size_t count,
                                    off_t offset, unsigned int generation,
                                    const char *path, const char *operation,
                                    int *promoted_out) {
    if (promoted_out) {
        *promoted_out = 0;
    }
    /* Progressive fd-exhaustion recovery; see asset_vfd_open_real(). */
    int tmp = asset_vfd_open_real(path);
    if (tmp < 0) {
        l_warn("[ASSETVFD] %s fd=%d open failed path=%s errno=%d",
               operation, fd, path, errno);
        return -1;
    }

    const ssize_t ret = pread(tmp, buf, count, offset);
    const int saved_errno = errno;
    int promoted = 0;
    asset_vfd_lock();
    if (g_asset_vfds[slot].used == ASSET_VFD_OPEN &&
        g_asset_vfds[slot].generation == generation &&
        g_asset_vfds[slot].raw_fd < 0) {
        g_asset_vfds[slot].raw_fd = tmp;
        g_asset_vfd_live_raw += 1;
        g_asset_vfds[slot].last_used = ++g_asset_vfd_clock;
        promoted = 1;
    }
    asset_vfd_unlock();
    if (!promoted) {
        close(tmp);
    }
    if (promoted_out) {
        *promoted_out = promoted;
    }
    errno = saved_errno;
    return ret;
}

ssize_t asset_vfd_read(int fd, void *buf, size_t count) {
    const int slot = asset_vfd_slot(fd);
    off_t pos = 0;
    off_t length = 0;
    unsigned int generation = 0;
    if (slot < 0) {
        errno = EBADF;
        return -1;
    }

    asset_vfd_lock();
    if (g_asset_vfds[slot].used != ASSET_VFD_OPEN) {
        asset_vfd_unlock();
        errno = EBADF;
        return -1;
    }
    pos = g_asset_vfds[slot].pos;
    length = g_asset_vfds[slot].length;
    if (count == 0 || pos >= length) {
        asset_vfd_unlock();
        return 0;
    }
    if (count > (size_t)(length - pos)) {
        count = (size_t)(length - pos);
    }
    if (!buf) { asset_vfd_unlock(); errno = EFAULT; return -1; }
    if (count > INT_MAX) count = INT_MAX;
    generation = g_asset_vfds[slot].generation;
    const int raw_fd = g_asset_vfds[slot].raw_fd;
    /* Every path, including a cold open, owns a reference until completion. */
    g_asset_vfds[slot].busy += 1;
    g_asset_vfds[slot].last_used = ++g_asset_vfd_clock;
    asset_vfd_unlock();

    ssize_t ret;
    int promoted = 0;
    if (raw_fd >= 0) {
        ret = pread(raw_fd, buf, count, pos);   /* cached fd: no open/close/seek */
    } else {
        ret = asset_vfd_cold_pread(slot, fd, buf, count, pos, generation,
                                   g_asset_vfds[slot].path, "read", &promoted);
    }
    const int saved_errno = errno;

    int deferred_close_fd = -1;
    asset_vfd_lock();
    if (g_asset_vfds[slot].generation == generation) {
        if (ret > 0 && g_asset_vfds[slot].used == ASSET_VFD_OPEN) {
            g_asset_vfds[slot].pos = pos + ret;
        }
        deferred_close_fd = asset_vfd_release_locked(slot, generation);
    }
    asset_vfd_unlock();
    if (deferred_close_fd >= 0) {
        close(deferred_close_fd);
    }
    if (promoted) {
        asset_vfd_trim_cached_fds(ASSET_VFD_RAW_CACHE_SOFT_MAX);
    }
    errno = saved_errno;

#ifdef DEBUG_SOLOADER
    static unsigned int log_count = 0;
    if (log_count++ < 64 || ret < 0) {
        l_info("[ASSETVFD] read fd=%d off=%lld count=%u -> %d",
               fd, (long long)pos, (unsigned)count, (int)ret);
    }
#endif
    return ret;
}

ssize_t asset_vfd_pread(int fd, void *buf, size_t count, off_t offset) {
    const int slot = asset_vfd_slot(fd);
    off_t length = 0;
    unsigned int generation = 0;
    if (offset < 0) {
        errno = EINVAL;
        return -1;
    }
    if (slot < 0) {
        errno = EBADF;
        return -1;
    }

    asset_vfd_lock();
    if (g_asset_vfds[slot].used != ASSET_VFD_OPEN) {
        asset_vfd_unlock();
        errno = EBADF;
        return -1;
    }
    length = g_asset_vfds[slot].length;
    if (count == 0 || offset >= length) {
        asset_vfd_unlock();
        return 0;
    }
    if (count > (size_t)(length - offset)) {
        count = (size_t)(length - offset);
    }
    if (!buf) { asset_vfd_unlock(); errno = EFAULT; return -1; }
    if (count > INT_MAX) count = INT_MAX;
    generation = g_asset_vfds[slot].generation;
    const int raw_fd = g_asset_vfds[slot].raw_fd;
    g_asset_vfds[slot].busy += 1;
    g_asset_vfds[slot].last_used = ++g_asset_vfd_clock;
    asset_vfd_unlock();

    ssize_t ret;
    int promoted = 0;
    if (raw_fd >= 0) {
        ret = pread(raw_fd, buf, count, offset);   /* cached fd: no open/close/seek */
    } else {
        ret = asset_vfd_cold_pread(slot, fd, buf, count, offset, generation,
                                   g_asset_vfds[slot].path, "pread", &promoted);
    }
    const int saved_errno = errno;

    int deferred_close_fd = -1;
    asset_vfd_lock();
    if (g_asset_vfds[slot].generation == generation) {
        deferred_close_fd = asset_vfd_release_locked(slot, generation);
    }
    asset_vfd_unlock();
    if (deferred_close_fd >= 0) {
        close(deferred_close_fd);
    }
    if (promoted) {
        asset_vfd_trim_cached_fds(ASSET_VFD_RAW_CACHE_SOFT_MAX);
    }
    errno = saved_errno;

#ifdef DEBUG_SOLOADER
    static unsigned int log_count = 0;
    if (log_count++ < 64 || ret < 0) {
        l_info("[ASSETVFD] pread fd=%d off=%lld count=%u -> %d",
               fd, (long long)offset, (unsigned)count, (int)ret);
    }
#endif
    return ret;
}

off_t asset_vfd_lseek(int fd, off_t offset, int whence) {
    int slot = asset_vfd_slot(fd);
    if (slot < 0) {
        errno = EBADF;
        return -1;
    }

    asset_vfd_lock();
    if (g_asset_vfds[slot].used != ASSET_VFD_OPEN) {
        asset_vfd_unlock();
        errno = EBADF;
        return -1;
    }

    off_t base = 0;
    if (whence == SEEK_SET) {
        base = 0;
    } else if (whence == SEEK_CUR) {
        base = g_asset_vfds[slot].pos;
    } else if (whence == SEEK_END) {
        base = g_asset_vfds[slot].length;
    } else {
        asset_vfd_unlock();
        errno = EINVAL;
        return -1;
    }

    off_t new_pos;
    if (__builtin_add_overflow(base, offset, &new_pos)) {
        asset_vfd_unlock();
        errno = EOVERFLOW;
        return -1;
    }
    if (new_pos < 0) {
        asset_vfd_unlock();
        errno = EINVAL;
        return -1;
    }
    g_asset_vfds[slot].pos = new_pos;
    asset_vfd_unlock();
    return new_pos;
}

int asset_vfd_fstat(int fd, stat64_bionic *buf) {
    off_t length = 0;
    if (!buf) {
        errno = EFAULT;
        return -1;
    }
    if (asset_vfd_snapshot(fd, NULL, 0, NULL, &length) < 0) {
        return -1;
    }

    /* Fabricate directly from the cached length — no per-fstat path-based stat()
     * (a memory-card directory traversal). st_size is the only field the engine
     * needs, and it was always overwritten with `length` anyway. */
    memset(buf, 0, sizeof(*buf));
    buf->st_mode = 0100000 | 0444;
    buf->st_nlink = 1;   /* a valid file has >=1 link; 0 can read as "unlinked" */
    buf->st_size = length;
    buf->st_blksize = 4096;
    buf->st_blocks = length / 512 + (length % 512 != 0);

    l_debug("[ASSETVFD] fstat fd=%d size=%lld", fd, (long long)buf->st_size);
    return 0;
}

int asset_vfd_close(int fd) {
    int slot = asset_vfd_slot(fd);
    if (slot < 0) {
        errno = EBADF;
        return -1;
    }

#ifdef DEBUG_SOLOADER
    char path[sizeof(g_asset_vfds[0].path)];
#endif
    asset_vfd_lock();
    if (g_asset_vfds[slot].used != ASSET_VFD_OPEN) {
        asset_vfd_unlock();
        errno = EBADF;
        return -1;
    }
#ifdef DEBUG_SOLOADER
    sceClibSnprintf(path, sizeof(path), "%s", g_asset_vfds[slot].path);
#endif
    /* Reject new operations immediately, but keep the slot and its raw fd alive
     * until every in-flight pread finishes. This prevents close/reuse races. */
    g_asset_vfds[slot].used = ASSET_VFD_CLOSING;
    const int deferred = g_asset_vfds[slot].busy != 0;
    const int raw_fd = asset_vfd_finalize_close_locked(slot);
    asset_vfd_unlock();
    (void)deferred;

    int close_rc = 0;
    int close_errno = 0;
    if (raw_fd >= 0) {
        close_rc = close(raw_fd);   /* release the cached real fd */
        if (close_rc < 0) {
            close_errno = errno;
        }
    }

#ifdef DEBUG_SOLOADER
    l_info("[ASSETVFD] close fd=%d deferred=%d path=%s", fd, deferred, path);
#endif
    if (close_rc < 0) {
        errno = close_errno;
    }
    return close_rc;
}

/* The caller owns scratch storage for the duration of the filesystem call.
 * In particular a concurrent stat must not rewrite a save's rename target. */
enum { REMAP_CAP = 1024 };
static const char *remap_android_path(const char *path, char *out) {
    if (!path) { errno = EFAULT; return NULL; }
#define PATH_PREFIX(s) { s, sizeof(s) - 1 }
    static const struct { const char *text; size_t len; } prefixes[] = {
        PATH_PREFIX("/sdcard/Android/obb/com.telltalegames.minecraft100/"),
        PATH_PREFIX("/storage/emulated/0/Android/obb/com.telltalegames.minecraft100/"),
        PATH_PREFIX("/mnt/sdcard/Android/obb/com.telltalegames.minecraft100/"),
        PATH_PREFIX("/sdcard/Android/data/com.telltalegames.minecraft100/files/"),
        PATH_PREFIX("/storage/emulated/0/Android/data/com.telltalegames.minecraft100/files/"),
        PATH_PREFIX("/data/data/com.telltalegames.minecraft100/files/"),
        PATH_PREFIX(DATA_PATH "Android/obb/com.telltalegames.minecraft100/"),
        PATH_PREFIX(DATA_PATH "Android/data/com.telltalegames.minecraft100/files/"),
        PATH_PREFIX("/sdcard/"),
        PATH_PREFIX("/storage/emulated/0/"),
        PATH_PREFIX("/mnt/sdcard/"),
    };
#undef PATH_PREFIX
    size_t used = 0;
    const char *tail = path;
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); ++i) {
        if (*path != *prefixes[i].text || strncmp(path, prefixes[i].text, prefixes[i].len)) continue;
        tail += prefixes[i].len;
        used = sizeof(DATA_PATH) - 1;
        memcpy(out, DATA_PATH, used);
        break;
    }
    if (!used && !strstr(path, "//")) return path;
    /* The engine emits Temp//choice.prop and Vita does not normalize it. */
    for (; *tail; ++tail) {
        if (*tail == '/' && used && out[used - 1] == '/') continue;
        if (used >= REMAP_CAP - 1) { errno = ENAMETOOLONG; return NULL; }
        out[used++] = *tail;
    }
    out[used] = '\0';
    return out;
}

static void ensure_parent_dirs_for_path(const char *path, mode_t mode) {
    if (!path || !*path) {
        return;
    }

    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);

    char *last_slash = strrchr(tmp, '/');
    if (!last_slash) {
        return;
    }
    *last_slash = '\0';

    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    if (len == 0) {
        return;
    }

    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, mode);
            *p = '/';
        }
    }
    mkdir(tmp, mode);
}

FILE * fopen_soloader(const char * filename, const char * mode) {
    if (!mode || !*mode) { errno = EINVAL; return NULL; }
    char mapped[REMAP_CAP];
    filename = remap_android_path(filename, mapped);
    if (!filename) return NULL;

    if (mode && (strchr(mode, 'w') || strchr(mode, 'a'))) {
        ensure_parent_dirs_for_path(filename, 0777);
    }

    const char *virtual_file = ensure_android_virtual_file(filename);
    if (virtual_file) {
        filename = virtual_file;
    }

    FILE *ret;
    for (unsigned attempt = 0; ; ++attempt) {
#ifdef USE_SCELIBC_IO
        ret = sceLibcBridge_fopen(filename, mode);
#else
        ret = fopen(filename, mode);
#endif
        if (ret || attempt == 2 || (errno != EMFILE && errno != ENFILE)) break;
        asset_vfd_trim_cached_fds(attempt ? 0u : ASSET_VFD_RAW_CACHE_RETRY_TARGET);
    }
#ifndef USE_SCELIBC_IO
    /* Raw fwrite bypasses write_soloader. Treat writable stdio saves as
     * dirty so fclose flushes userspace data before the hardware barrier. */
    if (ret && (*mode == 'w' || *mode == 'a' || strchr(mode, '+')))
        savedata_track_fd(filename, fileno(ret), O_WRONLY, 1);
#endif

    if (ret)
        l_debug("fopen(%s, %s): %p", filename, mode, ret);
    else
        l_warn("fopen(%s, %s): %p", filename, mode, ret);

    return ret;
}

int open_soloader(const char * path, int oflag, ...) {
    char mapped[REMAP_CAP];
    path = remap_android_path(path, mapped);
    if (!path) return -1;

    const char *virtual_file = ensure_android_virtual_file(path);
    if (virtual_file) {
        path = virtual_file;
    } else if (strcmp(path, "/dev/urandom") == 0) {
        path = "app0:/urandom";
    }

    mode_t mode = 0666;
    if (((oflag & BIONIC_O_CREAT) == BIONIC_O_CREAT) ||
        ((oflag & BIONIC_O_TMPFILE) == BIONIC_O_TMPFILE)) {
        va_list args;
        va_start(args, oflag);
        mode = (mode_t)(va_arg(args, int));
        va_end(args);
    }

    if (((oflag & BIONIC_O_CREAT) == BIONIC_O_CREAT) ||
        ((oflag & BIONIC_O_TMPFILE) == BIONIC_O_TMPFILE)) {
        ensure_parent_dirs_for_path(path, 0777);
    }

    oflag = oflags_bionic_to_newlib(oflag);
    int ret = open(path, oflag, mode);
    if (ret < 0 && (errno == EMFILE || errno == ENFILE)) {
        /* fd table exhausted by the hot ttarch archive fd-cache. Free some cached
         * archive fds and retry, so a non-archive open — e.g. the crowd choice.prop
         * read that the "% of players chose" screen needs — doesn't just fail. */
        asset_vfd_trim_cached_fds(ASSET_VFD_RAW_CACHE_RETRY_TARGET);
        ret = open(path, oflag, mode);
        if (ret < 0 && (errno == EMFILE || errno == ENFILE)) {
            asset_vfd_trim_cached_fds(0);
            ret = open(path, oflag, mode);
        }
    }
    if (ret >= 0)
        l_debug("open(%s, %x): %i", path, oflag, ret);
    else
        l_warn("open(%s, %x): %i errno=%d", path, oflag, ret, errno);
#ifdef DEBUG_SOLOADER
    obb_track_fd(path, ret);
#endif
    savedata_track_fd(path, ret, oflag, (oflag & O_TRUNC) != 0);
    return ret;
}

/* SAVE-FILE FIX (2026-06-23): mkdir/rename/unlink/remove/access were bound to raw
 * libc in dynlib.c, so they ran on the engine's Android paths
 * (/data/data/com.telltalegames.minecraft100/files/..., /sdcard/...) which do NOT
 * exist on Vita. Result: the save directory was never created and the
 * write-temp-then-rename save commit failed, so starting a new episode could not
 * persist its session and the engine aborted back to the menu (the confirm->load->
 * back-to-character-select loop). These wrappers remap the path exactly like
 * open_soloader; mkdir also creates missing parent dirs (Vita won't auto-create). */
int mkdir_soloader(const char *path, mode_t mode) {
    char mapped[REMAP_CAP];
    const char *rp = remap_android_path(path, mapped);
    if (!rp) return -1;
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", rp);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    /* mkdir -p: create each parent component (errors like EEXIST are ignored). */
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, mode);
            *p = '/';
        }
    }
    int r = mkdir(tmp, mode);
    if (r != 0 && errno == EEXIST) {
        r = 0;
    }
    if (r == 0) {
        l_debug("mkdir(%s) ok", tmp);
    } else {
        l_warn("mkdir(%s) failed errno=%d", tmp, errno);
    }
    return r;
}

int rename_soloader(const char *oldp, const char *newp) {
    char from[REMAP_CAP], to[REMAP_CAP];
    const char *a = remap_android_path(oldp, from);
    if (!a) return -1;
    const char *b = remap_android_path(newp, to);
    if (!b) return -1;
    ensure_parent_dirs_for_path(b, 0777);
    if (!path_is_savedata_bundle(b)) return rename(a, b);
    if (file_commit_staged(a, b) != 0) return -1;
    /* The rename has happened. Reporting a mirror failure as a failed rename
     * invites a caller's remove-and-retry fallback to delete the new file. */
    (void)mirror_closed_pref(pref_id(b));
    return 0;
}

/* The game deleted a save file: a slot was deleted, or a new game took it over.
 * Drop the loader's own leftovers for that name as well. A rollback (.mcsm-prev)
 * left by an earlier failed cleanup is put back by the next boot's repair pass
 * whenever the live file is missing, which would bring the deleted save back,
 * possibly only some of its files and from different points in time. The
 * scratch .mcsm-copy is left to the boot pass: a copy may still be writing it. */
static void savedata_forget_leftovers(const char *rp) {
    static const char *const k_sfx[] = { ".mcsm-prev", ".mcsm-empty" };
    char side[REMAP_CAP + 16];
    for (unsigned i = 0; i < sizeof(k_sfx) / sizeof(k_sfx[0]); ++i) {
        if ((size_t)snprintf(side, sizeof(side), "%s%s", rp, k_sfx[i]) >= sizeof(side)) continue;
        if (remove(side) == 0) l_info("SAVEIO: removed %s with the deleted save", side);
    }
}

int unlink_soloader(const char *path) {
    char mapped[REMAP_CAP];
    const char *rp = remap_android_path(path, mapped);
    if (!rp) return -1;
    int r = unlink(rp);
    if (r != 0) {
        l_debug("unlink(%s) errno=%d", rp, errno);
    } else if (path_is_savedata_bundle(rp)) {
        const int err = errno;
        savedata_forget_leftovers(rp);
        errno = err;
    }
    return r;
}

int remove_soloader(const char *path) {
    char mapped[REMAP_CAP];
    const char *rp = remap_android_path(path, mapped);
    if (!rp) return -1;
    int r = remove(rp);
    if (r != 0) {
        l_debug("remove(%s) errno=%d", rp, errno);
    } else if (path_is_savedata_bundle(rp)) {
        const int err = errno;
        savedata_forget_leftovers(rp);
        errno = err;
    }
    return r;
}

int rmdir_soloader(const char *path) {
    char mapped[REMAP_CAP];
    const char *rp = remap_android_path(path, mapped);
    return rp ? rmdir(rp) : -1;
}

int access_soloader(const char *path, int amode) {
    /* OpenSL removed 2026-07-29: dlopen("libOpenSLES.so") now returns NULL, so
     * access()/stat() must agree. Reporting the file as present here and then
     * failing the dlopen is worse than either answer alone -- it lets a probe
     * select a backend that cannot then be loaded. */
    const char *virtual_file = ensure_android_virtual_file(path);
    if (virtual_file) {
        return access(virtual_file, amode);
    }
    char mapped[REMAP_CAP];
    const char *rp = remap_android_path(path, mapped);
    return rp ? access(rp, amode) : -1;
}

int chmod_soloader(const char *path, mode_t mode) {
    char mapped[REMAP_CAP];
    const char *rp = remap_android_path(path, mapped);
    if (!rp) return -1;
    int r = chmod(rp, mode);
    if (r != 0) {
        l_debug("chmod(%s) errno=%d", rp, errno);
    }
    return r;
}

int truncate_soloader(const char *path, off_t length) {
    char mapped[REMAP_CAP];
    const char *rp = remap_android_path(path, mapped);
    if (!rp) return -1;
    int r = truncate(rp, length);
    if (r != 0) {
        l_warn("truncate(%s, %lld) failed errno=%d", rp, (long long)length, errno);
    } else if (path_is_savedata_bundle(rp)) {
        l_info("SAVEIO truncate path=%s len=%lld", rp, (long long)length);
    }
    return r;
}

int ftruncate_soloader(int fd, off_t length) {
    int r = ftruncate(fd, length);
    if (savedata_note_write_fd(fd, r == 0, r < 0 ? (errno ? errno : EIO) : 0)) {
        if (r == 0) {
            l_info("SAVEIO ftruncate fd=%d len=%lld", fd, (long long)length);
        } else {
            l_warn("SAVEIO ftruncate fd=%d len=%lld failed errno=%d",
                   fd, (long long)length, errno);
        }
    }
    return r;
}

int lstat_soloader(const char *path, stat64_bionic *buf) {
    if (!buf) { errno = EFAULT; return -1; }
    char mapped[REMAP_CAP];
    path = remap_android_path(path, mapped);
    if (!path) return -1;

    struct stat st;
    int res = lstat(path, &st);
    if (res == 0) {
        stat_newlib_to_bionic(&st, buf);
    }
    l_debug("lstat(%s): %i size=%lld", path, res, res == 0 ? (long long)buf->st_size : -1LL);
    return res;
}

char *realpath_soloader(const char *path, char *resolved_path) {
    char mapped[REMAP_CAP];
    const char *rp = remap_android_path(path, mapped);
    if (!rp) return NULL;
    char *ret = realpath(rp, resolved_path);
    if (!ret && resolved_path && rp) {
        snprintf(resolved_path, PATH_MAX, "%s", rp);
        ret = resolved_path;
    }
    if (!ret) {
        l_debug("realpath(%s) failed errno=%d", rp ? rp : "(null)", errno);
    }
    return ret;
}

int chdir_soloader(const char *path) {
    char mapped[REMAP_CAP];
    const char *rp = remap_android_path(path, mapped);
    if (!rp) return -1;
    int r = chdir(rp);
    if (r != 0) {
        l_debug("chdir(%s) errno=%d", rp ? rp : "(null)", errno);
    }
    return r;
}

int utime_soloader(const char *path, const struct utimbuf *times) {
    char mapped[REMAP_CAP];
    const char *rp = remap_android_path(path, mapped);
    if (!rp) return -1;
    int r = utime(rp, times);
    if (r != 0) {
        l_debug("utime(%s) errno=%d", rp ? rp : "(null)", errno);
    } else if (path_is_savedata_bundle(rp)) {
        l_info("SAVEIO utime path=%s", rp);
    }
    return r;
}

ssize_t read_soloader(int fd, void *buf, size_t count) {
    if (asset_vfd_is(fd)) {
        return asset_vfd_read(fd, buf, count);
    }

    ssize_t r = read(fd, buf, count);
#ifdef DEBUG_SOLOADER
    if (obb_is_fd(fd)) {
        static int n = 0;
        // Always log large reads (entry data, not just header/dir parsing); throttle small ones.
        if (count > 64 || n++ < 100) {
            l_info("[OBBIO] read(fd=%d, count=%u) -> %d", fd, (unsigned)count, (int)r);
        }
    }
#endif
    return r;
}

ssize_t write_soloader(int fd, const void *buf, size_t count) {
    if (asset_vfd_is(fd)) { errno = EBADF; return -1; }
    if (!savedata_note_write_fd(fd, 0, 0)) return write(fd, buf, count);
    if (!count) return 0;
    if (!buf || count > INT_MAX) {
        int err = !buf ? EFAULT : EINVAL;
        savedata_note_write_fd(fd, 0, err);
        errno = err;
        return -1;
    }
    size_t done = 0;
    while (done < count) {
        ssize_t n = write(fd, (const uint8_t *)buf + done, count - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            const int err = n < 0 && errno ? errno : EIO;
            savedata_note_write_fd(fd, done != 0, err);
            errno = err;
            return done ? (ssize_t)done : -1;
        }
        done += (size_t)n;
    }
    savedata_note_write_fd(fd, 1, 0);
    return (ssize_t)done;
}

off_t lseek_soloader(int fd, off_t offset, int whence) {
    if (asset_vfd_is(fd)) {
        return asset_vfd_lseek(fd, offset, whence);
    }

    off_t r = lseek(fd, offset, whence);
#ifdef DEBUG_SOLOADER
    if (obb_is_fd(fd)) {
        static int n = 0;
        // Always log deep seeks (into the 813MB body where entries live).
        if (offset > 8192 || n++ < 100) {
            l_info("[OBBIO] lseek(fd=%d, off=%lld, whence=%d) -> %lld",
                   fd, (long long)offset, whence, (long long)r);
        }
    }
#endif
    return r;
}

int fstat_soloader(int fd, stat64_bionic * buf) {
    if (!buf) { errno = EFAULT; return -1; }
    if (asset_vfd_is(fd)) {
        return asset_vfd_fstat(fd, buf);
    }

    struct stat st;
    int res = fstat(fd, &st);

    if (res == 0)
        stat_newlib_to_bionic(&st, buf);

    l_debug("fstat(%i): %i size=%lld", fd, res, res == 0 ? (long long)buf->st_size : -1LL);
    return res;
}

int stat_soloader(const char * path, stat64_bionic * buf) {

    if (!buf) { errno = EFAULT; return -1; }
    char mapped[REMAP_CAP];
    path = remap_android_path(path, mapped);
    if (!path) return -1;

    const char *virtual_file = ensure_android_virtual_file(path);
    if (virtual_file) {
        path = virtual_file;
    }

    struct stat st;
    int res = stat(path, &st);

    if (res == 0)
        stat_newlib_to_bionic(&st, buf);

    l_debug("stat(%s): %i size=%lld", path, res, res == 0 ? (long long)buf->st_size : -1LL);
    return res;
}

int fclose_soloader(FILE * f) {
    if (!f) { errno = EINVAL; return EOF; }
#ifdef USE_SCELIBC_IO
    return sceLibcBridge_fclose(f);
#else
    int fd = fileno(f);
#ifdef DEBUG_SOLOADER
    obb_forget_fd(fd);
#endif
    SaveDataFd save = savedata_take_fd(fd);
    int err = save.error;
    if (save.wrote && !err) {
        if (ferror(f)) err = EIO;
        else if (fflush(f) != 0 || sync_save(fd) != 0) err = errno ? errno : EIO;
    }
    int rc = fclose(f);
    if (err) { errno = err; return EOF; }
    /* This stream's data is durable; a mirror failure is logged, not its error. */
    if (rc == 0 && save.wrote) (void)mirror_closed_pref(save.pref);
    return rc;
#endif
}

int close_soloader(int fd) {
    if (asset_vfd_is(fd)) {
        return asset_vfd_close(fd);
    }

#ifdef DEBUG_SOLOADER
    obb_forget_fd(fd);
#endif
    SaveDataFd save = savedata_take_fd(fd);
    int err = save.error;
    if (save.wrote && !err && sync_save(fd) < 0) err = errno ? errno : EIO;
    int rc = close(fd);
    if (err) { errno = err; return -1; }
    /* This descriptor's data is durable; a mirror failure is logged, not its error. */
    if (rc == 0 && save.wrote) (void)mirror_closed_pref(save.pref);
    return rc;
}

DIR* opendir_soloader(char* _pathname) {
    char mapped[REMAP_CAP];
    const char *rp = remap_android_path(_pathname, mapped);
    if (!rp) return NULL;
    DIR* ret = opendir(rp);
    l_debug("opendir(\"%s\"): %p", rp, ret);
    return ret;
}

static void fill_bionic_dirent(dirent64_bionic *out, const struct dirent *in) {
    memset(out, 0, sizeof(*out));
    size_t n = strnlen(in->d_name, sizeof(in->d_name));
    if (n >= sizeof(out->d_name)) n = sizeof(out->d_name) - 1;
    memcpy(out->d_name, in->d_name, n);
    out->d_type = SCE_S_ISDIR(in->d_stat.st_mode) ? DT_DIR : DT_REG;
}

/* bionic's readdir hands back an entry stored in its own DIR, so two threads
 * listing two directories never share one. This wrapper used a single static
 * entry for the whole process: a listing of the save folder that overlapped any
 * other directory scan could have its d_name overwritten mid-read, skipping a
 * save or reporting it under another name. Each open DIR now gets its own entry,
 * released in closedir. If the engine ever holds more than DIRENT_SLOTS listings
 * open at once, the extra ones share the old static entry, as before. */
#define DIRENT_SLOTS 16
static struct { DIR *dir; dirent64_bionic ent; } g_dirent_slots[DIRENT_SLOTS];
static dirent64_bionic g_dirent_spare;
static atomic_flag g_dirent_lock = ATOMIC_FLAG_INIT;

static void dirent_lock(void) {
    while (atomic_flag_test_and_set_explicit(&g_dirent_lock, memory_order_acquire)) {
        sceKernelDelayThread(50);
    }
}

static void dirent_unlock(void) {
    atomic_flag_clear_explicit(&g_dirent_lock, memory_order_release);
}

struct dirent64_bionic * readdir_soloader(DIR * dir) {
    struct dirent* ret = readdir(dir);
    l_debug("readdir(%p): %p", dir, ret);

    if (!ret) {
        return NULL;
    }

    dirent_lock();
    dirent64_bionic *out = &g_dirent_spare;
    int free_slot = -1;
    for (int i = 0; i < DIRENT_SLOTS; ++i) {
        if (g_dirent_slots[i].dir == dir) {
            out = &g_dirent_slots[i].ent;
            free_slot = -2;
            break;
        }
        if (free_slot == -1 && !g_dirent_slots[i].dir) {
            free_slot = i;
        }
    }
    if (free_slot >= 0) {
        g_dirent_slots[free_slot].dir = dir;
        out = &g_dirent_slots[free_slot].ent;
    }
    fill_bionic_dirent(out, ret);
    dirent_unlock();
    return out;
}

int readdir_r_soloader(DIR * dirp, dirent64_bionic * entry,
                       dirent64_bionic ** result) {
    struct dirent dirent_tmp;
    struct dirent * pdirent_tmp;

    if (!dirp || !entry || !result) return EINVAL;
    *result = NULL;
    int ret = readdir_r(dirp, &dirent_tmp, &pdirent_tmp);
    if (ret == 0 && pdirent_tmp) {
        fill_bionic_dirent(entry, pdirent_tmp);
        *result = entry;
    }

    l_debug("readdir_r(%p, %p, %p): %i", dirp, entry, result, ret);
    return ret;
}

int closedir_soloader(DIR * dir) {
    dirent_lock();
    for (int i = 0; i < DIRENT_SLOTS; ++i) {
        if (g_dirent_slots[i].dir == dir) {
            g_dirent_slots[i].dir = NULL;
            break;
        }
    }
    dirent_unlock();
    int ret = closedir(dir);
    l_debug("closedir(%p): %i", dir, ret);
    return ret;
}

int fcntl_soloader(int fd, int cmd, ...) {
    l_warn("fcntl(%i, %i, ...): not implemented", fd, cmd);
    return 0;
}

int ioctl_soloader(int fd, int request, ...) {
    l_warn("ioctl(%i, %i, ...): not implemented", fd, request);
    return 0;
}

int fsync_soloader(int fd) {
    if (!savedata_note_write_fd(fd, 0, 0)) return fsync(fd);
    int ret = sync_save(fd);
    if (ret < 0) savedata_note_write_fd(fd, 0, errno ? errno : EIO);
    return ret;
}
