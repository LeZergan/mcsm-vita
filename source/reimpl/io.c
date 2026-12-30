#include "utils/perf_trace.h"
#include "utils/cpu_sampler.h"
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
#include <stddef.h>
#include <limits.h>
#include <stdatomic.h>
#include <utime.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>

#ifdef USE_SCELIBC_IO
#include <libc_bridge/libc_bridge.h>
#endif

#include "utils/logger.h"
#include "utils/init.h"
#include "utils/game_data.h"
#include "utils/archive_read_cache.h"
#include "utils/late_close.h"
#include "utils/save_pages.h"
#include "utils/lifecycle.h"
#include "utils/utils.h"

// --- OBB file I/O diagnostics ---------------------------------------------
// The engine opens the .obb archive and reads script/resource entries from it
// via read()/lseek(). Track those fds and log the reads so we can see whether
// the OBB entry reads succeed, fail, or return short (the "Couldn't read file"
// boot failure). Throttled to avoid log spam.
#ifdef DEBUG_SOLOADER
static int g_obb_fds[8];
static int g_obb_fd_count = 0;
static void obb_track_fd(const char *path, int fd) {
    if (fd < 0 || !path) return;
    if (!strstr(path, ".obb")) return;
    if (g_obb_fd_count < (int)(sizeof(g_obb_fds) / sizeof(g_obb_fds[0]))) {
        g_obb_fds[g_obb_fd_count++] = fd;
        l_info("[OBBIO] tracking OBB fd=%d (%s)", fd, path);
    }
}
int obb_is_fd(int fd) {
    for (int i = 0; i < g_obb_fd_count; ++i) {
        if (g_obb_fds[i] == fd) return 1;
    }
    return 0;
}
#else
int obb_is_fd(int fd) { (void)fd; return 0; }
#endif

typedef struct SaveDataFd {
    int fd;
    int wrote; /* 0 clean, 1 dirty, negative first write errno (sticky through fdopen) */
    int kept;  /* the old contents are still there; see savedata_open_flags() */
    off_t end; /* with `kept`: how far the new contents reach */
    char path[1024];
} SaveDataFd;

/* ★ 2026-08-11 — THIS TABLE DECIDES WHICH WRITES GET AN FSYNC, SO ITS LIMITS ARE
 * DURABILITY LIMITS.
 *
 * Three things were wrong with the 16-entry version:
 *
 *   - It was silently lossy. Past 16 concurrently-open save files an fd was simply
 *     not recorded, and an unrecorded fd is never fsynced on close. The failure is
 *     invisible and it lands on whichever save happens to be open at the time.
 *   - It was unsynchronised. The engine opens and closes files from several threads
 *     (save thread, script thread, streaming); a plain `count++` and a swap-remove
 *     racing each other can drop a live entry or resurrect a dead one, and a dropped
 *     entry means, again, no fsync.
 *   - Its path filter missed the event log. The player's in-game choices live in
 *     `.estore` / `.epage` files, which matched only by accident, through the
 *     substring "saveslot" in the current naming. A slot naming change -- or the
 *     session log, which is not slot-named at all -- and the one file that holds the
 *     choices stops being flushed.
 *
 * 64 entries, a real lock, extension matching, and a loud warning if it ever fills. */
#define SAVEDATA_FD_MAX 64

static SaveDataFd g_savedata_fds[SAVEDATA_FD_MAX];
/* Mutated only under savedata_lock(); atomic so the EMPTY-TABLE FAST PATH below can
 * read it without taking the lock at all. */
static atomic_int g_savedata_fd_count = ATOMIC_VAR_INIT(0);
static atomic_flag g_savedata_lock = ATOMIC_FLAG_INIT;
static int g_savedata_overflow_warned = 0;

typedef struct SaveDataFile {
    FILE *file;
    int write_capable;
    char path[1024];
} SaveDataFile;

#define SAVEDATA_FILE_MAX 32
static SaveDataFile g_savedata_files[SAVEDATA_FILE_MAX];
static atomic_int g_savedata_file_count = ATOMIC_VAR_INIT(0);
static int g_savedata_file_overflow_warned = 0;
/* Reserve tracking BEFORE libc can truncate a save or adopt its descriptor.
 * A full table must fail the open, rather than silently losing durability. */
static int savedata_fd_reserved, savedata_file_reserved;
/* Rare save operations only; expose failures even when verbose logging is off. */
static atomic_uint save_syncs, save_sync_failed, save_close_failed;
static atomic_uint save_rename_failed, save_short_writes, save_last_error, save_sync_max_us;
void mcsm_save_io_snapshot(unsigned values[7]) {
    atomic_uint *fields[]={&save_syncs,&save_sync_failed,&save_close_failed,
        &save_rename_failed,&save_short_writes,&save_last_error,&save_sync_max_us};
    for (unsigned i=0;i<7;++i) values[i]=atomic_load_explicit(fields[i],memory_order_relaxed);
}
static void savedata_error(atomic_uint *counter, int error) {
    atomic_fetch_add_explicit(counter,1,memory_order_relaxed);
    atomic_store_explicit(&save_last_error,(unsigned)(error?error:EIO),memory_order_relaxed);
}
static int savedata_sync_fd(int fd) {
    const int measured=mcsm_logging_enabled();
    const uint64_t start=measured?sceKernelGetSystemTimeWide():0;
    const int ret=fsync(fd),error=errno;
    atomic_fetch_add_explicit(&save_syncs,1,memory_order_relaxed);
    if (ret) savedata_error(&save_sync_failed,error);
    if (measured) {
        uint64_t elapsed=sceKernelGetSystemTimeWide()-start;
        unsigned us=elapsed>UINT_MAX?UINT_MAX:(unsigned)elapsed;
        unsigned previous=atomic_load_explicit(&save_sync_max_us,memory_order_relaxed);
        while (us>previous && !atomic_compare_exchange_weak_explicit(&save_sync_max_us,
            &previous,us,memory_order_relaxed,memory_order_relaxed)) {}
    }
    errno=error;
    return ret;
}

/* ★ THE TABLES ARE EMPTY ALMOST ALL THE TIME, SO DO NOT PAY THE LOCK TO LEARN THAT.
 *
 * savedata_lock() sleeps 50us per contended spin, and every write()/close()/fclose()
 * in the program used to take it just to discover the fd is not a save descriptor --
 * during a scene load that is thousands of acquisitions of one global flag across four
 * threads, for a table that only has entries while a save is genuinely open.
 *
 * A relaxed read of the count is sufficient and exact for the negative answer: an entry
 * is added before the descriptor can be handed out and removed after it is closed, so
 * if the count is zero at any point during a lookup, the thing being looked up was
 * never in the table. A concurrent insert of some OTHER file cannot make this call's
 * subject present. */
static inline int savedata_fd_table_empty(void) {
    return atomic_load_explicit(&g_savedata_fd_count, memory_order_relaxed) == 0;
}

static inline int savedata_file_table_empty(void) {
    return atomic_load_explicit(&g_savedata_file_count, memory_order_relaxed) == 0;
}

static void savedata_lock(void) {
    while (atomic_flag_test_and_set_explicit(&g_savedata_lock, memory_order_acquire)) {
        /* The critical sections are a handful of comparisons; never spin a core. */
        sceKernelDelayThread(50);
    }
}

static void savedata_unlock(void) {
    atomic_flag_clear_explicit(&g_savedata_lock, memory_order_release);
}

static int path_is_savedata_bundle(const char *path);
static int savedata_reserve(const char *path, int stdio) {
    if (!path_is_savedata_bundle(path)) return 0;
    savedata_lock();
    int *reserved=stdio?&savedata_file_reserved:&savedata_fd_reserved;
    const int count=stdio?g_savedata_file_count:g_savedata_fd_count;
    const int limit=stdio?SAVEDATA_FILE_MAX:SAVEDATA_FD_MAX;
    if (count+*reserved>=limit) {
        savedata_unlock();
        l_warn("SAVEIO: tracking capacity exhausted before opening %s; existing bytes retained",path);
        errno=EMFILE;
        return -1;
    }
    ++*reserved;savedata_unlock();return 1;
}

static void savedata_release_reservation(int reservation, int stdio) {
    if (reservation!=1) return;
    savedata_lock();
    --*(stdio?&savedata_file_reserved:&savedata_fd_reserved);
    savedata_unlock();
}

/* "Does `path` end with `tail`?" Shared by the savedata classifier and by
 * canonicalize_prefs_path(). */
static int path_has_extension(const char *path, const char *ext) {
    const size_t plen = strlen(path);
    const size_t elen = strlen(ext);
    return plen >= elen && strcmp(path + plen - elen, ext) == 0;
}

/* Stricter form: `path` ends with `tail` AND `tail` is a whole trailing path component,
 * so ".../prefs.prop" matches and ".../myprefs.prop" does not. `tail_len` is passed in
 * because every caller has it as a compile-time constant. */
static int path_tail_component_is(const char *path, size_t path_len,
                                  const char *tail, size_t tail_len) {
    if (path_len < tail_len || strcmp(path + path_len - tail_len, tail) != 0) {
        return 0;
    }
    return path_len == tail_len || path[path_len - tail_len - 1] == '/';
}

static int path_is_savedata_bundle(const char *path) {
    if (!path) {
        return 0;
    }
    /* ★ EXTENSION TESTS FIRST. This runs on every open and every fopen -- thousands
     * of times per scene load -- and the overwhelming majority of those are streaming
     * archives that match nothing here. The three tail comparisons below share one
     * strlen and reject a .ttarch2 path in a few instructions; the strstr ladder that
     * follows scans the whole ~150-char path up to eight times. Same answer, and the
     * common case now exits before reaching the expensive half.
     *
     * By EXTENSION, not by slot name. These are the event log -- the record of what
     * the player actually chose -- and matching them on the substring "saveslot" only
     * worked because of how slots happen to be named today. */
    if (path_has_extension(path, ".estore") ||
        path_has_extension(path, ".epage") ||
        path_has_extension(path, ".bundle")) {
        return 1;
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
           strstr(path, "choicestats.prop") != NULL;
}

/* ★★★ PREFERENCE PERSISTENCE OBSERVABILITY.
 *
 * "Settings don't always save" has now survived six engine-side repair mechanisms, and
 * every round of diagnosis has had to infer what happened from indirect evidence. The
 * one fact that separates the two possible worlds has never actually been measured:
 *
 *   write_opens > 0 and read_opens == 0
 *       The engine WRITES the preference set and NEVER OPENS IT FOR READING. The
 *       resource-location work (<User> registration, prefs_create, prefs_reload) is not
 *       reaching a filename, so no amount of write-side or filesystem-side repair can
 *       help. That is the world every previous log implies but none proves.
 *
 *   read_opens > 0
 *       The engine does read the file back. Persistence failures are then a CONTENT or
 *       ORDERING problem (wrong bytes, read before the write, or the values discarded
 *       after loading) and the search moves entirely off the path plumbing.
 *
 * Counting is free: it happens inside the save-file tracking that already runs for these
 * paths, so nothing is added to any hot path. */
/* ☠ ONE COUNTER PER FILE. THE FIRST VERSION COUNTED prefs.prop AND user.prop TOGETHER
 * AND THAT DIRECTLY CAUSED A WRONG DIAGNOSIS.
 *
 * The 2026-08-18 device log showed "read=4 ... 5 ... 6" climbing across SavePrefs calls,
 * which was read as proof that the engine had started reading the preference set back --
 * the exact question this diagnostic was added to settle. It was not. Every one of those
 * reads was `user.prop`; `prefs.prop` was opened FOUR times all session, all of them
 * O_WRONLY|O_CREAT|O_TRUNC at boot, and NEVER ONCE for reading. Two files behind one
 * number turned a decisive measurement into a misleading one.
 *
 * They are separate questions and they now have separate answers. */
typedef struct PrefsFileStats {
    const char  *path;
    const char  *label;
    atomic_uint  read_opens;
    atomic_uint  write_opens;
    atomic_uint  durable_closes;
} PrefsFileStats;

static PrefsFileStats g_prefs_files[] = {
    { DATA_PATH "Temp/prefs.prop", "prefs.prop", ATOMIC_VAR_INIT(0), ATOMIC_VAR_INIT(0), ATOMIC_VAR_INIT(0) },
    { DATA_PATH "Temp/user.prop",  "user.prop",  ATOMIC_VAR_INIT(0), ATOMIC_VAR_INIT(0), ATOMIC_VAR_INIT(0) },
};
#define PREFS_FILE_COUNT ((int)(sizeof(g_prefs_files) / sizeof(g_prefs_files[0])))

static PrefsFileStats *prefs_stats_for(const char *path) {
    for (int i = 0; i < PREFS_FILE_COUNT; ++i) {
        if (strcmp(path, g_prefs_files[i].path) == 0) {
            return &g_prefs_files[i];
        }
    }
    return NULL;
}

static void prefs_note_open(const char *path, int writable) {
    PrefsFileStats *st = prefs_stats_for(path);
    if (!st) {
        return;
    }
    atomic_fetch_add_explicit(writable ? &st->write_opens : &st->read_opens,
                              1u, memory_order_relaxed);
}

void mcsm_prefs_io_report(const char *when) {
    for (int i = 0; i < PREFS_FILE_COUNT; ++i) {
        PrefsFileStats *st = &g_prefs_files[i];
        const unsigned ro = atomic_load_explicit(&st->read_opens, memory_order_relaxed);
        const unsigned wo = atomic_load_explicit(&st->write_opens, memory_order_relaxed);
        const unsigned wc = atomic_load_explicit(&st->durable_closes, memory_order_relaxed);
        const long long sz = file_size(st->path);

        if (ro == 0u && wo > 0u) {
            l_warn("PREFSDIAG(%s): ★ %s HAS NEVER BEEN OPENED FOR READING. "
                   "reads=0 writes=%u durable-closes=%u file=%lld bytes. The bytes are "
                   "on the card and nothing asks for them, so this is a RESOURCE-LOOKUP "
                   "failure — the engine gives up before it produces a filename, which "
                   "means NO amount of write-side, mirror or filesystem repair can "
                   "change this number. Compare with the other file below: if one is "
                   "read and the other is not, the difference is in how each is located, "
                   "not in the I/O layer.", when, st->label, wo, wc, sz);
        } else {
            l_info("PREFSDIAG(%s): %s reads=%u writes=%u durable-closes=%u file=%lld bytes",
                   when, st->label, ro, wo, wc, sz);
        }
    }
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

/* Rewriting a save must not release its space first. Emptying a file makes the
 * card driver look for a free cluster at the next write; on a well-filled card
 * that search held every file operation for five seconds during "Connecting to
 * server". So a save opened to be replaced keeps its old contents, is written
 * over, and is cut to its new length when it closes. A console that loses power
 * before the first write now still has the old save instead of an empty file. */
static int savedata_open_flags(int flags, int tracked) {
    const int replace = O_WRONLY | O_TRUNC;
    return tracked && (flags & (O_ACCMODE | O_TRUNC | O_APPEND | O_EXCL)) == replace ? flags & ~O_TRUNC : flags;
}

static void savedata_track_fd(const char *path, int fd, int flags, int kept) {
    if (fd < 0 || !path_is_savedata_bundle(path)) {
        return;
    }

    /* `flags` is already newlib-converted here (open_soloader converts before calling). */
    prefs_note_open(path, (flags & (O_WRONLY | O_RDWR | O_CREAT)) != 0);

    savedata_lock();
    const int existing = savedata_find_fd_locked(fd);
    if (existing >= 0) {
        g_savedata_fds[existing].wrote = (flags & O_TRUNC) != 0;
        g_savedata_fds[existing].kept = kept;
        g_savedata_fds[existing].end = 0;
        sceClibSnprintf(g_savedata_fds[existing].path, sizeof(g_savedata_fds[existing].path), "%s", path);
        savedata_unlock();
        l_info("SAVEIO open existing fd=%d flags=0x%X path=%s", fd, flags, path);
        return;
    }

    int overflowed = 0;
    if (g_savedata_fd_count < SAVEDATA_FD_MAX) {
        SaveDataFd *slot = &g_savedata_fds[g_savedata_fd_count++];
        slot->fd = fd;
        slot->wrote = (flags & O_TRUNC) != 0; /* truncation itself changes the save */
        slot->kept = kept;
        slot->end = 0;
        sceClibSnprintf(slot->path, sizeof(slot->path), "%s", path);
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

/* One locked lookup that both answers "is this a tracked save fd?" and marks it dirty.
 * The two used to be separate calls (savedata_is_fd then savedata_note_write_fd), so
 * every engine write took the spinlock twice and walked the 64-entry table twice -- and
 * savedata_lock() sleeps 50us per contended spin, so a save burst on one thread could
 * stall a streaming write on another for no reason. Returns 1 if the fd was tracked. */
static int savedata_mark_write_fd(int fd, int wrote) {
    if (savedata_fd_table_empty()) {
        return 0;   /* every write() in the program reaches here; see the helper */
    }
    savedata_lock();
    const int idx = savedata_find_fd_locked(fd);
    if (idx >= 0 && wrote && g_savedata_fds[idx].wrote >= 0) {
        g_savedata_fds[idx].wrote = wrote;
    }
    savedata_unlock();
    return idx >= 0;
}

/* The length the game must see while old contents are still behind it: -1 when
 * the file's own length is right. `reach` extends it, `settled` ends the state. */
static off_t savedata_new_length(int fd, off_t reach, int settled) {
    off_t end = -1;
    if (savedata_fd_table_empty()) return end;
    savedata_lock();
    const int idx = savedata_find_fd_locked(fd);
    if (idx >= 0 && g_savedata_fds[idx].kept) {
        if (reach > g_savedata_fds[idx].end) g_savedata_fds[idx].end = reach;
        end = g_savedata_fds[idx].end;
        if (settled) g_savedata_fds[idx].kept = 0;
    }
    savedata_unlock();
    return end;
}
/* `failed`: a write returned an error. With nothing written, the old save is still whole. */
static int savedata_cut_to_length(int fd, int failed) {
    const off_t end = savedata_new_length(fd, 0, 0);
    if (end < 0) return 0;
    struct stat st;
    /* fdopen can fail and leave the fd with the caller. Keep the pending
     * length until the cut succeeds so close can retry it. */
    if (!(failed && end == 0) && (fstat(fd, &st) != 0 || st.st_size != end) &&
        ftruncate(fd, end) != 0) return -1;
    (void)savedata_new_length(fd, 0, 1);
    return 0;
}

static int savedata_snapshot_fd(int fd, char *path, size_t path_size, int *did_write) {
    if (savedata_fd_table_empty()) {
        return 0;
    }
    savedata_lock();
    const int idx = savedata_find_fd_locked(fd);
    if (idx < 0) {
        savedata_unlock();
        return 0;
    }
    if (path && path_size > 0) {
        sceClibSnprintf(path, path_size, "%s", g_savedata_fds[idx].path);
    }
    if (did_write) {
        *did_write = g_savedata_fds[idx].wrote;
    }
    savedata_unlock();
    return 1;
}

static void savedata_untrack_fd(int fd) {
    if (savedata_fd_table_empty()) {
        return;
    }
    savedata_lock();
    for (int i = 0; i < g_savedata_fd_count; ++i) {
        if (g_savedata_fds[i].fd != fd) {
            continue;
        }
        g_savedata_fds[i] = g_savedata_fds[g_savedata_fd_count - 1];
        g_savedata_fd_count--;
        break;
    }
    savedata_unlock();
}

static void savedata_track_file(const char *path, FILE *file, const char *mode,
                                int already_dirty) {
    if (!file || !path_is_savedata_bundle(path)) {
        return;
    }
    const int write_capable = already_dirty || (mode &&
        (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+')));
    prefs_note_open(path, write_capable);
    int overflowed = 0;
    savedata_lock();
    if (g_savedata_file_count < SAVEDATA_FILE_MAX) {
        SaveDataFile *slot = &g_savedata_files[g_savedata_file_count++];
        slot->file = file;
        slot->write_capable = already_dirty<0 ? already_dirty : write_capable;
        sceClibSnprintf(slot->path, sizeof(slot->path), "%s", path);
    } else if (!g_savedata_file_overflow_warned) {
        g_savedata_file_overflow_warned = 1;
        overflowed = 1;
    }
    savedata_unlock();
    if (overflowed) {
        l_warn("SAVEIO: stdio save table FULL at %d entries — %s cannot receive the "
               "close-time durability barrier", SAVEDATA_FILE_MAX, path);
    }
}

static int savedata_take_file(FILE *file, char *path, size_t path_size,
                              int *write_capable) {
    if (savedata_file_table_empty()) {
        return 0;   /* every fclose() in the program reaches here */
    }
    int found = 0;
    savedata_lock();
    for (int i = 0; i < g_savedata_file_count; ++i) {
        if (g_savedata_files[i].file != file) {
            continue;
        }
        if (path && path_size) {
            sceClibSnprintf(path, path_size, "%s", g_savedata_files[i].path);
        }
        if (write_capable) {
            *write_capable = g_savedata_files[i].write_capable;
        }
        g_savedata_files[i] = g_savedata_files[g_savedata_file_count - 1];
        g_savedata_file_count--;
        found = 1;
        break;
    }
    savedata_unlock();
    return found;
}

static int savedata_snapshot_file(FILE *file, char *path, size_t path_size, int *write_capable) {
    if (savedata_file_table_empty()) return 0;
    int found=0;savedata_lock();
    for (int i=0;i<g_savedata_file_count;++i) {
        if (g_savedata_files[i].file!=file) continue;
        sceClibSnprintf(path,path_size,"%s",g_savedata_files[i].path);
        *write_capable=g_savedata_files[i].write_capable;
        found=1;break;
    }
    savedata_unlock();return found;
}

/* is_opensl_library_path() and stat_virtual_opensl_library() lived here to make
 * access()/stat() claim libOpenSLES.so existed. Both call sites went away with the
 * OpenSL removal on 2026-07-29 and the functions were left behind as dead code;
 * -Wall found them once warnings were finally switched on. */

/* Immutable Android compatibility files ship inside the VPK. Matching a path
 * returns a constant string: no shared path ring, allocation or data-file writes. */
static const struct AndroidVirtualFile {
    const char *linux_path, *old_name, *packaged_path;
} k_android_virtual_files[] = {
    {"/proc/cpuinfo", "cpuinfo", "app0:runtime/cpuinfo"},
    {"/proc/meminfo", "meminfo", "app0:runtime/meminfo"},
    {"/sys/devices/system/cpu/present", "cpu_present", "app0:runtime/cpu-set"},
    {"/sys/devices/system/cpu/possible", "cpu_possible", "app0:runtime/cpu-set"},
    {"/sys/devices/system/cpu/online", "cpu_online", "app0:runtime/cpu-set"},
    {"/proc/self/auxv", "auxv", "app0:runtime/auxv"},
    {"/usr/local/ssl/openssl.cnf", "openssl.cnf", "app0:runtime/openssl.cnf"},
    {"/etc/ssl/openssl.cnf", "openssl.cnf", "app0:runtime/openssl.cnf"},
};

static const char *ensure_android_virtual_file(const char *path) {
    if(!path)return NULL;
    for(unsigned i=0;i<sizeof(k_android_virtual_files)/sizeof(k_android_virtual_files[0]);i++)
        if(!strcmp(path,k_android_virtual_files[i].linux_path))return k_android_virtual_files[i].packaged_path;
    return NULL;
}

/* Called before Android workers start. Keep any nonstandard/user-modified file;
 * remove only a byte-identical old generated copy now supplied by the VPK. */
void mcsm_android_files_cleanup(void) {
    for(unsigned i=0;i<sizeof(k_android_virtual_files)/sizeof(k_android_virtual_files[0]);i++) {
        char path[128];snprintf(path,sizeof(path),DATA_PATH "%s",k_android_virtual_files[i].old_name);
        struct stat st;
        if(stat(path,&st)<0 || !S_ISREG(st.st_mode) || st.st_size>512 || st.st_size<0)continue;
        FILE *old=fopen(path,"rb"),*packaged=fopen(k_android_virtual_files[i].packaged_path,"rb");
        unsigned char a[513],b[513];int same=0;
        if(old && packaged) {
            size_t na=fread(a,1,sizeof(a),old),nb=fread(b,1,sizeof(b),packaged);
            same=na==(size_t)st.st_size && na==nb && !memcmp(a,b,na) && !ferror(old) && !ferror(packaged);
        }
        if(old)fclose(old);
        if(packaged)fclose(packaged);
        if(same)(void)remove(path);
    }
}

// Includes the following inline utilities:
// int oflags_musl_to_newlib(int flags);
#include "reimpl/bits/_struct_converters.c"

#define ASSET_VFD_BASE 0x40000000
#define ASSET_VFD_MAX 1024
/* Cached raw ttarch fds kept open for pread reuse. An archive NOT in this cache pays
 * open()+lseek()+read()+close() -- four memory-card syscalls -- on every read, which is
 * what made loads take twenty minutes before the cache existed. The device log shows a
 * PEAK of ~151 concurrently-open virtual archives, so this value is directly a hit rate
 * over that working set. The slow-path fd PROMOTION below re-caches a trimmed archive's
 * fd on its next read, so a trim costs churn rather than permanently demoting anything.
 *
 * Value history: 16 -> 32 -> 96 (raised for load speed) -> 48 -> 16 (lowered for EMFILE
 * headroom on chapter/menu transition bursts). See CHANGES_2026-08-16.md.
 *
 * ☠ THE TWO DIRECTIONS ARE IN TENSION AND THE TRADE IS NOT SETTLED. Lower means more
 * reopen churn on every load; higher means less descriptor headroom at transitions. The
 * EMFILE trim+retry ladder and the bounded recovery window in asset_vfd_wait_for_fd()
 * are the safety net for the second, so the case for a small value here rests on that
 * net being insufficient -- re-measure load times before moving it again. */
#define ASSET_VFD_RAW_CACHE_SOFT_MAX 16u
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
    off_t base;   /* r172: start of this bounded asset inside an original OBB */
    int shared_pack; /* r173: process-owned original OBB; no per-archive raw fd */
    int raw_fd;   /* cached real fd: opened once, reused via pread (HUGE: avoids
                   * an open()+close() per read, which was the 20-min-load killer) */
    unsigned int busy;       /* in-flight open/read/pread operations */
    unsigned int generation; /* protects completions from slot reuse (ABA) */
    unsigned int last_used;
    int descriptor_flags, status_flags; /* Android fcntl state; read-only slice. */
    int live; /* r286: a checkpoint save. Can be rewritten, so never page-cached. */
    const uint8_t *memory; /* r352: a page of the event log, read ahead; then shared_pack is -1 */
} AssetVfd;

static AssetVfd g_asset_vfds[ASSET_VFD_MAX];
/* read/lseek share an open-file cursor. The metadata lock alone did not protect
 * the read transaction: concurrent reads took the same position and a seek
 * could be overwritten by a late read completion. Serialize only that slot;
 * independent descriptors and pread remain concurrent. Never hold the global
 * table lock during IO, and retain these locks across slot reuse. */
static atomic_uint g_asset_cursor_locks[ASSET_VFD_MAX];
static void asset_cursor_lock(unsigned slot) {
    while (atomic_exchange_explicit(&g_asset_cursor_locks[slot],1,memory_order_acquire))
        sceKernelDelayThread(100);
}
static void asset_cursor_unlock(unsigned slot) {
    atomic_store_explicit(&g_asset_cursor_locks[slot],0,memory_order_release);
}
/* One process-wide lock, created on first use. Without contention it stays in
 * user memory: an archive's file table is read in tens of thousands of small
 * pieces, and a kernel mutex made four system calls for each of them. A failed
 * creation permanently selects the yielding fallback, so lock and unlock can
 * never switch mechanisms halfway through a critical section. */
#define ASSET_VFD_MUTEX_UNINITIALIZED (-1)
#define ASSET_VFD_MUTEX_FALLBACK      (-2)
#define ASSET_VFD_MUTEX_CREATING      (-3)
static atomic_int g_asset_vfd_mutex = ATOMIC_VAR_INIT(ASSET_VFD_MUTEX_UNINITIALIZED);
static SceKernelLwMutexWork g_asset_vfd_mutex_work;
static atomic_flag g_asset_vfd_fallback_lock = ATOMIC_FLAG_INIT;
static unsigned int g_asset_vfd_live_raw = 0;
static unsigned int g_asset_vfd_clock = 0;
#ifdef DEBUG_SOLOADER
static unsigned int g_asset_vfd_open_count = 0;
static unsigned int g_asset_vfd_trim_log_count = 0;
#endif

static int asset_vfd_get_mutex(void) {
    int mutex = atomic_load_explicit(&g_asset_vfd_mutex, memory_order_acquire);
    while (mutex == ASSET_VFD_MUTEX_UNINITIALIZED || mutex == ASSET_VFD_MUTEX_CREATING) {
        if (mutex == ASSET_VFD_MUTEX_UNINITIALIZED &&
            atomic_compare_exchange_strong_explicit(&g_asset_vfd_mutex, &mutex, ASSET_VFD_MUTEX_CREATING,
                                                    memory_order_acq_rel, memory_order_acquire)) {
            mutex = sceKernelCreateLwMutex(&g_asset_vfd_mutex_work, "mcsm_asset_vfd", 0, 0, NULL) >= 0
                  ? 0 : ASSET_VFD_MUTEX_FALLBACK;
            atomic_store_explicit(&g_asset_vfd_mutex, mutex, memory_order_release);
            break;
        }
        sceKernelDelayThread(100);
        mutex = atomic_load_explicit(&g_asset_vfd_mutex, memory_order_acquire);
    }
    return mutex;
}

static void asset_vfd_lock(void) {
    const int mutex = asset_vfd_get_mutex();
    if (mutex >= 0) {
        /* A valid mutex should not fail. Yield and retry instead of proceeding
         * unlocked if the scheduler temporarily interrupts the call. */
        while (sceKernelLockLwMutex(&g_asset_vfd_mutex_work, 1, NULL) < 0) {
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
        sceKernelUnlockLwMutex(&g_asset_vfd_mutex_work, 1);
        return;
    }
    atomic_flag_clear_explicit(&g_asset_vfd_fallback_lock, memory_order_release);
}

/* Called with the table lock held after the final user of a closing slot leaves.
 * The raw fd is returned for close() outside the critical section. Generation is
 * intentionally retained and incremented on the next allocation. */
/* Game files never change while the game runs, so the card may close them later. */
#define ASSET_CLOSE_LATER 0x40000000
static int asset_vfd_close_raw(int raw_fd) {
    return raw_fd & ASSET_CLOSE_LATER ? mcsm_close_later(raw_fd & ~ASSET_CLOSE_LATER) : close(raw_fd);
}

static int asset_vfd_finalize_close_locked(int slot) {
    AssetVfd *vfd = &g_asset_vfds[slot];
    if (vfd->used != ASSET_VFD_CLOSING || vfd->busy != 0) {
        return -1;
    }

    const int raw_fd = vfd->raw_fd >= 0 && !vfd->live ? vfd->raw_fd | ASSET_CLOSE_LATER : vfd->raw_fd;
    if (raw_fd >= 0 && g_asset_vfd_live_raw > 0) {
        g_asset_vfd_live_raw -= 1;
    }
    if (vfd->memory) mcsm_page_drop(vfd->memory);
    vfd->memory = NULL;
    vfd->used = ASSET_VFD_FREE;
    vfd->path[0] = '\0';
    vfd->pos = 0;
    vfd->length = 0;
    vfd->shared_pack = 0;
    vfd->live = 0;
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
/* ★★ 2026-08-16 — THE RECOVERY WINDOW IS A CIRCUIT BREAKER, NOT AN OPEN-ENDED WAIT.
 *
 * The transient-retry idea is right: a chapter transition opens archives from several
 * workers at once, and a descriptor another worker is about to release is worth
 * waiting a few milliseconds for. What was wrong is the arithmetic around it. The
 * previous version spent 64 iterations x 2ms = up to 128ms of BLOCKING SLEEP, plus a
 * full cache walk each iteration, for EVERY open that failed -- and the situation it
 * fires in is one where hundreds of opens fail in a row. A transition that opens 400
 * archives against an exhausted table therefore sat for the better part of a minute
 * with the sim thread asleep and nothing on screen changing. That is a freeze that
 * needs a restart, produced by the code meant to prevent one.
 *
 * The distinction that matters is transient versus sustained, and it is knowable: if
 * a full window elapses without a single fd becoming available, the table is not
 * momentarily busy, it is full, and no amount of further sleeping will change that
 * before the engine gives up anyway. So: a SHORT per-call window (16ms, which covers
 * a genuine in-flight close by a wide margin), and a process-wide breaker that stops
 * sleeping entirely once the window has been exhausted repeatedly, until a successful
 * recovery proves descriptors are moving again. Failing fast is not worse than
 * freezing -- the caller keeps its virtual fd either way and asset_vfd_cold_pread
 * retries the open on the next read. */
#define ASSET_VFD_RECOVERY_SLICE_US   2000u
#define ASSET_VFD_RECOVERY_SLICES     8u     /* 8 x 2ms = 16ms per failing open */
#define ASSET_VFD_RECOVERY_TRIP_COUNT 8u     /* consecutive full windows before tripping */

static atomic_uint g_asset_vfd_recovery_fails = ATOMIC_VAR_INIT(0);

/* Descriptor-pressure health. These are the numbers that decide whether a load stall or
 * a lost save was fd exhaustion, and until now the only trace of it was a throttled
 * l_error that could itself be throttled away. */
static atomic_uint g_io_emfile_recovered = ATOMIC_VAR_INIT(0);
static atomic_uint g_io_emfile_failed    = ATOMIC_VAR_INIT(0);
static atomic_uint g_io_breaker_trips    = ATOMIC_VAR_INIT(0);

/* Descriptors are moving again: re-arm the recovery window. Guarded by a relaxed load
 * so the ordinary success path pays a register compare and nothing else — without this
 * the breaker was one-way, and a single exhaustion episode during one chapter
 * transition disabled the transient-retry window for the whole rest of the session,
 * including the genuinely-transient case it exists to cover. */
static inline void asset_vfd_recovery_rearm(void) {
    if (atomic_load_explicit(&g_asset_vfd_recovery_fails, memory_order_relaxed) != 0u) {
        atomic_store_explicit(&g_asset_vfd_recovery_fails, 0u, memory_order_relaxed);
    }
}

/* Sleep-and-retry for a bounded window. Returns the fd, or -1. Takes the caller's own
 * open flags: the save/property path reaches this too, and retrying its write-mode
 * open as O_RDONLY would hand back a descriptor that cannot be written. */
static int asset_vfd_wait_for_fd(const char *path, int oflag, mode_t mode) {
    if (atomic_load_explicit(&g_asset_vfd_recovery_fails, memory_order_relaxed) >=
        ASSET_VFD_RECOVERY_TRIP_COUNT) {
        /* Breaker open: descriptors are sustainedly exhausted. Do not sleep. */
        return -1;
    }

    for (unsigned int retry = 0; retry < ASSET_VFD_RECOVERY_SLICES; ++retry) {
        sceKernelDelayThread(ASSET_VFD_RECOVERY_SLICE_US);
        asset_vfd_trim_cached_fds(0u);
        const int fd = open(path, oflag, mode);
        if (fd >= 0) {
            asset_vfd_recovery_rearm();
            atomic_fetch_add_explicit(&g_io_emfile_recovered, 1u, memory_order_relaxed);
            l_warn("[ASSETVFD] fd exhaustion recovered after %u transient retry(s) "
                   "with cache empty (path=%s)", retry + 1u, path);
            return fd;
        }
        if (errno != EMFILE && errno != ENFILE) {
            return -1;
        }
    }

    atomic_fetch_add_explicit(&g_io_emfile_failed, 1u, memory_order_relaxed);
    const unsigned int fails =
        atomic_fetch_add_explicit(&g_asset_vfd_recovery_fails, 1u, memory_order_relaxed) + 1u;
    if (fails == ASSET_VFD_RECOVERY_TRIP_COUNT) {
        atomic_fetch_add_explicit(&g_io_breaker_trips, 1u, memory_order_relaxed);
        l_error("[ASSETVFD] ☠ FILE DESCRIPTORS ARE SUSTAINEDLY EXHAUSTED. %u recovery "
                "windows in a row expired with the archive cache empty, so this is not "
                "a transient burst. Further failing opens will NOT sleep — waiting per "
                "open is what turns this into a minutes-long freeze. Opens still "
                "succeed the moment a descriptor frees up.", fails);
    }
    return -1;
}

static int asset_vfd_open_real(const char *path);
int asset_fd_open(const char *path) { return asset_vfd_open_real(path); }
static int asset_vfd_open_real(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd >= 0) {
        asset_vfd_recovery_rearm();
        return fd;
    }
    if (errno != EMFILE && errno != ENFILE) {
        return fd;
    }

    static const unsigned int targets[] = { 16u, 8u, 4u, 0u };
    for (unsigned int i = 0; i < sizeof(targets) / sizeof(targets[0]); ++i) {
        asset_vfd_trim_cached_fds(targets[i]);
        fd = open(path, O_RDONLY);
        if (fd >= 0) {
            asset_vfd_recovery_rearm();
            atomic_fetch_add_explicit(&g_io_emfile_recovered, 1u, memory_order_relaxed);
            l_warn("[ASSETVFD] fd exhaustion recovered after trimming to %u cached fds "
                   "(path=%s)", targets[i], path);
            return fd;
        }
        if (errno != EMFILE && errno != ENFILE) {
            return -1;
        }
    }

    fd = asset_vfd_wait_for_fd(path, O_RDONLY, 0);
    if (fd >= 0) {
        return fd;
    }
    /* Throttled: this fires per failing open, and during a sustained exhaustion that
     * is hundreds of times a second. An unthrottled l_error here was itself a
     * significant part of the stall it was reporting. */
    {
        static unsigned int s_reported = 0;
        if (s_reported++ < 16u) {
            l_error("[ASSETVFD] OUT OF FILE DESCRIPTORS even with the whole cache "
                    "dropped (errno=%d path=%s) — this read will be retried on the "
                    "next access", errno, path);
        }
    }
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
    /* Below the usual size: files have run out, so the waiting ones count too. */
    const int urgent = target_open < ASSET_VFD_RAW_CACHE_SOFT_MAX;
    if (urgent) {
        mcsm_late_close_drain();
        mcsm_data_release_files(target_open * 2u);
    }
    for (;;) {
        int close_fd = -1;
#ifdef DEBUG_SOLOADER
        char close_path[PATH_MAX];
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
        if (!urgent && !g_asset_vfds[best].live) close_fd |= ASSET_CLOSE_LATER;
#ifdef DEBUG_SOLOADER
        sceClibSnprintf(close_path, sizeof(close_path), "%s", g_asset_vfds[best].path);
#endif
        g_asset_vfds[best].raw_fd = -1;
        if (g_asset_vfd_live_raw > 0) {
            g_asset_vfd_live_raw -= 1;
        }
        asset_vfd_unlock();

        if (close_fd >= 0) {
            asset_vfd_close_raw(close_fd);
#ifdef DEBUG_SOLOADER
            if (g_asset_vfd_trim_log_count++ < 24u) {
                l_info("[ASSETVFD] trim cached raw fd=%d target=%u path=%s",
                       close_fd & ~ASSET_CLOSE_LATER, target_open, close_path);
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
    char physical[544]; off_t base=0, mounted_length=0;
    if(path && mcsm_data_lookup(path,physical,sizeof(physical),&base,&mounted_length)) {
        path=physical; length=mounted_length;
    }
    return asset_vfd_open_resolved(path,base,length);
}

static int asset_vfd_open_kind(const char *path,off_t base,off_t length,int live,const uint8_t *memory) {
    if(base<0 || length<0 || (uint64_t)base+(uint64_t)length>INT32_MAX){errno=EINVAL;return -1;}
    if (!path || !*path) {
        errno = EINVAL;
        return -1;
    }
    if (strlen(path) >= sizeof(g_asset_vfds[0].path)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    const int shared_pack=memory?-1:live?0:mcsm_data_shared_pack(path);
    if(!shared_pack)asset_vfd_trim_cached_fds(ASSET_VFD_RAW_CACHE_SOFT_MAX);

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
    vfd->base = base;
    vfd->shared_pack = shared_pack;
    vfd->live = live;
    vfd->memory = memory;
    vfd->descriptor_flags = vfd->status_flags = 0;
    sceClibSnprintf(vfd->path, sizeof(vfd->path), "%s", path);
    vfd->raw_fd = -1;
    /* Reserve one operation while the slow memory-card open runs unlocked. */
    vfd->busy = shared_pack ? 0 : 1;
    vfd->last_used = ++g_asset_vfd_clock;
    int fd = ASSET_VFD_BASE + slot;
#ifdef DEBUG_SOLOADER
    unsigned int open_count = ++g_asset_vfd_open_count;
#endif
    asset_vfd_unlock();

    /* All slices of an original OBB share its process-owned pread handle. They
     * keep separate bounds/positions and normal VFD close/read references, but
     * never enter the 16-descriptor eviction cache or reopen the same container. */
    if(shared_pack)return fd;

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
        asset_vfd_close_raw(deferred_close_fd);
    }

    if (raw_fd < 0) {
        l_warn("[ASSETVFD] raw open failed fd=%d errno=%d path=%s", fd, raw_errno, path);
        asset_vfd_trim_cached_fds(ASSET_VFD_RAW_CACHE_RETRY_TARGET);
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

int asset_vfd_open_resolved(const char *path,off_t base,off_t length) {
    return asset_vfd_open_kind(path,base,length,0,NULL);
}

/* r286: CHECKPOINTS MUST NOT EACH OWN A REAL DESCRIPTOR.
 *
 * The save menu opens every checkpoint of a slot and keeps all of them open. A
 * finished season has about 50, which left so few descriptors that chapter
 * archives failed to open (errno 24), and filled the 64-entry save table, past
 * which every new save is refused. Their readers are demand-opened like archives:
 * at most ASSET_VFD_RAW_CACHE_SOFT_MAX stay resident.
 *
 * Unlike an archive a checkpoint can be replaced while a reader exists, so these
 * slots bypass the page cache and asset_vfd_sync_path() follows every change. */
static int path_is_checkpoint_save(const char *path) {
    if (!path_has_extension(path, ".bundle")) return 0;
    const char *name=strrchr(path,'/');
    return strstr(name?name:path,"_checkpoint") != NULL;
}

/* Returns a virtual descriptor, or -1 when the normal open must decide. */
static int asset_vfd_open_checkpoint(const char *path) {
    struct stat st;
    if (!path_is_checkpoint_save(path) || stat(path,&st)!=0 ||
        !S_ISREG(st.st_mode) || st.st_size<=0 || st.st_size>INT32_MAX) return -1;
    return asset_vfd_open_kind(path,0,st.st_size,1,NULL);
}

/* r338: NOR MUST THE LOOSE FILES OF A MOD.
 *
 * The engine keeps a mod's texture or model open for as long as it is in use, and
 * the console allows a program about 60 open files. The mods in the VPK alone have
 * 101 such files. When they ran out, textures were missing and a save could not be
 * opened for writing (errno 24, device logs of 2026-12-15 and 16). They do not
 * change while the game runs, so they are read like archives. Not .prop files: the
 * online extras may replace one of those meanwhile, and there are only a few. */
static int asset_vfd_open_mod_file(const char *path) {
    const size_t root = sizeof(DATA_PATH) - 1u;
    struct stat st;
    if (strncmp(path, DATA_PATH, root) || !strstr(path + root - 1u, "/mods/") ||
        path_has_extension(path, ".prop") || stat(path, &st) != 0 ||
        !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > INT32_MAX) return -1;
    return asset_vfd_open_kind(path, 0, st.st_size, 0, NULL);
}

/* r352: a page of the event log that was read ahead (see save_pages.c). */
static int asset_vfd_open_page(const char *path) {
    const uint8_t *data;
    int size;
    mcsm_pages_ahead(path);
    if (!mcsm_page_take(path, &data, &size)) return -1;
    const int fd = asset_vfd_open_kind(path, 0, size, 0, data);
    if (fd < 0) mcsm_page_drop(data);
    else l_info("SAVEIO open fd=%d read ahead, path=%s", fd, path);
    return fd;
}
/* From an original OBB, or from memory. The caller holds a reference to the slot. */
static ssize_t asset_vfd_shared_pread(int slot, int shared_pack, void *buf, size_t count, off_t offset) {
    if (shared_pack > 0) return mcsm_data_pread_pack(shared_pack, buf, count, offset);
    memcpy(buf, g_asset_vfds[slot].memory + offset, count);
    return (ssize_t)count;
}

/* Call around every replacement or removal: releases idle native handles, which
 * would otherwise block or outlive the change, and adopts the new length. */
static void asset_vfd_sync_path(const char *path) {
    if (!path_is_checkpoint_save(path)) return;
    const int error=errno;
    struct stat st;
    const int known=stat(path,&st)==0 && S_ISREG(st.st_mode) && st.st_size<=INT32_MAX;
    for (int i=0;i<ASSET_VFD_MAX;++i) {
        int stale=-1;
        asset_vfd_lock();
        AssetVfd *vfd=&g_asset_vfds[i];
        if (vfd->used==ASSET_VFD_OPEN && vfd->live && !strcmp(vfd->path,path)) {
            if (known) vfd->length=st.st_size;
            if (!vfd->busy && vfd->raw_fd>=0) {
                stale=vfd->raw_fd;vfd->raw_fd=-1;
                if (g_asset_vfd_live_raw>0) g_asset_vfd_live_raw-=1;
            }
        }
        asset_vfd_unlock();
        if (stale>=0) close(stale);
    }
    errno=error;
}

static ssize_t asset_vfd_fetch(int live,int raw,unsigned slot,unsigned generation,
                               off_t base,off_t length,void *buf,size_t count,off_t offset) {
    if (!live) return mcsm_archive_pread(raw,slot,generation,base,length,buf,count,offset);
    if (raw<0) { errno=EAGAIN; return -1; }
    return pread(raw,buf,count,offset);
}

int asset_vfd_is(int fd) {
    /* Virtual descriptors live in a range no native fd can reach. The operation
     * itself validates slot liveness, so dispatch does not need a spinlock too. */
    return asset_vfd_slot(fd) >= 0;
}

__attribute__((noinline))
static ssize_t asset_vfd_cold_pread(int slot, int fd, void *buf, size_t count,
                                    off_t offset, unsigned int generation,
                                    const char *path, const char *operation,
                                    int *promoted_out) {
    if (promoted_out) {
        *promoted_out = 0;
    }
    const int live=g_asset_vfds[slot].live;
    ssize_t cached = asset_vfd_fetch(live, -1, (unsigned)slot, generation,
        g_asset_vfds[slot].base, g_asset_vfds[slot].length, buf, count, offset);
    if (cached >= 0 || errno != EAGAIN) return cached;
    if (!live) mcsm_lifecycle_wait_foreground();   /* as for archives: no card access while suspended */
    /* Progressive fd-exhaustion recovery; see asset_vfd_open_real(). */
    int tmp = asset_vfd_open_real(path);
    if (tmp < 0) {
        l_warn("[ASSETVFD] %s fd=%d open failed path=%s errno=%d",
               operation, fd, path, errno);
        return -1;
    }

    const ssize_t ret = asset_vfd_fetch(live, tmp, (unsigned)slot, generation,
        g_asset_vfds[slot].base, g_asset_vfds[slot].length, buf, count, offset);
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

/* Reads of game files that failed or came back short (crowd_perf.c: names_find). */
atomic_uint mcsm_asset_reads_failed;

static ssize_t asset_vfd_read_measured_body(int fd, void *buf, size_t count) {
    const int slot = asset_vfd_slot(fd);
    off_t pos = 0;
    off_t length = 0;
    off_t base = 0;
    int shared_pack = 0;
    unsigned int generation = 0;
    char path[sizeof(g_asset_vfds[0].path)];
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
    base = g_asset_vfds[slot].base;
    shared_pack = g_asset_vfds[slot].shared_pack;
    length = g_asset_vfds[slot].length;
    if (count == 0 || pos >= length) {
        asset_vfd_unlock();
        return 0;
    }
    if ((uint64_t)count > (uint64_t)(length - pos)) {
        count = (size_t)(length - pos);
    }
    generation = g_asset_vfds[slot].generation;
    const int live = g_asset_vfds[slot].live;
    const int raw_fd = g_asset_vfds[slot].raw_fd;
    if (raw_fd < 0 && !shared_pack) {
        sceClibSnprintf(path, sizeof(path), "%s", g_asset_vfds[slot].path);
    }
    /* Every path, including a cold open, owns a reference until completion. */
    g_asset_vfds[slot].busy += 1;
    g_asset_vfds[slot].last_used = ++g_asset_vfd_clock;
    asset_vfd_unlock();

    ssize_t ret;
    int promoted = 0;
#ifdef DEBUG_SOLOADER
    const uint64_t noted = mcsm_perf_now();
#endif
    if (shared_pack) {
        ret = asset_vfd_shared_pread(slot,shared_pack,buf,count,base+pos);
    } else if (raw_fd >= 0) {
        ret = asset_vfd_fetch(live, raw_fd, (unsigned)slot, generation,
            base, length, buf, count, base + pos);
    } else {
        ret = asset_vfd_cold_pread(slot, fd, buf, count, base + pos, generation,
                                   path, "read", &promoted);
    }
    const int saved_errno = errno;
    if (ret < 0 || (size_t)ret < count) atomic_fetch_add_explicit(&mcsm_asset_reads_failed, 1u, memory_order_release);
#ifdef DEBUG_SOLOADER
    mcsm_read_note(shared_pack ? (unsigned)shared_pack : ((unsigned)slot + 1u) << 16 | (generation & 0xffffu), (unsigned)(base + pos), (unsigned)count, noted);
#endif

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
        asset_vfd_close_raw(deferred_close_fd);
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

ssize_t asset_vfd_read(int fd, void *buf, size_t count) {
    const uint64_t start=mcsm_perf_begin(PERF_ASSET_READ);
    int slot = asset_vfd_slot(fd);
    if (slot >= 0) asset_cursor_lock((unsigned)slot);
    ssize_t ret=asset_vfd_read_measured_body(fd,buf,count);
    if (slot >= 0) asset_cursor_unlock((unsigned)slot);
    mcsm_perf_end(PERF_ASSET_READ,start,ret>0?(size_t)ret:0);
    return ret;
}


static ssize_t asset_vfd_pread_measured_body(int fd, void *buf, size_t count, off_t offset) {
    const int slot = asset_vfd_slot(fd);
    off_t length = 0;
    off_t base = 0;
    int shared_pack = 0;
    unsigned int generation = 0;
    char path[sizeof(g_asset_vfds[0].path)];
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
    base = g_asset_vfds[slot].base;
    shared_pack = g_asset_vfds[slot].shared_pack;
    if (count == 0 || offset >= length) {
        asset_vfd_unlock();
        return 0;
    }
    if ((uint64_t)count > (uint64_t)(length - offset)) {
        count = (size_t)(length - offset);
    }
    generation = g_asset_vfds[slot].generation;
    const int live = g_asset_vfds[slot].live;
    const int raw_fd = g_asset_vfds[slot].raw_fd;
    if (raw_fd < 0 && !shared_pack) {
        sceClibSnprintf(path, sizeof(path), "%s", g_asset_vfds[slot].path);
    }
    g_asset_vfds[slot].busy += 1;
    g_asset_vfds[slot].last_used = ++g_asset_vfd_clock;
    asset_vfd_unlock();

    ssize_t ret;
    int promoted = 0;
#ifdef DEBUG_SOLOADER
    const uint64_t noted = mcsm_perf_now();
#endif
    if (shared_pack) {
        ret = asset_vfd_shared_pread(slot,shared_pack,buf,count,base+offset);
    } else if (raw_fd >= 0) {
        ret = asset_vfd_fetch(live, raw_fd, (unsigned)slot, generation,
            base, length, buf, count, base + offset);
    } else {
        ret = asset_vfd_cold_pread(slot, fd, buf, count, base + offset, generation,
                                   path, "pread", &promoted);
    }
    const int saved_errno = errno;
    if (ret < 0 || (size_t)ret < count) atomic_fetch_add_explicit(&mcsm_asset_reads_failed, 1u, memory_order_release);
#ifdef DEBUG_SOLOADER
    mcsm_read_note(shared_pack ? (unsigned)shared_pack : ((unsigned)slot + 1u) << 16 | (generation & 0xffffu), (unsigned)(base + offset), (unsigned)count, noted);
#endif

    int deferred_close_fd = -1;
    asset_vfd_lock();
    if (g_asset_vfds[slot].generation == generation) {
        deferred_close_fd = asset_vfd_release_locked(slot, generation);
    }
    asset_vfd_unlock();
    if (deferred_close_fd >= 0) {
        asset_vfd_close_raw(deferred_close_fd);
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

ssize_t asset_vfd_pread(int fd, void *buf, size_t count, off_t offset) {
    const uint64_t start=mcsm_perf_begin(PERF_ASSET_READ);
    ssize_t ret=asset_vfd_pread_measured_body(fd,buf,count,offset);
    mcsm_perf_end(PERF_ASSET_READ,start,ret>0?(size_t)ret:0);
    return ret;
}


static off_t asset_vfd_lseek_body(int fd, off_t offset, int whence) {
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

    /* Check before addition: signed overflow can otherwise wrap a valid
     * descriptor's cursor and make subsequent bounded reads use a bad offset. */
    const uint64_t offset_max = sizeof(off_t) == sizeof(int64_t) ?
        (uint64_t)INT64_MAX : (uint64_t)INT32_MAX;
    if (offset < -base) {
        asset_vfd_unlock();
        errno = EINVAL;
        return -1;
    }
    if (offset > 0 && (uint64_t)offset > offset_max - (uint64_t)base) {
        asset_vfd_unlock();
        errno = EOVERFLOW;
        return -1;
    }
    off_t new_pos = base + offset;
    g_asset_vfds[slot].pos = new_pos;
    asset_vfd_unlock();
    return new_pos;
}

off_t asset_vfd_lseek(int fd, off_t offset, int whence) {
    int slot = asset_vfd_slot(fd);
    if (slot >= 0) asset_cursor_lock((unsigned)slot);
    off_t result = asset_vfd_lseek_body(fd,offset,whence);
    if (slot >= 0) asset_cursor_unlock((unsigned)slot);
    return result;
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
    buf->st_blocks = (length + 511) / 512;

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
    char path[PATH_MAX];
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
        close_rc = asset_vfd_close_raw(raw_fd);   /* release the cached real fd */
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

/* ★★★ 2026-08-16 — ONE FILE FOR THE PREFERENCE SET, WHATEVER DIRECTORY ASKS FOR IT.
 *
 * "Settings do not persist" and "choices vanish" have one shared cause, and it is not
 * a failed write. The engine WRITES prefs.prop correctly -- device logs show a valid
 * MSV5 property set landing on the card every SavePrefs. What fails is that the READ
 * resolves to a different place than the write, so the file that is written is never
 * the file that is opened. Choices ride along because EventLog.lua derives the event
 * log's name from GetPreferences()["Saved Game Bundle"]: a preference set that reads
 * back empty produces a degenerate log name, the session's choices go into a log the
 * save does not reference, and the next load cannot find them.
 *
 * That mismatch has now been chased through five separate engine-side mechanisms
 * (prefs_path_patch, resloc_repair, prefs_create, user_space_repair, the root/Temp
 * mirror), each addressing one link in a chain of resource-system indirection that
 * ends, eventually, in a filename. This is the same fix applied at the ONE place where
 * every one of those paths must converge whatever it decided upstream: the filesystem.
 *
 * Any open of a file NAMED prefs.prop or user.prop, from any directory, is served the
 * single canonical copy under <Temp>/ -- the one directory this port has device-proven
 * writable and the one SavePrefs already writes into. Read and write therefore address
 * the same bytes by construction, and no amount of resource-location subtlety upstream
 * can separate them again.
 *
 * Deliberately narrow, because the neighbouring .prop files are NOT interchangeable:
 *   - choice.prop is the shipped ~114KB crowd-statistics dataset. It has its own
 *     root<->Temp mirror and redirecting it would risk serving an empty placeholder.
 *   - choicestats.prop genuinely lives INSIDE the save bundle; the loose copies are a
 *     belt-and-braces seed, not the file the game reads.
 *   - game_prefs.prop is project-level, not per-user.
 * Only the two files that are unambiguously the per-user preference set are collapsed.
 *
 * Loader-internal code is unaffected: utils.c file_load/file_save/file_copy and the
 * boot reconciliation call libc and sceIo directly, never these Android wrappers, so
 * the root copy stays a real, independently-maintained backup rather than becoming an
 * alias of its own target. */
static const char *canonicalize_prefs_path(const char *path) {
    static const char k_prefs[] = DATA_PATH "Temp/prefs.prop";
    static const char k_user[]  = DATA_PATH "Temp/user.prop";

    const size_t n = strlen(path);
    /* Trailing COMPONENT, so "…/prefs.prop" matches and "…/myprefs.prop" does not.
     * Returning the caller's own pointer when the path is already canonical keeps the
     * common case identity-stable. */
    if (path_tail_component_is(path, n, "prefs.prop", sizeof("prefs.prop") - 1)) {
        return strcmp(path, k_prefs) == 0 ? path : k_prefs;
    }
    if (path_tail_component_is(path, n, "user.prop", sizeof("user.prop") - 1)) {
        return strcmp(path, k_user) == 0 ? path : k_user;
    }
    return path;
}

/* Every rewritten path belongs to this wrapper's stack frame. A rotating
 * process-wide pool can be overwritten while its reader is preempted, even
 * before a private copy. No TLS, allocation, shared counter or lock is needed.
 * Pass-through paths retain their original pointer; oversized names fail. */
static const char *remap_android_path(const char *path,char *out,size_t capacity) {
    if(!path || !out || !capacity){errno=EFAULT;return NULL;}
    /* Store constant lengths so each file probe avoids eleven strlen calls. */
#define PATH_PREFIX(value) {value,sizeof(value)-1u}
    static const struct {const char *text;size_t length;} prefixes[]={
        PATH_PREFIX("/sdcard/Android/obb/com.telltalegames.minecraft100/"),
        PATH_PREFIX("/storage/emulated/0/Android/obb/com.telltalegames.minecraft100/"),
        PATH_PREFIX("/mnt/sdcard/Android/obb/com.telltalegames.minecraft100/"),
        PATH_PREFIX("/sdcard/Android/data/com.telltalegames.minecraft100/files/"),
        PATH_PREFIX("/storage/emulated/0/Android/data/com.telltalegames.minecraft100/files/"),
        PATH_PREFIX("/data/data/com.telltalegames.minecraft100/files/"),
        PATH_PREFIX(DATA_PATH "Android/obb/com.telltalegames.minecraft100/"),
        PATH_PREFIX(DATA_PATH "Android/data/com.telltalegames.minecraft100/files/"),
        PATH_PREFIX("/sdcard/"), PATH_PREFIX("/storage/emulated/0/"), PATH_PREFIX("/mnt/sdcard/")
    };
#undef PATH_PREFIX
    const char *tail=path,*root="";
    for(unsigned i=0;i<sizeof(prefixes)/sizeof(prefixes[0]);++i) {
        size_t n=prefixes[i].length;
        if(!strncmp(path,prefixes[i].text,n)){tail=path+n;root=DATA_PATH;break;}
    }
    if(tail==path && !strstr(path,"//")) {
        if(strlen(path)>=capacity){errno=ENAMETOOLONG;return NULL;}
        return path;
    }
    size_t used=0;
    const char *parts[]={root,tail};
    for(unsigned i=0;i<2;++i)for(const char *r=parts[i];*r;++r) {
        if(*r=='/' && used && out[used-1]=='/')continue;
        if(used>=capacity-1){errno=ENAMETOOLONG;return NULL;}
        out[used++]=*r;
    }
    out[used]=0;return out;
}

/* ★★★ 2026-08-17 — CANONICALISATION BELONGS ON CONTENT VERBS ONLY. THIS IS A FIX.
 *
 * canonicalize_prefs_path() says "these two names denote the same bytes", and that is
 * exactly right for reading and writing. It is CATASTROPHIC for the namespace verbs,
 * and it was previously applied to all of them, because remap_android_path() is the
 * shared remapper behind open, stat, access, truncate, chmod, utime AND unlink, remove,
 * rename, rmdir, mkdir, opendir, chdir, realpath.
 *
 * Two concrete ways that destroyed settings, both of which look exactly like the
 * reported "settings sometimes don't save":
 *
 *   unlink("<anywhere>/prefs.prop")
 *       The engine tidying up a stale or scratch copy under some other directory was
 *       silently redirected onto <Temp>/prefs.prop and DELETED THE LIVE PREFERENCE SET.
 *
 *   rename("<dirA>/prefs.prop", "<dirB>/prefs.prop")
 *       Both sides canonicalise to the same string, so this became rename(X, X). Vita's
 *       rename REFUSES AN EXISTING DESTINATION (see the note in init.c save_backup_one,
 *       which has to remove() first for exactly this reason), so it returns -1 and the
 *       engine sees a failed save commit. Telltale commits saves by writing a temp file
 *       and renaming it into place, so this is on the save path by construction, and it
 *       fires only for whichever code path happens to name both ends "prefs.prop" --
 *       which is precisely the intermittency in "not ALWAYS saving correctly".
 *
 * So: content verbs use remap_content_path(), namespace verbs use remap_android_path().
 * The default name is the SAFE one, so a new wrapper that forgets to choose gets the
 * conservative behaviour rather than the destructive one. */
static const char *remap_content_path(const char *path,char *out,size_t capacity) {
    const char *remapped = remap_android_path(path,out,capacity);
    return remapped ? canonicalize_prefs_path(remapped) : remapped;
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

/* Open-family wrappers retain their owned path through blocking IO and save
 * tracking. Content canonicalization is separate from namespace operations. */
static const char *resolve_open_path(const char *in, char *out, size_t out_sz,
                                     int creating) {
    const char *mapped=remap_content_path(in,out,out_sz);
    if(!mapped)return NULL;
    if(mapped!=out)memcpy(out,mapped,strlen(mapped)+1);
    if (creating) {
        ensure_parent_dirs_for_path(out, 0777);
    }
    const char *virtual_file = ensure_android_virtual_file(out);
    if (virtual_file) {
        sceClibSnprintf(out, out_sz, "%s", virtual_file);
    }
    return out;
}

/* Minimal fopen-mode -> open()-flags mapping, used only by fopen_soloader's fd-pressure
 * rescue path. It has to be right about the access mode and about creation/truncation;
 * everything else stdio layers on top itself. */
static int mode_to_oflag(const char *mode) {
    if (!mode) {
        return O_RDONLY;
    }
    const int plus = strchr(mode, '+') != NULL;
    switch (mode[0]) {
    case 'w': return (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC;
    case 'a': return (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND;
    case 'r':
    default:  return plus ? O_RDWR : O_RDONLY;
    }
}

/* The close-time durability barrier for a stdio save stream, shared by fclose_soloader
 * and freopen_soloader. Both must agree on it: it is the single thing that decides
 * whether a save survives a force-quit, and two copies of it is two chances to fix only
 * one. Reports success (flush and sync both clean) so the caller can decide whether the
 * written bytes are visible enough to mirror. */
static int savedata_flush_and_sync(FILE *f, const char *path, const char *what) {
#ifdef USE_SCELIBC_IO
    const int prior_error = sceLibcBridge_ferror(f);
    const int flush_rc = sceLibcBridge_fflush(f);
    const int flush_error = errno;
    const int fd = sceLibcBridge_fileno(f);
#else
    const int prior_error = ferror(f);
    const int flush_rc = fflush(f);
    const int flush_error = errno;
    const int fd = fileno(f);
#endif
    const int sync_rc = (flush_rc == 0 && fd >= 0) ? savedata_sync_fd(fd) : -1;
    const int error=flush_rc!=0?flush_error:errno;
    if (flush_rc != 0 || fd < 0) savedata_error(&save_sync_failed,error);
    l_info("SAVEIO %s durability path=%s fflush=%d fsync=%d",
           what, path, flush_rc, sync_rc);
    if (flush_rc!=0 || sync_rc!=0) errno=error?error:EIO;
    if(prior_error){errno=EIO;return 0;}
    return flush_rc == 0 && sync_rc == 0;
}

FILE * fopen_soloader(const char * filename, const char * mode) {
    if(!mode){errno=EINVAL;return NULL;}
    char filename_copy[1024];
    filename = resolve_open_path(filename, filename_copy, sizeof(filename_copy),
                                 mode && (strchr(mode, 'w') || strchr(mode, 'a')));
    if (!filename) {
        return NULL;
    }
    const int reservation=savedata_reserve(filename,1);
    if (reservation<0) return NULL;
    if (reservation==1 && !(mode && mode[0]=='r' && !strchr(mode,'+'))) mcsm_page_stdio(filename);

#ifdef USE_SCELIBC_IO
    FILE* ret = sceLibcBridge_fopen(filename, mode);
#else
    FILE* ret = mode && mode[0]=='r' && !strchr(mode,'+')
        ? mcsm_data_fopen(filename) : fopen(filename, mode);
#endif
    if (!ret && (errno == EMFILE || errno == ENFILE)) {
        /* stdio is another entry into the same process fd table.  Without recovery,
         * a preference/event save that happens during a chapter-streaming burst can
         * fail even though every cached archive fd is reclaimable.
         *
         * ★ THIS MUST MATCH open_soloader(), NOT BE A SHORTER VERSION OF IT. It used to
         * stop after the trim ladder, with neither the bounded wait window nor the
         * breaker re-arm — so a save opened through stdio gave up while the identical
         * save opened through open() would have waited a few milliseconds and succeeded.
         * Saves go through BOTH, which is one more way "sometimes" gets into the report. */
        static const unsigned int targets[] = { 8u, 0u };
        for (unsigned int i = 0; i < sizeof(targets) / sizeof(targets[0]) && !ret; ++i) {
            asset_vfd_trim_cached_fds(targets[i]);
#ifdef USE_SCELIBC_IO
            ret = sceLibcBridge_fopen(filename, mode);
#else
            ret = mode && mode[0]=='r' && !strchr(mode,'+')
                ? mcsm_data_fopen(filename) : fopen(filename, mode);
#endif
            if (!ret && errno != EMFILE && errno != ENFILE) break;
        }
        if (!ret && (errno == EMFILE || errno == ENFILE)) {
            /* Borrow the archive path's bounded, breaker-guarded window: it opens a real
             * descriptor, which we then adopt as a FILE. */
            const int rescued = asset_vfd_wait_for_fd(filename, mode_to_oflag(mode), 0666);
            if (rescued >= 0) {
#ifdef USE_SCELIBC_IO
                ret = sceLibcBridge_fdopen(rescued, mode);
#else
                ret = fdopen(rescued, mode);
#endif
                if (!ret) {
                    close(rescued);
                } else {
                    l_warn("fopen(%s) recovered a descriptor through the fd-pressure "
                           "wait window", filename);
                }
            }
        }
        if (ret) {
            asset_vfd_recovery_rearm();
        }
    }

    if (ret)
        l_debug("fopen(%s, %s): %p", filename, mode, ret);
    else
        l_warn("fopen(%s, %s): %p", filename, mode, ret);

    if (reservation==1) savedata_track_file(filename, ret, mode, 0);
    savedata_release_reservation(reservation,1);
    return ret;
}

/* The engine imports fdopen directly.  Leaving it bound to libc transferred a
 * tracked save descriptor into a FILE without transferring our ownership record:
 * fclose then closed the underlying fd behind close_soloader's back, leaving a
 * stale table entry and skipping the durability barrier entirely. */
FILE * fdopen_soloader(int fd, const char *mode) {
    if(!mode){errno=EINVAL;return NULL;}
    if(asset_vfd_is(fd)) {
        if(!mode || mode[0]!='r' || strchr(mode,'+')){errno=EROFS;return NULL;}
        return mcsm_data_fdopen(fd);
    }
    char savedata_path[1024];
    int did_write = 0;
    const int tracked=savedata_snapshot_fd(fd,savedata_path,sizeof(savedata_path),&did_write);
    const int reservation=tracked?savedata_reserve(savedata_path,1):0;
    if (reservation<0) return NULL; /* caller retains fd and its durability record */
    if (tracked && savedata_cut_to_length(fd, did_write < 0)) {
        const int error=errno?errno:EIO;
        savedata_release_reservation(reservation,1);
        errno=error;
        return NULL;
    }
#ifdef USE_SCELIBC_IO
    FILE *ret = sceLibcBridge_fdopen(fd, mode);
#else
    FILE *ret = fdopen(fd, mode);
#endif
    if (!ret) {
        savedata_release_reservation(reservation,1);
        l_warn("fdopen(%d, %s) failed errno=%d", fd, mode ? mode : "(null)", errno);
        return NULL; /* fd is still owned by the caller and remains tracked */
    }

    if (tracked) {
        /* Preserve a dirty descriptor even if the supplied stdio mode is read-only.
         * That combination is unusual, but losing an already-completed save write
         * merely because fdopen used a narrower mode would be a durability bug. */
        if (did_write || mode[0]!='r' || strchr(mode,'+') || mcsm_page_closing(savedata_path,fd))
            mcsm_page_stdio(savedata_path);
        savedata_track_file(savedata_path, ret, mode, did_write);
        /* fclose owns the descriptor from here.  Remove the fd record now so its
         * integer cannot become a stale alias after libc closes and reuses it. */
        savedata_untrack_fd(fd);
        l_info("SAVEIO fdopen transferred fd=%d -> FILE=%p path=%s", fd, ret,
               savedata_path);
    }
    savedata_release_reservation(reservation,1);
    return ret;
}

/* freopen both closes the old stream and opens a new pathname inside libc, so it
 * bypasses both close_soloader and fopen_soloader unless wrapped as one operation. */
FILE * freopen_soloader(const char *filename, const char *mode, FILE *stream) {
    if(!mode || !stream){errno=EINVAL;return NULL;}
    char mapped_copy[1024];
    const char *mapped=filename?resolve_open_path(filename,mapped_copy,sizeof(mapped_copy),
        strchr(mode,'w') || strchr(mode,'a')):NULL;
    if(filename && !mapped)return NULL;
    char old_savedata_path[1024] = {0};
    int old_write_capable = 0;
    const int was_tracked=savedata_snapshot_file(stream,old_savedata_path,sizeof(old_savedata_path),&old_write_capable);
    const int reservation=savedata_reserve(mapped?mapped:(was_tracked?old_savedata_path:NULL),1);
    if (reservation<0) return NULL; /* freopen has not closed or truncated anything */
    const int old_is_savedata = was_tracked;

    int old_is_durable = 0;
    if (old_is_savedata && old_write_capable<0) {
        savedata_release_reservation(reservation,1);
        errno=-old_write_capable;
        return NULL;
    }
    if (old_is_savedata && old_write_capable) {
        old_is_durable = savedata_flush_and_sync(stream, old_savedata_path, "freopen old-stream");
        if (!old_is_durable) {
            const int error=errno?errno:EIO;
            savedata_release_reservation(reservation,1);
            errno=error;return NULL; /* original stream and tracking still owned */
        }
    }
    if (old_is_savedata) savedata_take_file(stream,NULL,0,NULL);
    if (reservation==1 && (mode[0]!='r' || strchr(mode,'+'))) mcsm_page_stdio(mapped?mapped:old_savedata_path);

#ifdef USE_SCELIBC_IO
    FILE *ret = sceLibcBridge_freopen(mapped, mode, stream);
#else
    FILE *ret = freopen(mapped, mode, stream);
#endif

    /* POSIX freopen closes the old stream even when opening the replacement fails.
     * Our pre-flush/fsync completed before that close, so publish a prefs mirror only
     * when those durability steps succeeded. */
    if (old_is_durable) {
        mcsm_sync_prefs_after_close(old_savedata_path);
    }
    if (ret) {
        if (mapped && reservation==1) {
            savedata_track_file(mapped, ret, mode, 0);
        } else if (!mapped && old_is_savedata) {
            /* ★ freopen(NULL, mode, stream) is the legal POSIX "reopen the SAME file
             * with a new mode" form. savedata_take_file() above already removed this
             * stream's record, so without re-tracking it here the stream stayed live but
             * UNTRACKED -- and its eventual fclose skipped the fsync and the preference
             * mirror entirely. A save whose stream had ever been mode-changed silently
             * lost its durability barrier, which is exactly the shape of "saves
             * sometimes don't stick". The path is unchanged, so reuse the old one. */
            savedata_track_file(old_savedata_path, ret, mode, old_write_capable);
            l_info("SAVEIO freopen(NULL) re-tracked FILE=%p path=%s", ret,
                   old_savedata_path);
        }
    }
    savedata_release_reservation(reservation,1);
    if (!ret) {
        l_warn("freopen(%s, %s, %p) failed errno=%d",
               mapped ? mapped : "(null)", mode ? mode : "(null)", stream, errno);
    } else {
        l_debug("freopen(%s, %s, %p) -> %p", mapped,
                mode ? mode : "(null)", stream, ret);
    }
    return ret;
}

int open_soloader(const char * path, int oflag, ...) {
    /* creating=0: O_CREAT is not parsed until the varargs below, so this wrapper makes
     * its own ensure_parent_dirs_for_path() call once it knows. See resolve_open_path()
     * for why the private copy is mandatory. */
    char path_copy[1024];
    path = resolve_open_path(path, path_copy, sizeof(path_copy), 0);
    if (!path) {
        /* Preserve the resolver's EFAULT or ENAMETOOLONG. */
        return -1;
    }

    /* Not a virtual file (nothing in the table rewrites to this name), so a surviving
     * "/dev/urandom" is the real request. */
    if (strcmp(path, "/dev/urandom") == 0) {
        return open_soloader("app0:/urandom", oflag);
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

    const int requested_status=oflag;
    oflag = oflags_bionic_to_newlib(oflag);
    if((oflag & O_ACCMODE)==O_RDONLY && !(oflag & (O_CREAT|O_TRUNC|O_APPEND))) {
        char physical[544];off_t base,length;
        int fd=asset_vfd_open_mod_file(path);
        if(fd>=0 || mcsm_data_lookup(path,physical,sizeof(physical),&base,&length)) {
            if (fd<0) fd=asset_vfd_open_resolved(physical,base,length);
            if (fd>=0) {
                if (requested_status&(BIONIC_O_NONBLOCK|BIONIC_O_APPEND)) (void)fcntl_soloader(fd,4,requested_status);
                if (requested_status&0x80000) (void)fcntl_soloader(fd,2,1);
            }
            return fd;
        }
    }
    if((oflag & O_ACCMODE)==O_RDONLY && !(oflag & (O_CREAT|O_TRUNC|O_APPEND))) {
        int fd=asset_vfd_open_checkpoint(path);
        if (fd<0) fd=asset_vfd_open_page(path);
        if (fd>=0) {
            if (requested_status&(BIONIC_O_NONBLOCK|BIONIC_O_APPEND)) (void)fcntl_soloader(fd,4,requested_status);
            if (requested_status&0x80000) (void)fcntl_soloader(fd,2,1);
            return fd;
        }
    } else asset_vfd_sync_path(path);
    const int reservation=savedata_reserve(path,0);
    if (reservation<0) return -1;
    const int asked=oflag,writes=(oflag&(O_WRONLY|O_RDWR|O_CREAT|O_TRUNC))!=0;
    if (reservation==1 && writes) mcsm_page_change(path);
    oflag=savedata_open_flags(oflag,reservation==1);
    int ret = open(path, oflag, mode);
    if (ret < 0 && (errno == EMFILE || errno == ENFILE)) {
        /* Save/event/property opens need the same progressive recovery as archive
         * opens.  A single trim-to-8 retry still lost writes during concurrent
         * transition bursts.  Drop all idle cache fds, then allow transient worker
         * descriptors a short bounded time to close. */
        static const unsigned int targets[] = { 8u, 0u };
        for (unsigned int i = 0; i < sizeof(targets) / sizeof(targets[0]); ++i) {
            asset_vfd_trim_cached_fds(targets[i]);
            ret = open(path, oflag, mode);
            if (ret >= 0 || (errno != EMFILE && errno != ENFILE)) break;
        }
        /* Bounded and breaker-guarded, exactly like the archive path — a save or
         * property open must not sit here for 64ms per attempt while the table is
         * sustainedly full. See asset_vfd_wait_for_fd(). */
        if (ret < 0 && (errno == EMFILE || errno == ENFILE)) {
            ret = asset_vfd_wait_for_fd(path, oflag, mode);
        }
        if (ret >= 0) asset_vfd_recovery_rearm();
    }
    if (ret>=0 && (requested_status&0x80000)) (void)fcntl(ret,F_SETFD,FD_CLOEXEC);
    if (ret >= 0)
        l_debug("open(%s, %x): %i", path, oflag, ret);
    else if (errno!=ENOENT && errno!=ENOTDIR)
        l_warn("open(%s, %x): %i errno=%d", path, oflag, ret, errno);
#ifdef DEBUG_SOLOADER
    obb_track_fd(path, ret);
#endif
    if (reservation==1) {
        const int error=errno;
        savedata_track_fd(path, ret, asked, oflag!=asked);
        mcsm_page_opened(path, ret, writes);
        errno=error;
    }
    savedata_release_reservation(reservation,0);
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
    char tmp[1024];
    const char *rp = remap_android_path(path,tmp,sizeof(tmp));
    if(!rp)return -1;
    if(rp!=tmp)memcpy(tmp,rp,strlen(rp)+1);
    size_t len = strlen(tmp);
    if(!len){errno=ENOENT;return -1;}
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
        struct stat st;
        if(stat(tmp,&st)==0 && S_ISDIR(st.st_mode))r=0;
        else errno=EEXIST;
    }
    if (r == 0) {
        l_debug("mkdir(%s) ok", tmp);
    } else {
        l_warn("mkdir(%s) failed errno=%d", tmp, errno);
    }
    return r;
}

static int sync_commit_path(const char *path, const char *phase) {
    /* The last step of a save: makes room when files have run out, like every other open. */
    int fd = asset_fd_open(path);
    if (fd < 0) {
        l_warn("SAVEIO %s could not open %s for durability errno=%d", phase, path, errno);
        return 0;
    }
    const int sync_rc = savedata_sync_fd(fd);
    const int saved_errno = sync_rc!=0?(errno?errno:EIO):0;
    const int close_rc = close(fd);
    const int close_error=close_rc!=0?(errno?errno:EIO):0;
    if (sync_rc != 0 || close_rc != 0) {
        l_warn("SAVEIO %s durability failed for %s fsync=%d close=%d errno=%d",
               phase, path, sync_rc, close_rc, saved_errno?saved_errno:close_error);
        errno=saved_errno?saved_errno:close_error;
        return 0;
    }
    return 1;
}

/* ☠ NAMESPACE VERB — deliberately NOT remap_content_path(). Canonicalising both ends
 * made rename("<dirA>/prefs.prop", "<dirB>/prefs.prop") into rename(X, X), which Vita
 * refuses because the destination exists, so a save commit failed. See the block above
 * remap_content_path(). */
int rename_soloader(const char *oldp, const char *newp) {
    if (!oldp || !newp) { errno=EFAULT; return -1; }
    /* Each namespace operand stays private throughout commit and rollback. */
    char a[1024];
    const char *old_name=remap_android_path(oldp,a,sizeof(a));
    if(!old_name)return -1;
    if(old_name!=a)memcpy(a,old_name,strlen(old_name)+1);
    char b[1024];
    const char *new_name=remap_android_path(newp,b,sizeof(b));
    if(!new_name)return -1;
    if(new_name!=b)memcpy(b,new_name,strlen(new_name)+1);
    if (!strcmp(a,b)) { struct stat existing; return stat(a,&existing); }
    ensure_parent_dirs_for_path(b, 0777);
    const int save_commit = path_is_savedata_bundle(a) || path_is_savedata_bundle(b);
    if (save_commit) mcsm_save_transaction_lock();
    /* Telltale commonly writes `name.new`/`name.tmp`, closes it, then renames it over
     * the real save.  Those sidecars do not have a save extension and therefore were
     * not tracked by close_soloader; without this barrier the rename could publish
     * bytes that vanished on an immediate LiveArea force-quit. */
    int source_durable = 1;
    if (save_commit) source_durable = sync_commit_path(a, "pre-rename");
    if (!source_durable) {
        /* Preserve the previous save and the new sidecar for a native retry.
         * Publishing a replacement after a failed barrier hid lost choices. */
        savedata_error(&save_rename_failed,errno);
        const int error=errno;
        mcsm_save_transaction_unlock();errno=error;
        return -1;
    }
    asset_vfd_sync_path(a);asset_vfd_sync_path(b);
    mcsm_page_change(a);mcsm_page_change(b);
    char rollback[1024]={0};
    int preserved_previous=0;
    int r = rename(a, b);
    if (r != 0 && save_commit && errno == EEXIST) {
        /* Preserve the live generation on filesystems without overwrite-rename.
         * Never unlink the player's save to make room. The boot recovery scanner
         * already recognizes .old, including a missing live destination. */
        const int original_error=errno;
        struct stat source_stat,destination_stat,backup_stat;
        if (snprintf(rollback,sizeof(rollback),"%s.old",b)<(int)sizeof(rollback) &&
            strcmp(a,rollback) && stat(a,&source_stat)==0 && S_ISREG(source_stat.st_mode) &&
            stat(b,&destination_stat)==0 && S_ISREG(destination_stat.st_mode) &&
            stat(rollback,&backup_stat)!=0 && errno==ENOENT) {
            if (rename(b,rollback)==0) {
                preserved_previous=1;
                r=rename(a,b);
                if (r!=0) {
                    const int commit_error=errno;
                    (void)rename(rollback,b); /* failed rollback leaves .old recoverable */
                    errno=commit_error;
                }
            }
        } else errno=original_error;
    }
    if (r == 0) {
        asset_vfd_sync_path(b);
        l_debug("rename(%s -> %s) ok", a, b);
        if (save_commit) {
            const int destination_durable = sync_commit_path(b, "post-rename");
            const int destination_error=errno;
            l_info("SAVEIO rename commit %s -> %s source-sync=%d destination-sync=%d",
                   a, b, source_durable, destination_durable);
            if (destination_durable) {
                if(preserved_previous)remove(rollback);
                /* Covers a preference file committed by rename instead of by a tracked
                 * direct close.  Non-preference save names return immediately. */
            } else {
                savedata_error(&save_rename_failed,destination_error);
                mcsm_save_transaction_unlock();
                errno=destination_error?destination_error:EIO;
                return -1;
            }
        }
    } else {
        if (save_commit) savedata_error(&save_rename_failed,errno);
        l_warn("rename(%s -> %s) failed errno=%d", a, b, errno);
    }
    if (save_commit) {
        const int error=errno;
        mcsm_save_transaction_unlock();errno=error;
        if (r==0) mcsm_sync_prefs_after_close(b);
    }
    return r;
}

/* ☠ NAMESPACE VERB — see rename_soloader(). Canonicalising here turned the removal of
 * any other directory's prefs.prop into the deletion of the live preference set. */
/* A new game uses the names of the one it replaces. The backup of a deleted save
 * stays on the card, but under a name that is never restored: a checkpoint cut off
 * in the new game would otherwise come back as one of the old game. The settings
 * are no part of a slot and keep theirs. */
static void retire_save_backup(const char *path) {
    const char *const name=strrchr(path,'/');
    if(!name || name-path<5 || strncmp(name-5,"/Temp",5) || path_has_extension(path,".prop"))return;
    char backup[1040],retired[1048];
    struct stat st;
    /* Earlier versions wrote into User/Temp. Migration leaves that copy
     * alone while a newer slot exists. After explicit deletion it must no
     * longer qualify for migration, even if there is no normal backup yet. */
    if (name-path == sizeof(DATA_PATH "Temp")-1 &&
        !strncmp(path,DATA_PATH "Temp/",sizeof(DATA_PATH "Temp/")-1) &&
        strlen(name+1)<128) {
        snprintf(backup,sizeof(backup),DATA_PATH "User/Temp/%.127s",name+1);
        if (!stat(backup,&st) && S_ISREG(st.st_mode)) {
            int moved=0;
            for (unsigned i=1;i<=100;i++) {
                if (i==1) snprintf(retired,sizeof(retired),"%s.gone",backup);
                else snprintf(retired,sizeof(retired),"%.512s.%u.gone",backup,i);
                if (!stat(retired,&st)) continue;
                if (errno==ENOENT) moved=rename(backup,retired)==0;
                break;
            }
            if (!moved) l_warn("SAVEIO: could not set the legacy save %s aside",backup);
        }
    }
    const int n=snprintf(backup,sizeof(backup),"%.*s/backup%s",(int)(name-path),path,name);
    if(n<=0 || (size_t)n>=sizeof(backup))return;
    snprintf(retired,sizeof(retired),"%s.gone",backup);
    if(stat(backup,&st)<0)return;
    (void)unlink(retired); /* rename does not replace a file here */
    if(rename(backup,retired)<0)l_warn("SAVEIO: could not set the backup %s aside",backup);
}
/* Successful explicit deletion must not be undone by the next boot's
 * interrupted-replacement recovery, nor by a restore into a later game. Never
 * touch staging files when the engine is merely removing a temporary name. */
static int delete_save_path(const char *path, int use_unlink) {
    const int save=path_is_savedata_bundle(path) &&
        (path_has_extension(path,".estore") || path_has_extension(path,".epage") ||
         path_has_extension(path,".bundle") || path_has_extension(path,".prop"));
    asset_vfd_sync_path(path);
    if(save){mcsm_page_change(path);mcsm_save_transaction_lock();}
    int rc=use_unlink ? unlink(path) : remove(path);
    int err=errno;
    if(save && !rc) {
        /* Never remove .tmp/.new here: remove-then-rename may still be
         * publishing one of them as the new live save. */
        char side[1030];
        int n=snprintf(side,sizeof(side),"%s.old",path);
        if(n>0 && (size_t)n<sizeof(side) && unlink(side)<0 && errno!=ENOENT)
            l_warn("SAVEIO: could not retire %s",side);
        retire_save_backup(path);
    }
    if(save)mcsm_save_transaction_unlock();
    errno=err;
    return rc;
}

int unlink_soloader(const char *path) {
    char mapped[1024];
    const char *rp = remap_android_path(path,mapped,sizeof(mapped));
    if(!rp)return -1;
    int r = delete_save_path(rp,1);
    if (r != 0) {
        l_debug("unlink(%s) errno=%d", rp, errno);
    } else if (path_is_savedata_bundle(rp)) {
        /* Deletions of save-shaped files are rare and are the one operation nothing can
         * undo, so they are never silent. */
        l_info("SAVEIO unlink %s", rp);
    }
    return r;
}

/* ☠ NAMESPACE VERB — see unlink_soloader(). */
int remove_soloader(const char *path) {
    char mapped[1024];
    const char *rp = remap_android_path(path,mapped,sizeof(mapped));
    if(!rp)return -1;
    int r = delete_save_path(rp,0);
    if (r != 0) {
        l_debug("remove(%s) errno=%d", rp, errno);
    } else if (path_is_savedata_bundle(rp)) {
        l_info("SAVEIO remove %s", rp);
    }
    return r;
}

int rmdir_soloader(const char *path) {
    char mapped[1024];
    const char *rp=remap_android_path(path,mapped,sizeof(mapped));
    return rp?rmdir(rp):-1;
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
    /* CONTENT: "does the preference set exist?" must answer for the canonical copy,
     * whichever directory the engine asks about. */
    char mapped[1024];
    path=remap_content_path(path,mapped,sizeof(mapped));
    if(!path)return -1;
    if(access(path,amode)==0)return 0;
    if(!(amode & (W_OK|X_OK))) { struct stat st; if(mcsm_data_stat_missing(path,&st,errno)==0)return 0; }
    return -1;
}

int chmod_soloader(const char *path, mode_t mode) {
    char mapped[1024];
    const char *rp = remap_content_path(path,mapped,sizeof(mapped));
    if(!rp)return -1;   /* CONTENT: attributes of the same file */
    int r = chmod(rp, mode);
    if (r != 0) {
        l_debug("chmod(%s) errno=%d", rp, errno);
    }
    return r;
}

int truncate_soloader(const char *path, off_t length) {
    /* CONTENT: same file, same bytes -- this is O_TRUNC by another name. */
    char mapped[1024];
    const char *rp = remap_content_path(path,mapped,sizeof(mapped));
    if(!rp)return -1;
    mcsm_page_change(rp);
    int r = truncate(rp, length);
    if (r != 0) {
        l_warn("truncate(%s, %lld) failed errno=%d", rp, (long long)length, errno);
    } else if (path_is_savedata_bundle(rp)) {
        l_info("SAVEIO truncate path=%s len=%lld", rp, (long long)length);
    }
    return r;
}

int ftruncate_soloader(int fd, off_t length) {
    (void)savedata_new_length(fd, 0, 1);
    int r = ftruncate(fd, length);
    if (savedata_mark_write_fd(fd, r == 0 ? 1 : -(errno>0?errno:EIO))) {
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
    if (!path || !buf) { errno = EFAULT; return -1; }
    char mapped[1024];
    path = remap_content_path(path,mapped,sizeof(mapped));
    if(!path)return -1;   /* CONTENT: size/mtime of the canonical copy */

    struct stat st;
    int res = lstat(path, &st);
    if(res<0)res=mcsm_data_stat_missing(path,&st,errno);
    if (res == 0) {
        stat_newlib_to_bionic(&st, buf);
    }
    l_debug("lstat(%s): %i size=%lld", path, res, res == 0 ? (long long)buf->st_size : -1LL);
    return res;
}

char *realpath_soloader(const char *path, char *resolved_path) {
    char mapped[1024];
    const char *rp = remap_android_path(path,mapped,sizeof(mapped));
    if(!rp)return NULL;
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
    char mapped[1024];
    const char *rp = remap_android_path(path,mapped,sizeof(mapped));
    if(!rp)return -1;
    int r = chdir(rp);
    if (r != 0) {
        l_debug("chdir(%s) errno=%d", rp ? rp : "(null)", errno);
    }
    return r;
}

int utime_soloader(const char *path, const struct utimbuf *times) {
    char mapped[1024];
    const char *rp = remap_content_path(path,mapped,sizeof(mapped));
    if(!rp)return -1;   /* CONTENT: timestamps of the same file */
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
    ssize_t r = write(fd, buf, count);
    if (r > 0 && savedata_new_length(fd, 0, 0) >= 0) {
        const off_t position = lseek(fd, 0, SEEK_CUR);
        if (position < r) {
            /* The write reached storage, but its end is unknown. Never cut to
             * the previous offset or advertise this save as durable. */
            const int error = position < 0 && errno > 0 ? errno : EIO;
            (void)savedata_new_length(fd, 0, 1);
            (void)savedata_mark_write_fd(fd, -error);
        } else (void)savedata_new_length(fd, position, 0);
    }
    savedata_note_write_soloader(fd, r, count, "write");
    return r;
}

void savedata_note_reach_soloader(int fd, off_t reach) {
    (void)savedata_new_length(fd, reach, 0);
}

void savedata_note_write_soloader(int fd, ssize_t result, size_t requested,
                                  const char *operation) {
    /* Single locked pass: test membership and set the dirty flag together. */
    const int saved_errno=errno;
    const int failure=result<0 ? (saved_errno>0?saved_errno:EIO) :
                      ((size_t)result<requested ? EIO : 0);
    if (savedata_mark_write_fd(fd, failure ? -failure : result > 0)) {
        if (result < 0 || (size_t)result < requested)
            savedata_error(&save_short_writes,result<0?errno:EIO);
        if (result >= 0) {
            l_info("SAVEIO %s fd=%d count=%u -> %d",
                   operation ? operation : "write", fd, (unsigned)requested, (int)result);
        } else {
            l_warn("SAVEIO %s fd=%d count=%u failed errno=%d",
                   operation ? operation : "write", fd, (unsigned)requested, errno);
        }
    }
    errno=saved_errno;
}

off_t lseek_soloader(int fd, off_t offset, int whence) {
    if (asset_vfd_is(fd)) {
        return asset_vfd_lseek(fd, offset, whence);
    }

    if (whence == SEEK_END) {
        const off_t end = savedata_new_length(fd, 0, 0);
        if (end >= 0) { offset += end; whence = SEEK_SET; }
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
        const int rc = asset_vfd_fstat(fd, buf);
        char live_path[sizeof(g_asset_vfds[0].path)];
        const int slot = rc ? -1 : asset_vfd_snapshot(fd, live_path, sizeof(live_path), NULL, NULL);
        struct stat live_stat;
        /* A save has a real modification time; an archive slice does not. */
        if (slot >= 0 && g_asset_vfds[slot].live && stat(live_path, &live_stat) == 0)
            stat_newlib_to_bionic(&live_stat, buf);
        return rc;
    }

    struct stat st;
    int res = fstat(fd, &st);

    if (res == 0) {
        const off_t end = savedata_new_length(fd, 0, 0);
        if (end >= 0) st.st_size = end;
        stat_newlib_to_bionic(&st, buf);
    }

    l_debug("fstat(%i): %i size=%lld", fd, res, res == 0 ? (long long)buf->st_size : -1LL);
    return res;
}

int stat_soloader(const char * path, stat64_bionic * buf) {
    if (!path || !buf) { errno = EFAULT; return -1; }

    /* CONTENT: the engine stats the preference set to decide whether it exists and how
     * big it is; that question is about the canonical copy. */
    char mapped[1024];
    path = remap_content_path(path,mapped,sizeof(mapped));
    if(!path)return -1;

    const char *virtual_file = ensure_android_virtual_file(path);
    if (virtual_file) {
        path = virtual_file;
    }

    struct stat st;
    int res = mcsm_data_stat(path, &st);

    if (res == 0)
        stat_newlib_to_bionic(&st, buf);

    l_debug("stat(%s): %i size=%lld", path, res, res == 0 ? (long long)buf->st_size : -1LL);
    return res;
}

int fclose_soloader(FILE * f) {
    char savedata_path[1024] = {0};
    int write_capable = 0;
    const int is_savedata = savedata_take_file(f, savedata_path,
                                                sizeof(savedata_path), &write_capable);
    int is_durable = 0;
    if (is_savedata && write_capable) {
        is_durable = savedata_flush_and_sync(f, savedata_path, "stdio");
        if(write_capable<0){is_durable=0;errno=-write_capable;}
    }
    const int durability_error=(!is_durable && is_savedata && write_capable)
        ? (errno?errno:EIO) : 0;
#ifdef USE_SCELIBC_IO
    int ret = sceLibcBridge_fclose(f);
#else
    int ret = fclose(f);
#endif

    if (is_durable && ret == 0) {
        mcsm_sync_prefs_after_close(savedata_path);
    }
    if (is_savedata && (ret != 0 || durability_error)) {
        const int error=durability_error?durability_error:(errno?errno:EIO);
        savedata_error(&save_close_failed,error);
        errno=error;
        return EOF; /* stream is closed; do not report a failed save as success */
    }

    l_debug("fclose(%p): %i", f, ret);
    return ret;
}

int close_soloader(int fd) {
    if (asset_vfd_is(fd)) {
        return asset_vfd_close(fd);
    }

    char savedata_path[1024];
    int did_write = 0;
    int is_savedata = savedata_snapshot_fd(fd, savedata_path, sizeof(savedata_path), &did_write);
    if (is_savedata) {
        if (savedata_cut_to_length(fd, did_write < 0) && did_write >= 0) did_write = -(errno > 0 ? errno : EIO);
        /* Untrack before close: once close returns another thread may immediately
         * reuse this integer fd, and late cleanup would delete the new record. */
        savedata_untrack_fd(fd);
    }
    /* ★ 2026-08-06 — FSYNC RESTORED.
     *
     * 1.10 dropped this on the grounds that Telltale commits saves through a
     * temp-file/rename flow and close() already releases the file. On a console
     * that is only true if the process gets to exit cleanly. This one does not:
     * players are force-quitting from the LiveArea/PS menu whenever the game
     * wedges, which is precisely when unflushed memory-card writes are lost.
     * That is the "choices survive two or three reboots and then vanish, then
     * the next set of choices does the same" report -- writes landing sometimes
     * and not others, exactly the signature of a missing durability barrier.
     *
     * This is NOT the unconditional barrier the removal describes: it fires only
     * for a fd that (a) is tracked savedata and (b) actually wrote. A read-only
     * open, and the resource probes the game does constantly, never reach it. */
    int durable = !did_write;
    int durability_error=did_write<0 ? -did_write : 0;
    if (is_savedata && did_write) {
        const int frc = savedata_sync_fd(fd);
        durable = (frc == 0 && !durability_error);
        if (!durable && !durability_error) durability_error=errno?errno:EIO;
        l_info("SAVEIO fsync before close fd=%d rc=%d errno=%d", fd, frc, errno);
    }
    const unsigned page = is_savedata ? mcsm_page_closing(savedata_path, fd) : 0;
    int ret = close(fd);
    const int close_error=ret!=0?(errno?errno:EIO):0;
    mcsm_page_closed(page, savedata_path, did_write > 0 && ret == 0 && durable);
    if (is_savedata) {
        if (did_write) asset_vfd_sync_path(savedata_path); /* adopt the new size */
        l_info("SAVEIO close fd=%d rc=%d errno=%d", fd, ret, close_error);
        if (ret == 0 && did_write && durable) {
            {
                PrefsFileStats *pst = prefs_stats_for(savedata_path);
                if (pst) {
                    atomic_fetch_add_explicit(&pst->durable_closes, 1u,
                                              memory_order_relaxed);
                }
            }
            mcsm_sync_prefs_after_close(savedata_path);
        } else if (did_write && (!durable || ret != 0)) {
            l_warn("SAVEIO: not publishing durable post-close state for %s because the "
                   "durability barrier failed (fsync-ok=%d close=%d)",
                   savedata_path, durable, ret);
        }
        /* 2026-07-02: the "visible mirror" (copying the raw save bundle over
         * slot.bundle / saveSlot1.bundle) is REMOVED. slot bundles are tiny
         * metadata bundles (metadata_slot.prop), not save data; the mirror
         * corrupted them. With the Licensed fix SaveLoad.lua maintains the
         * real <User>/saveSlot1.bundle + sub-bundles itself. */
        (void)did_write;
        (void)savedata_path;
    }
    l_debug("close(%i): %i", fd, ret);
    if (is_savedata && (ret != 0 || durability_error)) {
        const int error=durability_error?durability_error:close_error;
        savedata_error(&save_close_failed,error);
        errno=error;
        return -1;
    }
    return ret;
}

typedef struct {
    McsmDataDirectory *data;
    uint64_t sequence;
    dirent64_bionic entry;
} SoloaderDirectory;

_Static_assert(offsetof(dirent64_bionic, d_off) == 8, "bionic dirent offset ABI");
_Static_assert(offsetof(dirent64_bionic, d_reclen) == 16, "bionic dirent reclen ABI");
_Static_assert(offsetof(dirent64_bionic, d_name) == 19, "bionic dirent name ABI");
_Static_assert(sizeof(dirent64_bionic) == 280, "bionic dirent size ABI");

DIR* opendir_soloader(char* _pathname) {
    char mapped[1024];
    const char *rp = remap_android_path(_pathname,mapped,sizeof(mapped));
    if(!rp)return NULL;
    McsmDataDirectory *data = mcsm_data_opendir(rp);
    if (!data) return NULL;
    SoloaderDirectory *ret = malloc(sizeof(*ret));
    if (!ret) {
        mcsm_data_closedir(data);
        errno = ENOMEM;
        return NULL;
    }
    ret->data = data;
    ret->sequence = 0;
    l_debug("opendir(\"%s\"): %p", rp, ret);
    return (DIR *)ret;
}

struct dirent64_bionic * readdir_soloader(DIR * dir) {
    if (!dir) { errno = EBADF; return NULL; }
    SoloaderDirectory *state = (SoloaderDirectory *)dir;
    /* The returned entry belongs to this directory. An unrelated worker may
     * advance any number of other streams without replacing its name. Conversion
     * also avoids the old malloc/copy/free and global atomic on every entry. */
    struct dirent* ret = mcsm_data_readdir(state->data);
    l_debug("readdir(%p): %p", dir, ret);
    if (ret) {
        dirent_newlib_to_bionic(ret, &state->entry);
        /* Vita supplies no inode. Keep a nonzero directory-local identity and
         * position cookie instead of the old uninitialized inode bytes. */
        state->entry.d_ino = ++state->sequence;
        state->entry.d_off = (int64_t)state->sequence;
        return &state->entry;
    }
    return NULL;
}

int readdir_r_soloader(DIR * dirp, dirent64_bionic * entry,
                       dirent64_bionic ** result) {
    if (!result) return EINVAL;
    *result = NULL;
    if (!dirp || !entry) return EINVAL;
    SoloaderDirectory *state = (SoloaderDirectory *)dirp;
    const int saved_errno = errno;
    errno = 0;
    struct dirent *native = mcsm_data_readdir(state->data);
    int ret = native ? 0 : errno;
    errno = saved_errno;
    if (native) {
        dirent_newlib_to_bionic(native, entry);
        entry->d_ino = ++state->sequence;
        entry->d_off = (int64_t)state->sequence;
        *result = entry;
    }

    l_debug("readdir_r(%p, %p, %p): %i", dirp, entry, result, ret);
    return ret;
}

int closedir_soloader(DIR * dir) {
    if (!dir) { errno = EBADF; return -1; }
    SoloaderDirectory *state = (SoloaderDirectory *)dir;
    int ret = mcsm_data_closedir(state->data);
    free(state);
    l_debug("closedir(%p): %i", dir, ret);
    return ret;
}

int fcntl_soloader(int fd, int cmd, ...) {
    int argument = 0;
    if (cmd == 0 || cmd == 2 || cmd == 4 || cmd == 1030) {
        va_list ap; va_start(ap,cmd); argument=va_arg(ap,int); va_end(ap);
    }
    if (asset_vfd_is(fd)) {
        const int slot=asset_vfd_slot(fd);
        asset_vfd_lock();
        AssetVfd *vfd=&g_asset_vfds[slot];
        int result=-1, error=0;
        if (vfd->used!=ASSET_VFD_OPEN) error=EBADF;
        else switch (cmd) {
            case 1: result=vfd->descriptor_flags; break; /* F_GETFD */
            case 2: vfd->descriptor_flags=argument&1; result=0; break;
            case 3: result=vfd->status_flags; break; /* O_RDONLY == 0 */
            case 4:
                vfd->status_flags=argument&(BIONIC_O_NONBLOCK|BIONIC_O_APPEND);
                result=0; break;
            case 0: case 1030: error=ENOTSUP; break; /* requires shared cursor */
            default: error=EINVAL; break;
        }
        asset_vfd_unlock();
        if (error) errno=error;
        return result;
    }
    /* The simple command numbers agree, their flag values do not. Android
     * flock/flock64 layouts do not agree with newlib and cannot be forwarded. */
    switch (cmd) {
        case 0: return fcntl(fd,F_DUPFD,argument);
        case 1: return fcntl(fd,F_GETFD);
        case 2: return fcntl(fd,F_SETFD,argument&FD_CLOEXEC);
        case 3: {
            int flags=fcntl(fd,F_GETFL);
            if (flags<0) return -1;
            int result=(flags&O_ACCMODE)==O_RDWR ? BIONIC_O_RDWR :
                       (flags&O_ACCMODE)==O_WRONLY ? BIONIC_O_WRONLY : 0;
            if (flags&O_APPEND) result|=BIONIC_O_APPEND;
            if (flags&O_NONBLOCK) result|=BIONIC_O_NONBLOCK;
            return result;
        }
        case 4: return fcntl(fd,F_SETFL,oflags_bionic_to_newlib(argument));
        case 1030: return fcntl(fd,F_DUPFD_CLOEXEC,argument);
        case 5: case 6: case 7: case 12: case 13: case 14:
            errno=ENOTSUP; return -1;
        default: errno=EINVAL; return -1;
    }
}

int ioctl_soloader(int fd, int request, ...) {
    /* FIONREAD is the only meaningful regular-file/slice request. Never
     * report an unsupported terminal/socket ioctl as successfully performed. */
    if (request!=0x541b) {
        if (asset_vfd_is(fd)) {
            if (asset_vfd_snapshot(fd,NULL,0,NULL,NULL)<0) return -1;
        } else if (fcntl(fd,F_GETFD)<0) return -1;
        errno=ENOTTY; return -1;
    }
    va_list ap; va_start(ap,request); int *available=va_arg(ap,int *); va_end(ap);
    if (!available) { errno=EFAULT; return -1; }
    off_t position,length;
    if (asset_vfd_is(fd)) {
        if (asset_vfd_snapshot(fd,NULL,0,&position,&length)<0) return -1;
    } else {
        struct stat st;
        if (fstat(fd,&st)<0) return -1;
        if (!S_ISREG(st.st_mode)) { errno=ENOTTY; return -1; }
        position=lseek(fd,0,SEEK_CUR); if (position<0) return -1;
        length=st.st_size;
    }
    uint64_t remaining=length>position ? (uint64_t)length-(uint64_t)position : 0;
    *available=remaining>INT_MAX ? INT_MAX : (int)remaining;
    return 0;
}

int fsync_soloader(int fd) {
    int ret = fsync(fd);
    l_debug("fsync(%i): %i", fd, ret);
    return ret;
}

/* Placed last: it reads counters declared throughout this file (the descriptor-pressure
 * atomics live beside the asset-vfd cache, the save-table counts near the top), so it
 * has to come after all of them. */
void mcsm_io_health_snapshot(McsmIoHealth *out) {
    if (!out) return;
    out->emfile_recovered    = atomic_load_explicit(&g_io_emfile_recovered, memory_order_relaxed);
    out->emfile_failed       = atomic_load_explicit(&g_io_emfile_failed, memory_order_relaxed);
    out->breaker_trips       = atomic_load_explicit(&g_io_breaker_trips, memory_order_relaxed);
    out->cached_raw_fds      = g_asset_vfd_live_raw;
    out->savedata_fds_open   = (unsigned)atomic_load_explicit(&g_savedata_fd_count, memory_order_relaxed);
    out->savedata_files_open = (unsigned)atomic_load_explicit(&g_savedata_file_count, memory_order_relaxed);
    out->savedata_overflowed = g_savedata_overflow_warned || g_savedata_file_overflow_warned;
}
