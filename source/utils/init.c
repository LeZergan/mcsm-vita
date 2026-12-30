#include "utils/cpu_sampler.h"
#include "utils/perf_trace.h"
/*
 * Copyright (C) 2021      Andy Nguyen
 * Copyright (C) 2021-2022 Rinnegatamante
 * Copyright (C) 2022-2024 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "utils/init.h"
#include "utils/online_cloud.h"
#include "utils/online_extras.h"

#include "utils/dialog.h"
#include "utils/glutil.h"
#ifdef USE_PVR_PSP2
#include "utils/pvr_init.h"
#endif
#include "utils/config.h"
#include "utils/input_bindings.h"
#include "utils/program_cache.h"
#include "utils/game_data.h"
#include "utils/boot_settings.h"
#include "utils/logger.h"
#include "utils/utils.h"
#include "utils/telemetry.h"
#include "java_runtime.h"

#include <reimpl/controls.h>
#include <reimpl/pthr.h>

#include <string.h>
#include <strings.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <psp2/appmgr.h>
#include <psp2/apputil.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>   /* sceKernelGetSystemTimeWide for the measured-clock check */
#include <psp2/io/stat.h>
#include <psp2/power.h>

#include <falso_jni/FalsoJNI.h>
#include <so_util/so_util.h>
#include <fios/fios.h>

// Base addresses for Android native libraries.
#define LOAD_ADDR_LIBFMOD       0x98000000
#define LOAD_ADDR_LIBFMODSTUDIO 0x99000000
#define LOAD_ADDR_LIBSDL2       0x9A000000
#define LOAD_ADDR_LIBGAMEENGINE 0x9C000000
#define LOAD_ADDR_LIBMAIN       0xAE000000

extern so_module so_mod_fmod;
extern so_module so_mod_fmodstudio;
extern so_module so_mod_sdl2;
extern so_module so_mod_gameengine;
extern so_module so_mod_main;

typedef struct LoaderModule {
    const char *name;
    const char *path;
    uintptr_t load_addr;
    so_module *mod;
} LoaderModule;

static LoaderModule g_modules[] = {
    { "libfmod.so",       LIB_FMOD_SO_PATH,       LOAD_ADDR_LIBFMOD,       &so_mod_fmod },
    { "libfmodstudio.so", LIB_FMODSTUDIO_SO_PATH, LOAD_ADDR_LIBFMODSTUDIO, &so_mod_fmodstudio },
    { "libSDL2.so",       LIB_SDL2_SO_PATH,       LOAD_ADDR_LIBSDL2,       &so_mod_sdl2 },
    { "libGameEngine.so", LIB_GAMEENGINE_SO_PATH, LOAD_ADDR_LIBGAMEENGINE, &so_mod_gameengine },
    { "libmain.so",       LIB_MAIN_SO_PATH,       LOAD_ADDR_LIBMAIN,       &so_mod_main },
};

static void ensure_runtime_directories(void) {
    const struct {
        const char *dir;
        const char *marker_path;
    } dirs[] = {
        { DATA_PATH "Temp", DATA_PATH "Temp/.keep" },
        { DATA_PATH "User", DATA_PATH "User/.keep" },
        { DATA_PATH "Net", DATA_PATH "Net/.keep" },
        { DATA_PATH "assets", DATA_PATH "assets/.keep" },
    };

    for (int i = 0; i < (int)(sizeof(dirs) / sizeof(dirs[0])); ++i) {
        if (is_dir(dirs[i].dir)) {
            continue;
        }

        if (file_mkpath(dirs[i].marker_path, 0777) && is_dir(dirs[i].dir)) {
            l_info("Ensured runtime directory: %s", dirs[i].dir);
        } else {
            l_warn("Could not ensure runtime directory: %s", dirs[i].dir);
        }
    }
}

static void ensure_episode2_available_descriptor(void) {
    const char *data_path = DATA_PATH "assets/MCSM_android_101-102_Available_data.ttarch2";
    const char *desc_path = DATA_PATH "assets/_resdesc_50_101-102_Available.lua";

    if (!file_exists(data_path) || file_exists(desc_path)) {
        return;
    }

    if (!file_mkpath(desc_path, 0777)) {
        l_warn("CH2: could not create parent path for %s", desc_path);
        return;
    }

    FILE *fp = fopen(desc_path, "wb");
    if (!fp) {
        l_warn("CH2: could not create %s errno=%d", desc_path, errno);
        return;
    }

    static const char k_desc[] =
        "local set = {}\n"
        "set.name = \"101-102_Available\"\n"
        "set.setName = \"101-102_Available\"\n"
        "set.descriptionFilenameOverride = \"\"\n"
        "set.logicalName = \"<101-102_Available>\"\n"
        "set.logicalDestination = \"<>\"\n"
        "set.priority = 130\n"
        "set.localDir = _currentDirectory\n"
        "set.enableMode = \"constant\"\n"
        "set.version = \"patch\"\n"
        "set.descriptionPriority = 0\n"
        "set.gameDataName = \"101-102_Available Game Data\"\n"
        "set.gameDataPriority = 0\n"
        "set.gameDataEnableMode = \"constant\"\n"
        "set.localDirIncludeBase = true\n"
        "set.localDirRecurse = false\n"
        "set.localDirIncludeOnly = nil\n"
        "set.localDirExclude = \n"
        "{\n"
        "    \"_dev/\"\n"
        "}\n"
        "set.gameDataArchives = \n"
        "{\n"
        "    _currentDirectory .. \"MCSM_android_101-102_Available_data.ttarch2\"\n"
        "}\n"
        "RegisterSetDescription(set)\n";

    const size_t len = strlen(k_desc);
    const size_t written = fwrite(k_desc, 1, len, fp);
    if (fflush(fp) != 0 || written != len) {
        l_warn("CH2: failed writing %s errno=%d", desc_path, errno);
    } else {
        l_info("CH2: created missing 101-102 availability descriptor at %s", desc_path);
    }
    fclose(fp);
}

/* Episode sets can only be registered by a descriptor file the engine finds in
 * assets/ when it scans for them: calling RegisterSetDescription from a hook did
 * nothing (2026-07-02), and archives named in other folders were never opened. */
/* GENERIC CHAPTER AUTO-DETECT (2026-07-06): for any chapter N whose data archive
 * is present in assets/ but has no descriptor yet, generate a working descriptor
 * (same shape as the Minecraft102 one, templated with the chapter number). This is
 * a FALLBACK — if the user drops the chapter's REAL _resdesc_50_*.lua alongside the
 * archives, file_exists(desc_path) is true and we skip (real one wins). Result:
 * drop a chapter's archives (+ optional real descriptors) into ux0:data/mcsm/assets/
 * and it is detected + mounts on next boot, with NO code change per chapter. */
static void ensure_chapter_descriptor(int ch) {
    char desc_path[256], buf[2048];
    snprintf(desc_path, sizeof(desc_path), DATA_PATH "assets/_resdesc_50_Minecraft10%d_android-pvr.lua", ch);
    /* Shorter than any real one: an older version was stopped while writing it. */
    if (!mcsm_episode_installed(ch) || (file_exists(desc_path) && file_size(desc_path) > 512)) return;
    if (!file_mkpath(desc_path, 0777)) { l_warn("CH%d: mkpath fail %s", ch, desc_path); return; }
    int n = snprintf(buf, sizeof(buf),
        "local set = {}\n"
        "set.name = \"Minecraft10%d\"\n"
        "set.setName = \"Minecraft10%d\"\n"
        "set.descriptionFilenameOverride = \"_resdesc_50_Minecraft10%d_android-pvr.lua\"\n"
        "set.logicalName = \"<Minecraft10%d>\"\n"
        "set.logicalDestination = \"<>\"\n"
        "set.priority = 10%d\n"
        "set.localDir = _currentDirectory\n"
        "set.enableMode = \"bootable\"\n"
        "set.version = \"trunk\"\n"
        "set.descriptionPriority = 0\n"
        "set.gameDataName = \"Minecraft10%d Game Data\"\n"
        "set.gameDataPriority = 0\n"
        "set.gameDataEnableMode = \"constant\"\n"
        "set.localDirIncludeBase = true\n"
        "set.localDirRecurse = false\n"
        "set.localDirIncludeOnly = nil\n"
        "set.localDirExclude = {\n    \"_dev/\"\n}\n"
        "set.gameDataArchives = {\n"
        "    _currentDirectory .. \"MCSM_android-pvr_Minecraft10%d_txmesh.ttarch2\",\n"
        "    _currentDirectory .. \"MCSM_android_Minecraft10%d_anichore.ttarch2\",\n"
        "    _currentDirectory .. \"MCSM_android_Minecraft10%d_data.ttarch2\",\n"
        "    _currentDirectory .. \"MCSM_android_Minecraft10%d_ms.ttarch2\",\n"
        "    _currentDirectory .. \"MCSM_android_Minecraft10%d_voice.ttarch2\"\n"
        "}\n"
        "RegisterSetDescription(set)\n",
        ch, ch, ch, ch, ch, ch, ch, ch, ch, ch, ch);
    if (n > 0 && (size_t)n < sizeof(buf) && file_save_atomic(desc_path, (const uint8_t *)buf, (size_t)n))
        l_info("CH%d: auto-generated Minecraft10%d descriptor (archive present, no real desc)", ch, ch);
    else
        l_warn("CH%d: could not write %s errno=%d", ch, desc_path, errno);
}
static void ensure_all_chapter_descriptors(void) {
    for (int ch = 2; ch <= 8; ch++) ensure_chapter_descriptor(ch);
}

/* SAVE SYSTEM SUPPORT (2026-07-02, production pass) ---------------------
 *
 * 1) migrate_stranded_saves(): one intermediate build (SAVEREDIRECT2, with
 *    the since-removed GetBaseUserDirectory override active) wrote the real
 *    save files to the doubled path DATA_PATH "User/Temp/..." instead of
 *    DATA_PATH "Temp/...". Any saves made on that build are invisible to
 *    the fixed builds. Move them to the right place at boot (copy + delete;
 *    skip if the destination already exists so we never clobber a newer
 *    save with a stranded older one).
 *
 * 2) seed_empty_prefs_files(): disasm of GameEngine::SavePrefs shows it
 *    starts with ResourceFinder::LocateResource("prefs.prop") and EARLY-
 *    OUTS if the resource does not exist ANYWHERE -- prefs are only ever
 *    written over an existing file, never created (on Android the OS-side
 *    first-run flow provides one). The save path then re-serializes the
 *    whole PropertySet via a temp MetaStream (never reads old content), so
 *    an EMPTY file is a valid seed: boot-load of the empty file fails
 *    parse and falls back to defaults (harmless, matches how the device
 *    behaved for weeks with 0-byte prefs), and the first SavePrefs
 *    overwrites it with real data, after which it round-trips normally.
 *    Seed both prefs.prop (game prefs: character choice, current save
 *    slot, options) and user.prop (account/user prefs) under Temp/ --
 *    the location the whole save system now uses. */
static int stranded_save_name(const char *name) {
    if (!name || name[0] == '.') return 0;
    const size_t n = strlen(name);
    static const struct { const char *ext; size_t len; } exts[] = {
        { ".bundle", 7 }, { ".estore", 7 }, { ".epage", 6 },
    };
    for (unsigned i = 0; i < sizeof(exts) / sizeof(exts[0]); ++i) {
        if (n > exts[i].len && strcmp(name + n - exts[i].len, exts[i].ext) == 0) {
            return 1;
        }
    }
    /* Property sets are not all player data: choice.prop is the shipped crowd-data
     * table.  Migrate only the per-user sets that old builds could strand. */
    return strcmp(name, "prefs.prop") == 0 ||
           strcmp(name, "user.prop") == 0 ||
           strcmp(name, "game_prefs.prop") == 0 ||
           strcmp(name, "choicestats.prop") == 0;
}

/* How much of a save file is there. Every file the engine writes this way starts
 * with "5VSM", the lengths of its three sections (the top bit says how one is
 * packed) and the number of 12-byte type entries, so a file that ends before its
 * own header says it does is a write that was cut off: it counts as empty here,
 * whatever its size. Bytes behind that end are left from an older, longer save;
 * the engine never reads them. Other contents keep their plain size. */
static long long save_size(const char *path) {
    /* -1 is absent. -2 means the card could not tell us, so the caller
     * must leave all generations alone rather than accept or replace one. */
    struct stat st;
    if (stat(path, &st) < 0) return errno == ENOENT || errno == ENOTDIR ? -1 : -2;
    if (!S_ISREG(st.st_mode) || st.st_size < 0) return -2;
    const long long size = st.st_size;
    uint32_t head[5];
    if (!size) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return -2;
    const size_t need = size < (long long)sizeof(head) ? (size_t)size : sizeof(head);
    const size_t got = fread(head, 1, need, f);
    const int ok = got == need && !ferror(f);
    if (fclose(f) != 0 || !ok) return -2;
    /* A cut can happen inside the signature itself. In particular, event
     * logs and pages otherwise accept even one byte as a legacy file. */
    if (memcmp(head, "5VSM", got < 4 ? got : 4) != 0) return size;
    if (got < sizeof(head)) return 0;
    const long long whole = 20LL + 12LL * head[4] + (head[1] & 0x7fffffffu) +
                            (head[2] & 0x7fffffffu) + (head[3] & 0x7fffffffu);
    if (size >= whole) return size;
    l_warn("SAVEGUARD: %s ends at %lld of its %lld bytes: its last write was cut off",
           path, size, whole);
    return 0;
}

/* Defined with the backup logic below; migration uses the identical validity floor
 * so an old stranded partial file can never replace a complete current generation. */
static long long save_min_size(const char *name);
static int save_recover_transaction(const char *live, const char *name, long long *resolved);

static void migrate_stranded_saves(void) {
    static const char *const k_src_dir = DATA_PATH "User/Temp/";
    enum { MIGRATE_NAME_MAX = 128, MIGRATE_SCAN_MAX = 512 };

    DIR *dir = opendir(k_src_dir);
    if (!dir) return; /* normal on every install that never ran the affected build */

    char (*names)[MIGRATE_NAME_MAX] = malloc(MIGRATE_SCAN_MAX * sizeof(*names));
    if (!names) {
        l_warn("SAVEMIGRATE: out of memory while scanning %s", k_src_dir);
        closedir(dir);
        return;
    }

    int count = 0;
    int truncated = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (!stranded_save_name(entry->d_name) ||
            strlen(entry->d_name) >= MIGRATE_NAME_MAX) {
            continue;
        }
        char probe[512];
        sceClibSnprintf(probe, sizeof(probe), "%s%s", k_src_dir, entry->d_name);
        if (is_dir(probe)) continue;
        if (count >= MIGRATE_SCAN_MAX) { truncated = 1; break; }
        sceClibSnprintf(names[count++], MIGRATE_NAME_MAX, "%s", entry->d_name);
    }
    closedir(dir);

    if (truncated) {
        l_warn("SAVEMIGRATE: more than %d stranded files in %s; the remainder stay "
               "untouched for the next boot", MIGRATE_SCAN_MAX, k_src_dir);
    }

    for (int i = 0; i < count; ++i) {
        char src[256];
        char dst[256];
        sceClibSnprintf(src, sizeof(src), "%s%s", k_src_dir, names[i]);
        sceClibSnprintf(dst, sizeof(dst), DATA_PATH "Temp/%s", names[i]);

        if (!file_exists(src)) {
            continue;
        }

        const long long floor_sz = save_min_size(names[i]);
        const long long src_sz = save_size(src);
        if (src_sz < floor_sz) {
            l_warn("SAVEMIGRATE: leaving invalid stranded %s untouched (%lld bytes; "
                   "minimum=%lld)", src, src_sz, floor_sz);
            continue;
        }
        /* An interrupted current-path commit precedes a historical stranded
         * copy. Recover it before a migration can create a newer-dated live
         * file and make the complete staging generation appear stale. */
        long long dst_sz;
        if (!save_recover_transaction(dst, names[i], &dst_sz)) continue;
        if (dst_sz < -1 || dst_sz >= floor_sz) {
            continue; /* a complete current-path generation always wins */
        }
        /* The live file is there but was cut off: its backup is newer than anything
         * stranded, and the backup pass that follows puts it back. */
        char bak[256];
        sceClibSnprintf(bak, sizeof(bak), DATA_PATH "Temp/backup/%s", names[i]);
        if (dst_sz >= 0) {
            const long long backup = save_size(bak);
            if (backup < -1 || backup >= floor_sz) continue;
        }

        FILE *in = fopen(src, "rb");
        if (!in) {
            continue;
        }
        FILE *out = fopen(dst, "wb");
        if (!out) {
            fclose(in);
            l_warn("SAVEMIGRATE: could not open %s for write errno=%d", dst, errno);
            continue;
        }

        char buf[16384];
        size_t total = 0;
        int failed = 0;
        for (;;) {
            size_t n = fread(buf, 1, sizeof(buf), in);
            if (n > 0) {
                if (fwrite(buf, 1, n, out) != n) {
                    failed = 1;
                    break;
                }
                total += n;
            }
            if (n < sizeof(buf)) {
                if (ferror(in)) {
                    failed = 1;
                }
                break;
            }
        }
        if (fflush(out) != 0 || fsync(fileno(out)) != 0) {
            failed = 1;
        }
        if (fclose(out) != 0) failed = 1;
        fclose(in);

        if (failed || (long long)total != src_sz) {
            l_warn("SAVEMIGRATE: copy failed %s -> %s", src, dst);
            remove(dst);
        } else {
            if (remove(src) == 0) {
                l_info("SAVEMIGRATE: %s -> %s (%u bytes)", src, dst, (unsigned)total);
            } else {
                l_warn("SAVEMIGRATE: copied %s -> %s but could not remove the old "
                       "source errno=%d; destination remains authoritative", src, dst,
                       errno);
            }
        }
    }
    free(names);
}

static void seed_empty_prefs_files(void) {
    /* GameEngine::SavePrefs (native) serializes GetPreferences() to the
     * resource "prefs.prop" but EARLY-OUTS unless that resource is already
     * locatable (ResourceFinder::LocateResource != null). The Android files
     * dir maps to DATA_PATH (ux0:data/mcsm/) via our getFilesDir stub, so
     * seed the empty file at BOTH the data-root (where the engine's default
     * resource location searches) and Temp/ (where our save system lives),
     * plus the user.prop + game_prefs.prop variants the engine also probes.
     * Empty is a valid seed: SavePrefs re-serializes wholesale (never reads
     * the old bytes); the first save fills it. */
    /* ★★★ 2026-08-19 — THE PREFERENCE FILES ARE NO LONGER SEEDED. THE EMPTY SEED WAS
     * THE THING BREAKING THE READ.
     *
     * A zero-byte file is the worst possible state for a resource the engine PROBES: it
     * makes ResourceExists answer YES while containing nothing, so the engine loads a
     * valid-looking empty property set and stops looking. The device log shows exactly
     * that -- `user.prop reads=12 writes=0 file=0 bytes`. Twelve reads of a file we
     * created, all of them finding nothing, while prefs.prop was never read at all.
     *
     * ☠ THIS CODEBASE ALREADY LEARNED THIS ONCE. The note below about choice.prop says
     * it outright: "A zero-byte placeholder makes ResourceExists succeed and produces a
     * blank/misleading results screen." That reasoning was applied to choice.prop and
     * never carried across to the preference files sitting in the same array.
     *
     * The stated justification -- "SavePrefs needs the file to pre-exist" -- is false,
     * and the log disproves it: the engine's own writes are flags=0x601, i.e.
     * O_WRONLY|O_CREAT|O_TRUNC. It creates the file itself. The seed was never required
     * for writing and was actively harmful for reading.
     *
     * Only .keep-style directory anchors remain; the property files are left absent so a
     * probe gets an honest "no". */
    /* ★ AND THE ONES ALREADY ON THE CARD MUST GO. Removing the seed only helps a fresh
     * install; every console that has run a previous build already has the zero-byte
     * files, and they keep lying to ResourceExists forever. A zero-byte property file
     * carries no information by definition, so deleting it cannot lose anything -- and
     * the engine recreates it with O_CREAT the moment it genuinely wants to write.
     *
     * Strictly zero bytes only. A file with ANY content is real data and is never
     * touched here. */
    static const char *const k_poison[] = {
        DATA_PATH "prefs.prop",
        DATA_PATH "user.prop",
        DATA_PATH "game_prefs.prop",
        DATA_PATH "Temp/prefs.prop",
        DATA_PATH "Temp/user.prop",
        DATA_PATH "Temp/game_prefs.prop",
        DATA_PATH "choicestats.prop",
        DATA_PATH "Temp/choicestats.prop",
        /* ☠ choice.prop WAS MISSING FROM THIS LIST, and it is the one file whose
         * history explicitly includes being seeded empty by an older build.
         * mirror_crowd_choice_data() above repairs the common case -- one copy
         * real, the other zero -- by removing the empty side and copying across.
         * What it cannot repair is BOTH copies zero: it warns and returns, which
         * left two zero-byte files on the card permanently, telling
         * ResourceExists yes and PropertyGet nothing, for the rest of that
         * install's life. That is exactly the poison this pass exists to clear.
         * Correct by ordering too: the mirror runs first, so anything still
         * strictly zero here has no real copy anywhere to lose. */
        DATA_PATH "choice.prop",
        DATA_PATH "Temp/choice.prop",
    };

    for (int i = 0; i < (int)(sizeof(k_poison) / sizeof(k_poison[0])); ++i) {
        if (file_size(k_poison[i]) != 0) {
            continue;   /* absent (-1) or has real content (>0) -- both fine */
        }
        if (remove(k_poison[i]) == 0) {
            l_info("SAVESEED: removed the zero-byte %s. An empty property file makes "
                   "ResourceExists answer YES and PropertyGet find nothing, so the "
                   "engine loads an empty set and stops looking — the device log showed "
                   "user.prop being read 12 times at 0 bytes. Absent is an honest "
                   "answer; the engine creates it with O_CREAT when it really writes.",
                   k_poison[i]);
        } else {
            l_warn("SAVESEED: could not remove the zero-byte %s (errno=%d) — it will "
                   "keep making ResourceExists lie", k_poison[i], errno);
        }
    }
}

/* The engine's preference set lives under one bare name that has to be readable
 * from two places: the native side locates it at the data root, the Lua save hooks
 * resolve the same bare name through <Temp>. Independent copies made a successful
 * write invisible to the next reader, so the two are mirrored.
 *
 * ★ 2026-08-11 — THE MIRROR WAS DESTROYING EVERY SAVE AFTER THE FIRST.
 *
 * The post-save rule was `if (native_save_completed && have_root) copy root -> temp`,
 * unconditionally, on the stated assumption that SavePrefs writes the root copy. But
 * `prefs_create` (default on since 2026-08-08) registers the resource as
 * `logical:<Temp>/prefs.prop`, which is what makes SavePrefs writeable at all -- so
 * the engine writes the TEMP copy. The sequence is then:
 *
 *   save #1  engine writes Temp (real data); root is still the 0-byte seed, so
 *            have_root is false and the temp -> root branch runs. Both sides good.
 *   save #2  engine writes Temp (NEW data); have_root is now true, so root -> temp
 *            runs and copies save #1 back over save #2.
 *   save #3+ identical. The preferences are frozen at their first-ever contents.
 *
 * prefs.prop is where the chosen Jesse and the current save-slot pointer live, which
 * is exactly the reported symptom: the selection sticks for one session and then
 * reverts for good, while the save bundles -- which never go through this mirror --
 * keep working.
 *
 * The repair is to stop guessing which side the engine wrote. Every save-shaped fd
 * or FILE records its exact remapped path; after a successful flush/fsync/close that
 * path is authoritative and is mirrored to the other location. Waiting for close is
 * essential on Vita FAT, where stat may still report the old directory entry while
 * the writer remains open. Boot-time reconciliation below is only a recovery path. */
typedef struct {
    int       present;
    long long size;
    time_t    mtime;
} PrefsStamp;

/* Device-observed MSV5 property sets serialize to at least a 64-byte header, even
 * with no keys.  A shorter preference file is an interrupted write, never a newer
 * valid generation. */
#define MCSM_PREFS_MIN_BYTES 64LL

static const char *const k_prefs_names[] = {
    "prefs.prop",
    "user.prop",
    "game_prefs.prop",
};
#define PREFS_NAME_COUNT ((int)(sizeof(k_prefs_names) / sizeof(k_prefs_names[0])))

static void prefs_paths(int i, char *root, size_t root_sz, char *temp, size_t temp_sz) {
    sceClibSnprintf(root, root_sz, DATA_PATH "%s", k_prefs_names[i]);
    sceClibSnprintf(temp, temp_sz, DATA_PATH "Temp/%s", k_prefs_names[i]);
}

/* Reuse the length verified by recovery. A renamed file retains its
 * timestamp. A missing or unreadable file after verification is a conflict. */
static PrefsStamp prefs_stamp(const char *path, long long verified) {
    PrefsStamp s = { 0, 0, 0 };
    if (verified == -1) return s;
    struct stat st;
    if (stat(path, &st) || (verified > 0 && st.st_size != verified)) {
        s.size = -2;
        return s;
    }
    s.present = 1;
    s.size = verified;
    s.mtime = st.st_mtime;
    return s;
}

/* Compare only after both lengths have been checked. An I/O error is not
 * evidence of a change and must never authorize replacement of either file.
 * Return 1 for equal, 0 for different, -1 if the result is unknown. */
static int files_identical(const char *a, const char *b, long long bytes) {
    FILE *fa = fopen(a, "rb");
    if (!fa) return -1;
    FILE *fb = fopen(b, "rb");
    if (!fb) { fclose(fa); return -1; }

    int same = 1;
    char ba[4096], bb[4096];
    while (bytes > 0) {
        const size_t n = bytes > (long long)sizeof(ba) ? sizeof(ba) : (size_t)bytes;
        if (fread(ba, 1, n, fa) != n || fread(bb, 1, n, fb) != n) { same = -1; break; }
        if (memcmp(ba, bb, n)) { same = 0; break; }
        bytes -= (long long)n;
    }
    if (same == 1 && (fgetc(fa) != EOF || fgetc(fb) != EOF)) same = -1;
    if (ferror(fa) || ferror(fb)) same = -1;
    if (fclose(fb)) same = -1;
    if (fclose(fa)) same = -1;
    return same;
}

static int prefs_mirror(const char *src, const char *dst, const char *why, long long equal_size) {
    if (equal_size > 0) {
        const int same = files_identical(src, dst, equal_size);
        if (same < 0) return 0;
        if (same) return 1; /* preserve the timestamp of an unchanged mirror */
    }
    if (file_copy(src, dst)) {
        l_info("PREFSYNC: mirrored %s -> %s (%s)", src, dst, why);
        return 1;
    } else {
        l_warn("PREFSYNC: FAILED to mirror %s -> %s (%s) — the two copies now "
               "disagree and the next boot will pick the newer one", src, dst, why);
        return 0;
    }
}

/* Called only after a successfully-written preference fd has been fsynced and
 * closed.  At this point FAT has published the final size/mtime, so the source is
 * known from the fd itself and there is no timestamp guess or pre-close race. */
void mcsm_sync_prefs_after_close(const char *written_path) {
    if (!written_path || !*written_path) {
        return;
    }

    /* Loop-invariant: this is the first thing every iteration used to recompute, and
     * the function is called from close()/fclose() for EVERY save-shaped descriptor,
     * not just preference files. */
    const size_t path_len = strlen(written_path);

    for (int i = 0; i < PREFS_NAME_COUNT; ++i) {
        const char *name = k_prefs_names[i];
        const size_t name_len = strlen(name);
        if (path_len < name_len || strcmp(written_path + path_len - name_len, name) != 0) {
            continue;
        }
        /* Whole trailing component only, so "game_prefs.prop" does not match the
         * "prefs.prop" entry. Every path reaching here came out of remap_android_path(),
         * which emits '/' exclusively -- there is no backslash case to handle. */
        if (path_len > name_len && written_path[path_len - name_len - 1] != '/') {
            continue;
        }

        char root[256];
        char temp[256];
        prefs_paths(i, root, sizeof(root), temp, sizeof(temp));
        /* Exact, not a substring guess: prefs_paths() just built the only two paths
         * this file can legitimately have been written to. */
        const char *dst = NULL;
        if (strcmp(written_path, temp) == 0) dst = root;
        else if (strcmp(written_path, root) == 0) dst = temp;
        else {
            /* A different directory ending in prefs.prop is not one of the mirror
             * generations. Treating it as the root side would overwrite the player's
             * live preferences with an unrelated scratch/backup file. */
            l_warn("PREFSYNC: refusing to mirror unexpected preference path %s", written_path);
            return;
        }
        /* A successful close can still follow an incomplete engine write. */
        const long long written_size = save_size(written_path);
        if (written_size >= MCSM_PREFS_MIN_BYTES) {
            struct stat st;
            const int present = stat(dst, &st) == 0;
            if (!present && errno != ENOENT) return;
            if (present && !S_ISREG(st.st_mode)) return;
            prefs_mirror(written_path, dst, "durable post-close synchronization",
                         present && st.st_size == written_size ? written_size : 0);
        } else {
            l_warn("PREFSYNC: refusing to mirror truncated preference write %s "
                   "(%lld bytes; a valid property set is at least %lld)",
                   written_path, written_size, MCSM_PREFS_MIN_BYTES);
        }
        return;
    }
}

/* Recover completed transaction generations before mirroring. A mirror itself
 * stages to .new and would otherwise erase a newer interrupted commit. Only
 * transaction recovery runs here; older backup restoration stays afterward. */
int mcsm_sync_prefs_files(void) {
    int recovered = 1;
    for (int i = 0; i < PREFS_NAME_COUNT; ++i) {
        char root[256];
        char temp[256];
        prefs_paths(i, root, sizeof(root), temp, sizeof(temp));

        long long root_size, temp_size;
        const int root_ready = save_recover_transaction(root, k_prefs_names[i], &root_size);
        const int temp_ready = save_recover_transaction(temp, k_prefs_names[i], &temp_size);
        if (!root_ready || !temp_ready) {
            recovered = 0;
            continue; /* keep all unresolved generations; never mirror over them */
        }

        const PrefsStamp r = prefs_stamp(root, root_size);
        const PrefsStamp t = prefs_stamp(temp, temp_size);
        if (r.size < -1 || t.size < -1) { recovered = 0; continue; }
        const int have_root = r.present && r.size >= MCSM_PREFS_MIN_BYTES;
        const int have_temp = t.present && t.size >= MCSM_PREFS_MIN_BYTES;
        const char *src = NULL;

        if (have_root && !have_temp)      src = root;
        else if (have_temp && !have_root) src = temp;
        else if (have_root && have_temp) {
            if (r.mtime > t.mtime)      src = root;
            else if (t.mtime > r.mtime) src = temp;
            else if (r.size != t.size)  src = (r.size > t.size) ? root : temp;
            /* On a FAT timestamp tie the canonical Temp copy wins only
             * when the single comparison in prefs_mirror proves a change. */
            else src = temp;
        }

        if (src) {
            if (!prefs_mirror(src, src == root ? temp : root, "boot reconciliation",
                              r.size == t.size ? r.size : 0))
                recovered = 0;
        } else if (!have_root && !have_temp &&
                   ((r.present && r.size > 0) || (t.present && t.size > 0))) {
            l_warn("PREFSYNC: no valid generation of %s to reconcile (root=%lld, "
                   "Temp=%lld; minimum=%lld). Leaving both untouched so the backup "
                   "pass can recover them instead of spreading a partial write.",
                   k_prefs_names[i], r.size, t.size, MCSM_PREFS_MIN_BYTES);
        }
    }
    return recovered;
}

/* ★ CROWD-CHOICE DATA IS READ FROM <Temp>, BUT SHIPS AT THE DATA ROOT.
 *
 * The "how your choices compare" screen reads a pre-baked ~114KB choice.prop. All of
 * its readers are redirected to logical:<Temp>/, so the file the game actually opens
 * is DATA_PATH "Temp/choice.prop" -- while the copy that ships with the data drop
 * naturally lands at DATA_PATH "choice.prop".
 *
 * Older builds created an EMPTY Temp/choice.prop when only the root copy was
 * present. That is the worst of both worlds: ResourceExists says yes while
 * PropertyGet finds nothing, producing a blank results screen. Empty choice seeds
 * are no longer created; this mirror only propagates real non-empty data.
 *
 * So mirror the real file into place first, in whichever direction has the content.
 * Runs BEFORE the empty-seed pass; a non-empty file is never overwritten. */
static void mirror_crowd_choice_data(void) {
    static const char *const kRoot = DATA_PATH "choice.prop";
    static const char *const kTemp = DATA_PATH "Temp/choice.prop";

    const long long root_sz = file_size(kRoot);
    const long long temp_sz = file_size(kTemp);

    const char *src = NULL, *dst = NULL;
    if (root_sz > 0 && temp_sz <= 0) { src = kRoot; dst = kTemp; }
    else if (temp_sz > 0 && root_sz <= 0) { src = kTemp; dst = kRoot; }
    if (!src) {
        if (root_sz <= 0 && temp_sz <= 0) {
            l_warn("CHOICEDATA: no crowd choice.prop with content at %s or %s — the "
                   "end-of-episode \"%% of players\" screen will have nothing to show",
                   kRoot, kTemp);
        } else {
            /* ☠ SAY THE HEALTHY CASE OUT LOUD. Both copies present meant this
             * function returned in silence, so the ONLY subsystem whose failure mode
             * is a silently blank screen left no trace either way -- device log
             * 2026-07-31 contained not one CHOICEDATA line, which is indistinguishable
             * from the code never having run. One line, once per boot. */
            l_info("CHOICEDATA: crowd choice.prop present at both %s (%lld bytes) and "
                   "%s (%lld bytes) — nothing to mirror", kRoot, root_sz, kTemp, temp_sz);
        }
        return;
    }

    /* An existing zero-byte file at the destination has to go, or file_copy would be
     * writing into the very placeholder that caused the problem. */
    if (file_exists(dst)) {
        remove(dst);
    }
    if (file_copy(src, dst)) {
        l_info("CHOICEDATA: mirrored crowd choice.prop %s -> %s (%lld bytes)",
               src, dst, src == kRoot ? root_sz : temp_sz);
    } else {
        l_warn("CHOICEDATA: could not mirror %s -> %s", src, dst);
    }
}

/* ★ 2026-08-11 — SAVE-DATA INTEGRITY PASS.
 *
 * Everything above this point is about writes going to the right place. This is
 * about the write that does not finish.
 *
 * The engine truncates a save file and then rewrites it. Interrupt that -- and this
 * port is interrupted routinely, because players force-quit from the LiveArea
 * whenever a scene load looks like a hang -- and what is left on the card is a
 * zero-length or half-written save. The game cannot tell: luaIsSaveGameCorrupt is
 * forced to `false` on this port (patch.c), which is necessary to stop a false
 * corrupt-save dialog, but it also means the engine's own guard against loading
 * rubbish is switched off. Nothing else was checking.
 *
 * So the loader keeps one generation back. At boot, for each save file:
 *
 *   - a file that is MISSING or ZERO-LENGTH while its backup has content is
 *     restored from the backup, loudly;
 *   - a file with content whose backup differs is copied forward, so the backup is
 *     always the previous good state;
 *   - a complete `.new` sidecar from an interrupted file_save_atomic() wins when it
 *     is at least as recent as the live file; an older or invalid sidecar is dropped;
 *   - a complete `.old` sidecar is restored only when no valid live generation exists.
 *
 * Deliberately conservative. Only provably-broken files are replaced: "zero bytes"
 * is the one corruption signal that cannot be mistaken for a legitimately small
 * save, so a partially written but non-empty file is left alone rather than rolled
 * back on a guess. One generation, no rotation -- restoring a save two sessions old
 * would be its own kind of data loss. */
static int save_name_is_backed_up(const char *name) {
    if (!name || name[0] == '.') {
        return 0;
    }
    const size_t n = strlen(name);
    const struct { const char *ext; size_t len; } exts[] = {
        { ".bundle", 7 }, { ".estore", 7 }, { ".epage", 6 }, { ".prop", 5 },
    };
    for (int i = 0; i < (int)(sizeof(exts) / sizeof(exts[0])); ++i) {
        if (n > exts[i].len && strcmp(name + n - exts[i].len, exts[i].ext) == 0) {
            /* choice.prop is the shipped read-only crowd dataset, not player data:
             * 114KB duplicated every boot for a file the game never writes. */
            return strcmp(name, "choice.prop") != 0;
        }
    }
    return 0;
}

/* The smallest size a file of this kind can legitimately have. Only ".bundle" has a
 * known floor: an EMPTY save bundle still serializes its 40-byte header, so anything
 * shorter is a write that stopped partway rather than a small save. Everything else
 * gets the one corruption signal that cannot be argued with, zero bytes. */
static long long save_min_size(const char *name) {
    if (strcmp(name, "prefs.prop") == 0 || strcmp(name, "user.prop") == 0 ||
        strcmp(name, "game_prefs.prop") == 0 ||
        strcmp(name, "choicestats.prop") == 0) {
        return MCSM_PREFS_MIN_BYTES;
    }
    const size_t n = strlen(name);
    if (n > 7 && strcmp(name + n - 7, ".bundle") == 0) {
        return 40;
    }
    return 1;
}

/* Publish a complete `.new` generation without ever having zero recoverable
 * generations. Vita refuses rename-over-existing, so preserve the live file as
 * `.old`, publish `.new`, and only then discard `.old`. The boot scan also includes
 * both sidecar spellings, so a power cut at any line below is recoverable. */
static int save_promote_new_generation(const char *live, const char *sidecar,
                                       const char *old) {
    const int had_live = file_exists(live);
    if (had_live) {
        if (file_exists(old) && remove(old) != 0) {
            l_warn("SAVEGUARD: cannot clear stale transaction sidecar %s (errno=%d); "
                   "leaving %s and %s untouched", old, errno, live, sidecar);
            return 0;
        }
        if (rename(live, old) != 0) {
            l_warn("SAVEGUARD: cannot preserve %s as %s (errno=%d); leaving the "
                   "complete .new generation untouched", live, old, errno);
            return 0;
        }
    }

    if (rename(sidecar, live) == 0) {
        if (had_live) remove(old);
        return 1;
    }

    const int publish_errno = errno;
    const int rollback_rc = (had_live && !file_exists(live)) ? rename(old, live) : 0;
    l_warn("SAVEGUARD: publishing %s -> %s failed errno=%d rollback=%d; keeping "
           "all surviving generations for the next boot", sidecar, live,
           publish_errno, rollback_rc);
    return 0;
}

/* Recover by rename so timestamps and completed bytes survive reconciliation.
 * Return zero on an ambiguous or failed publication: callers must not replace
 * the surviving staging files with a mirror or a backup. */
static int save_recover_transaction(const char *live, const char *name, long long *resolved) {
    long long floor_sz = save_min_size(name);
    char sidecar[512];
    char temporary[512];
    char old[512];
    const size_t live_len = strlen(live);
    if (live_len > sizeof(sidecar) - 5) return 0;
    memcpy(sidecar, live, live_len); memcpy(sidecar + live_len, ".new", 5);
    memcpy(temporary, live, live_len); memcpy(temporary + live_len, ".tmp", 5);
    memcpy(old, live, live_len); memcpy(old + live_len, ".old", 5);
    long long live_sz = save_size(live);
    const long long temp_sz = save_size(temporary);
    const long long new_sz = save_size(sidecar);
    const long long old_sz = save_size(old);
    if (live_sz < -1 || temp_sz < -1 || new_sz < -1 || old_sz < -1) return 0;

    /* The first, empty checkpoint must never win over a complete one,
     * even if its timestamp is later. Keep the 40-byte form when alone. */
    if (floor_sz == 40 && (live_sz > 40 || old_sz > 40 || temp_sz > 40 || new_sz > 40))
        floor_sz = 41;

    /* Inspect each header once. If both stages exist and disagree, an
     * unreadable timestamp is not evidence that either is obsolete. */
    const char *candidate = sidecar;
    long long side_sz = new_sz;
    if (temp_sz >= floor_sz) {
        int use_temp = new_sz < floor_sz;
        if (!use_temp) {
            struct stat new_st, tmp_st;
            if (stat(temporary, &tmp_st) || stat(sidecar, &new_st)) return 0;
            const int tied = tmp_st.st_mtime == new_st.st_mtime;
            const int same = tied && temp_sz == new_sz ? files_identical(temporary, sidecar, temp_sz) : 0;
            if (same < 0) return 0;
            if (tied && !same) {
                struct stat live_st;
                if (live_sz < floor_sz || stat(live, &live_st) || live_st.st_mtime <= tmp_st.st_mtime) {
                    l_warn("SAVEGUARD: competing stages have equal timestamps; keeping all copies");
                    return 0;
                }
            }
            use_temp = tmp_st.st_mtime >= new_st.st_mtime;
        }
        if (use_temp) {
            candidate = temporary;
            side_sz = temp_sz;
        }
    }

    /* An interrupted atomic write leaves the finished data in the candidate. If the
     * real file did not survive, that candidate IS the save.
     *
     * ☠ PROMOTE BY RENAME, NEVER BY file_copy(). file_copy delegates to
     * file_save_atomic(live, ...), which stages to live + ".new" -- byte-identical to
     * `candidate` -- and opens with remove(tmp). So the copy deletes its own source, and
     * if the staging write then fails (card full, I/O error) the candidate is gone, the
     * live file is still truncated, and the in-memory buffer is discarded: a save that
     * was fully recoverable a moment earlier is now unrecoverable. rename() moves the
     * finished bytes without ever having two names for one file's contents. */
    if (side_sz >= floor_sz) {
        int should_promote = live_sz < floor_sz;
        const int identical = !should_promote && side_sz == live_sz ?
                              files_identical(candidate, live, live_sz) : 0;
        if (identical < 0) return 0;
        if (!should_promote && !identical) {
            struct stat side_st;
            struct stat live_st;
            /* Equal timestamps are deliberately treated as `.new` winning. FAT
             * timestamps are coarse enough for staging and the interrupted commit to
             * land on the same tick; the candidate exists only because publication did
             * not complete. An older candidate is stale and may be discarded. */
            if (stat(candidate, &side_st) || stat(live, &live_st)) return 0;
            should_promote = side_st.st_mtime >= live_st.st_mtime;
        }

        if (identical) {
            remove(candidate);
        } else if (should_promote) {
            /* Do not preserve a provably-invalid live file over an already-valid
             * `.old` generation. Removing the broken name lets `.new` publish while
             * `.old` remains the rollback if that rename fails. */
            if (live_sz >= 0 && live_sz < floor_sz && remove(live)) return 0;
            if (save_promote_new_generation(live, candidate, old)) {
                live_sz = side_sz;
                l_info("SAVEGUARD: promoted interrupted write %s -> %s (%lld bytes) — "
                       "the previous session was cut off during commit", candidate, live,
                       side_sz);
            } else {
                return 0;   /* helper kept at least one intact generation */
            }
        } else {
            l_info("SAVEGUARD: discarded stale older candidate %s; live generation %s "
                   "is newer", candidate, live);
            remove(candidate);
        }
        /* A superseded sibling must not become eligible after a later
         * delete. Only discard it after publication or a verified live win. */
        if (candidate == temporary && new_sz >= 0) remove(sidecar);
        if (candidate == sidecar && temp_sz >= 0) remove(temporary);
    } else if (side_sz >= 0) {
        /* A partial stage is never eligible to replace a complete generation. */
        remove(candidate);
    }

    /* `.old` is the preserved generation from an interrupted replacement. Prefer an
     * already-published valid live file; otherwise restore `.old` before consulting
     * the older backup directory. */
    if (live_sz < floor_sz && old_sz >= floor_sz) {
        if (file_exists(live)) remove(live); /* only a provably-invalid live file */
        if (rename(old, live) == 0) {
            live_sz = old_sz;
            l_warn("SAVEGUARD: restored interrupted transaction %s -> %s (%lld bytes)",
                   old, live, old_sz);
        } else {
            l_warn("SAVEGUARD: could not restore %s -> %s (errno=%d); keeping .old",
                   old, live, errno);
            return 0;
        }
    } else if (live_sz >= floor_sz && old_sz >= 0) {
        remove(old); /* live publication completed; old is now stale */
    }
    /* When both stages were below the floor, no candidate won. A .tmp
     * placeholder left here would become eligible again after slot deletion.
     * Only clear it once the complete live file is in place. */
    if (side_sz < floor_sz && temp_sz >= 0 && live_sz >= floor_sz) remove(temporary);
    /* Boot recovery runs before game writers start. A rename preserves the
     * verified bytes, so backup need not reopen every live file a second time. */
    if (resolved) *resolved = live_sz;
    return 1;
}

/* A checkpoint or an event log that is empty or cut off, and nothing to repair it
 * from: the game was closed in the second in which it was made for the first time.
 * Left in the folder, every "restart episode" of that slot ends in a script error,
 * for SaveLoad.lua compares the episode number of each checkpoint and this one has
 * none. Without the file the game goes on from the checkpoint before it. It is moved
 * to the backups, not removed. */
static void save_set_aside(const char *live, const char *bak, const char *name) {
    const size_t n = strlen(name);
    if (strncasecmp(name, "_saveslot", 9) != 0 || n < 8 ||
        (strcasecmp(name + n - 7, ".bundle") != 0 && strcasecmp(name + n - 7, ".estore") != 0)) return;
    char aside[528];
    sceClibSnprintf(aside, sizeof(aside), "%s.broken", bak);
    if (file_exists(aside)) remove(aside); /* rename does not replace a file here */
    if (rename(live, aside) == 0)
        l_warn("SAVEGUARD: %s was never finished and has no backup; moved to %s", name, aside);
    else
        l_warn("SAVEGUARD: %s was never finished and could not be moved (errno=%d)", name, errno);
}

static void save_backup_one(const char *dir, const char *backup_dir, const char *name) {
    const long long floor_sz = save_min_size(name);
    char live[512], bak[512];
    sceClibSnprintf(live, sizeof(live), "%s%s", dir, name);
    sceClibSnprintf(bak, sizeof(bak), "%s%s", backup_dir, name);
    long long live_sz;
    if (!save_recover_transaction(live, name, &live_sz)) return;
    const long long bak_sz = save_size(bak);
    if (live_sz < -1 || bak_sz < -1) return;

    /* A checkpoint is written twice: first an empty bundle of 40 bytes, and about a
     * second later, after the event log, the real one. A game closed in between left
     * the empty one, which passed for a save and, a boot later, for its backup. */
    const int placeholder = floor_sz == 40 && live_sz == 40;

    if ((live_sz < floor_sz || (placeholder && bak_sz > 40)) && bak_sz >= floor_sz) {
        if (file_copy(bak, live)) {
            l_warn("SAVEGUARD: ★ RESTORED %s from backup (%lld bytes) — the live copy "
                   "had %lld usable bytes (minimum %lld), so the last write to it never "
                   "completed",
                   name, bak_sz, live_sz, floor_sz);
        } else {
            l_warn("SAVEGUARD: %s is broken and the restore from %s FAILED", live, bak);
        }
        return;
    }

    /* Only a file that passes the floor is allowed to become the backup. Otherwise a
     * truncated save would overwrite the last good copy of itself and there would be
     * nothing left to restore from.
     *
     * The size pre-filter avoids unnecessary reads: files_identical() reads BOTH files
     * end to end, and this runs over the whole save set on every boot before the engine
     * starts. Different sizes prove different content immediately. Equal-size files
     * are still compared byte-for-byte even when FAT reports the same timestamp,
     * because multiple writes can land in one coarse filesystem clock tick. */
    if (live_sz < floor_sz || placeholder) {
        if (live_sz >= 0) save_set_aside(live, bak, name);
        return;
    }

    /* ★★ 2026-08-16 — A BACKUP MUST NOT RATCHET DOWNWARDS.
     *
     * The floor above catches a save that was cut off mid-write, and nothing else. It
     * cannot catch a file that was rewritten SHORTER but still structurally valid --
     * and that is exactly what the engine's own event-log wipe produces
     * (EventStorage::DeleteEvents(0, 0xFFFFFFFF); see the guard in patch.c). The
     * sequence that follows is the one the player reports as "my choices got deleted":
     *
     *     session N   the log is emptied in memory and written out, small but valid
     *     boot  N+1   this function sees a live file above the floor, so it copies it
     *                 over the backup -- destroying the last copy that still held the
     *                 choices, using the very mechanism meant to protect them
     *
     * Within one playthrough these files only grow: the event log appends, and a save
     * bundle accumulates resources. A large SHRINK is therefore never routine. It has
     * exactly two causes, and neither wants a backup refresh:
     *
     *     data loss              -> the old backup is the only surviving copy, keep it
     *     the player deleted the slot and started over
     *                            -> the backup is stale but INERT. Nothing restores it
     *                               while the live file exists and passes the floor,
     *                               and the new playthrough overwrites it as soon as it
     *                               grows past this threshold again.
     *
     * So refusing costs a few stale kilobytes in the harmless case and saves the
     * playthrough in the harmful one. Half is deliberately generous -- it ignores
     * ordinary rewrites and fires only on a collapse. */
    /* ☠ AND IT MUST CONVERGE, or it trades one data-loss bug for another.
     *
     * Holding the larger backup indefinitely is wrong for the deleted-slot case: the
     * stale backup stays eligible for the RESTORE branch at the top of this function,
     * so a later interrupted save on the NEW playthrough would be "repaired" with the
     * OLD one. Before this guard existed the backup would have been refreshed to the
     * new small file and that restore would have been correct.
     *
     * The two cases are indistinguishable in a single boot but trivially separable
     * across two, because they differ in what happens next:
     *   - an event-log wipe is noticed immediately and the player relaunches, so the
     *     live file is back above the threshold by the next boot;
     *   - a deleted slot is permanent, so the collapse is STILL there next boot.
     * So: refuse once, and record that we did. If the same file is still collapsed on
     * the following boot, believe it and refresh. One held marker per file, removed as
     * soon as it is acted on, and never on the live-data side of the card. */
    char held[512];
    sceClibSnprintf(held, sizeof(held), "%s%s.held", backup_dir, name);
    if (bak_sz >= floor_sz && live_sz * 2 < bak_sz) {
        if (!file_exists(held)) {
            const char note[] = "backup refresh refused once: live file collapsed\n";
            if (file_save(held, (const uint8_t *)note, sizeof(note) - 1)) {
                l_warn("SAVEGUARD: ★ NOT refreshing the backup of %s — the live file has "
                       "collapsed from %lld to %lld bytes. Within a playthrough these "
                       "files only grow, so this is either data loss (in which case %s is "
                       "now the only copy that still has it) or a slot the player "
                       "deleted. Holding the larger backup for ONE boot; if the file is "
                       "still this small next time, the deletion is real and the backup "
                       "is refreshed then.", name, bak_sz, live_sz, bak);
                return;
            }
            /* ☠ WITHOUT THE MARKER THERE IS NO SECOND BOOT. The one-boot grace is
             * implemented BY the marker, so if it cannot be written (card full -- which
             * is also how saves get truncated in the first place) the refusal would
             * repeat on every future boot and the backup would never track a genuinely
             * restarted playthrough. Converge instead of holding forever. */
            l_warn("SAVEGUARD: could not write %s, so the one-boot grace cannot be "
                   "recorded — refreshing the backup of %s now rather than refusing on "
                   "every future boot", held, name);
        } else {
            remove(held);
            l_info("SAVEGUARD: %s is still collapsed (%lld bytes vs a %lld-byte backup) "
                   "a second boot running — treating it as a deliberately restarted slot "
                   "and refreshing the backup, so a future interrupted save is repaired "
                   "from THIS playthrough rather than the previous one.",
                   name, live_sz, bak_sz);
        }
    } else if (file_exists(held)) {
        /* Healthy size: drop any stale marker so the one-boot grace is not consumed by
         * an unrelated collapse much later. */
        remove(held);
    }

    /* Do not trust equal FAT timestamps as proof of equal content. A same-size save
     * rewrite can complete within the filesystem's timestamp tick; skipping the byte
     * comparison leaves the backup one choice/settings generation behind and makes a
     * later recovery silently roll the player back. */
    if (live_sz == bak_sz) {
        /* Leave a good backup in place if its contents cannot be compared. */
        const int same = files_identical(live, bak, live_sz);
        if (same != 0) return;
    }
    if (!file_copy(live, bak)) {
        l_warn("SAVEGUARD: could not refresh the backup of %s — the next "
               "interrupted save has nothing to fall back to", name);
    }
}

#define SAVE_NAME_MAX 128
#define SAVE_SCAN_MAX 256

/* Directory entries can be the canonical live name or a transaction sidecar. Return
 * the canonical name so a missing live file with only `name.new`/`name.old` still gets
 * a recovery pass. The old scanner ignored those entries, making its documented
 * missing-live recovery branch unreachable. */
static int save_entry_canonical_name(const char *entry, char *out, size_t out_sz) {
    if (!entry || !out || out_sz == 0) return 0;
    if (strlen(entry) >= out_sz) return 0;
    if (save_name_is_backed_up(entry)) {
        sceClibSnprintf(out, out_sz, "%s", entry);
        return 1;
    }

    const size_t n = strlen(entry);
    if (n <= 4 || (strcmp(entry + n - 4, ".new") != 0 &&
                   strcmp(entry + n - 4, ".old") != 0 &&
                   strcmp(entry + n - 4, ".tmp") != 0) || n - 4 >= out_sz) {
        return 0;
    }
    sceClibMemcpy(out, entry, n - 4);
    out[n - 4] = '\0';
    return save_name_is_backed_up(out);
}

void mcsm_save_backup_pass(void) {
    static const char *const kDir    = DATA_PATH "Temp/";
    static const char *const kBackup = DATA_PATH "Temp/backup/";

    DIR *d = opendir(kDir);
    if (!d) {
        l_warn("SAVEGUARD: cannot open %s — no save-integrity pass this boot", kDir);
        return;
    }

    if (!file_mkpath(DATA_PATH "Temp/backup/.keep", 0777)) {
        l_warn("SAVEGUARD: could not create %s — saves have no backup", kBackup);
        closedir(d);
        return;
    }

    /* ☠ COLLECT FIRST, THEN ACT. save_backup_one() removes sidecars and renames files
     * inside kDir, and mutating a directory while an readdir() traversal over it is
     * still open is undefined -- on FAT it can skip or repeat entries. A skipped entry
     * silently gets no backup that boot, and the "checked N" line below would report a
     * count that omits it, so the gap would be invisible. */
    char (*names)[SAVE_NAME_MAX] = malloc(sizeof(*names) * SAVE_SCAN_MAX);
    if (!names) {
        l_warn("SAVEGUARD: out of memory for the save-directory scan — skipping the "
               "integrity pass this boot");
        closedir(d);
        return;
    }

    int considered = 0;
    int truncated = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char canonical[SAVE_NAME_MAX];
        if (!save_entry_canonical_name(e->d_name, canonical, sizeof(canonical))) {
            continue;
        }
        char probe[512];
        sceClibSnprintf(probe, sizeof(probe), "%s%s", kDir, e->d_name);
        if (is_dir(probe)) {
            continue;
        }
        int duplicate = 0;
        for (int i = 0; i < considered; ++i) {
            if (strcmp(names[i], canonical) == 0) { duplicate = 1; break; }
        }
        if (duplicate) continue;
        if (considered >= SAVE_SCAN_MAX) {
            truncated = 1;
            break;
        }
        sceClibSnprintf(names[considered], SAVE_NAME_MAX, "%s", canonical);
        considered++;
    }
    closedir(d);

    if (truncated) {
        /* No silent caps: say which files were left unprotected rather than reporting
         * a clean pass over a subset. */
        l_warn("SAVEGUARD: more than %d save files in %s — only the first %d are "
               "backed up this boot", SAVE_SCAN_MAX, kDir, SAVE_SCAN_MAX);
    }

    for (int i = 0; i < considered; ++i) {
        save_backup_one(kDir, kBackup, names[i]);
    }
    free(names);

    /* ☠ A MISSING FILE IS LEFT ALONE, IN BOTH DIRECTIONS.
     *
     * There was a second sweep here that restored any backup with no live counterpart.
     * It could not tell a save that vanished mid-write from a save the PLAYER DELETED:
     * deleting a slot in-game unlinks the bundle and its event log, and the next boot
     * copied them straight back. Worse, restoration was per-file, so a slot could
     * return as a bundle and an event log from different points in time.
     *
     * The obvious repair -- delete the orphaned backup instead -- is the same mistake
     * inverted: it destroys the safety net for a file that was genuinely lost. Neither
     * direction can be chosen correctly without knowing WHY the file is gone, and
     * nothing here knows that.
     *
     * So a missing file is simply not this pass's business. That is not a gap: the
     * engine truncates and rewrites in place, so an interrupted save leaves a SHORT
     * file, which save_backup_one() above does restore. An orphaned backup just sits
     * there costing a few KB, and if the slot is ever recreated under the same name it
     * is refreshed on the next boot anyway. */
    l_info("SAVEGUARD: checked %d save file(s) in %s against %s", considered, kDir, kBackup);
}


static void verify_data_files(void) {
    for (int i = 0; i < (int)(sizeof(g_modules) / sizeof(g_modules[0])); ++i) {
        const char *prepared_path=mcsm_data_library_path(g_modules[i].name);
        if(prepared_path)g_modules[i].path=prepared_path;
        if (!file_exists(g_modules[i].path)) {
            fatal_loader_error("A game library is missing: %s (%s).\n\n"
                        "To fix it: copy the Android PowerVR 1.37 APK into ux0:data/mcsm and reopen the game. "
                        "Setup takes the libraries from it. Your saves are kept.",
                        g_modules[i].name, g_modules[i].path);
        }
    }
}

static void load_all_modules(void) {
    for (int i = 0; i < (int)(sizeof(g_modules) / sizeof(g_modules[0])); ++i) {
        char physical[544];off_t offset=0,length=0;
        int slice=mcsm_data_lookup(g_modules[i].path,physical,sizeof(physical),&offset,&length);
        int rc=slice?so_file_load_range(g_modules[i].mod,physical,(uint32_t)offset,(size_t)length,g_modules[i].load_addr):
                     so_file_load(g_modules[i].mod,g_modules[i].path,g_modules[i].load_addr);
        if (rc < 0) {
            l_fatal("Could not load %s.", g_modules[i].name);
            fatal_loader_error("A game library could not be loaded: %s (%s).\n\n"
                               "It is damaged or from another APK version. To fix it: delete "
                               "ux0:data/mcsm/assets/runtime/runtime.pack, copy the Android PowerVR 1.37 APK into "
                               "ux0:data/mcsm and reopen the game. Your saves are kept.",
                               g_modules[i].name, g_modules[i].path);
        }
        l_success("Loaded %s.", g_modules[i].name);
    }
}

static void relocate_all_modules(void) {
    for (int i = 0; i < (int)(sizeof(g_modules) / sizeof(g_modules[0])); ++i) {
        so_relocate(g_modules[i].mod);
        l_success("Relocated %s.", g_modules[i].name);
    }
}

static void resolve_all_imports(void) {
    for (int i = 0; i < (int)(sizeof(g_modules) / sizeof(g_modules[0])); ++i) {
        resolve_imports(g_modules[i].mod);
        l_success("Resolved imports for %s.", g_modules[i].name);
    }
}

static void flush_all_caches(void) {
    for (int i = 0; i < (int)(sizeof(g_modules) / sizeof(g_modules[0])); ++i) {
        so_flush_caches(g_modules[i].mod);
        l_success("Flushed caches for %s.", g_modules[i].name);
    }
}

static void initialize_all_modules(void) {
    for (int i = 0; i < (int)(sizeof(g_modules) / sizeof(g_modules[0])); ++i) {
        so_initialize(g_modules[i].mod);
        l_success("Initialized %s.", g_modules[i].name);
    }
}

void soloader_init_all() {
    /* main() initializes telemetry once. Keep a build identity in production. */
    telemetry_stamp("[BOOT] BUILD=2026-12-27-r364-LOCAL-2.0");
    telemetry_log("BOOT", "soloader_init_all start");

    /* Input bindings are read before any worker: the poll only ever does array
     * reads, and nothing may change them once the engine is running. */
    mcsm_bindings_load();

    /* SELECT opens settings once, before data/mod preparation and native config. */
    /* AppUtil is initialized by main before one-time language selection. */


    // Clocks. Stock scePowerSetArmClockFrequency caps at 444MHz; going higher
    // (up to 500) needs a kernel OC plugin that unlocks the PLL. We ATTEMPT the
    // requested value, fall back to 444 if the set is rejected, then read the
    // clock BACK so the log tells us exactly what the hardware accepted.
    // ONE-DOC config: settings/graphics.txt `clock` is either a pinned ARM MHz
    // value or `adaptive`. GPU clock remains the loader's fixed safe target.
    // The ARM clock set here is the BOOT = governor CEILING (arm_max); during gameplay
    // the adaptive governor (patch.c mcsm_clock_governor_tick) scales ARM DOWN toward
    // arm_min when scenes are light+smooth and jumps back up the instant a frame is
    // heavy OR the render is dropping. Booting at the ceiling keeps module-load +
    // first-scene shader compiles fast.
    McsmClockCfg clkcfg;
    mcsm_read_clock_cfg(&clkcfg);
    int want_arm = clkcfg.arm_max;   /* boot at the governor ceiling */
    int want_gpu = clkcfg.gpu;
    int rc_arm = scePowerSetArmClockFrequency(want_arm);
    if (rc_arm < 0 && want_arm > 444) {
        l_info("CLOCK: 500MHz unavailable (0x%08X), selecting 444MHz", (unsigned)rc_arm);
        want_arm = 444;
        rc_arm = scePowerSetArmClockFrequency(want_arm);
    }
    mcsm_set_boot_arm_target(want_arm);
    scePowerSetBusClockFrequency(222);
    int rc_gpu = scePowerSetGpuClockFrequency(want_gpu);
    if (rc_gpu < 0 && want_gpu > 222) { scePowerSetGpuClockFrequency(222); want_gpu = 222; }
    scePowerSetGpuXbarClockFrequency(166);
    /* ☠☠ THE scePowerGet* READBACKS ARE NOT TRUSTWORTHY ON THIS SYSTEM, AND BELIEVING
     * THEM COSTS A DIAGNOSIS.
     *
     * Device log 2026-08-18 (r153): every one of them came back 111 -- arm 444->111,
     * gpu 222->111, bus 222->111, xbar 166->111 -- with rc=0 on every set. Four
     * independent clock domains reporting the identical minimum is not four clamped
     * domains, it is a readback artifact. The same log proves the hardware was fine:
     * a steady 30.0fps present cadence and audio delivered at exactly 44100Hz with zero
     * underruns, neither of which is possible on a 111MHz ARM.
     *
     * Reported anyway, because a CHANGE in these numbers is still informative -- but
     * never again as the headline, and always next to a number that is actually
     * measured. The busy-loop below is that number: a fixed amount of integer work
     * timed against sceKernelGetSystemTimeWide(), which is a real wall clock. It costs
     * about a millisecond, once, at boot, and it answers "is this CPU actually fast?"
     * without asking the power manager anything. */
    unsigned measured_mhz = 0;
    {
        volatile uint32_t acc = 0;
        const uint64_t t0 = sceKernelGetSystemTimeWide();
        for (uint32_t i = 0; i < 200000u; ++i) {
            acc += i ^ (acc >> 3);
        }
        const uint64_t t1 = sceKernelGetSystemTimeWide();
        const uint64_t us = (t1 > t0) ? (t1 - t0) : 1u;
        /* ~4 ARM instructions per iteration at 1 IPC; the absolute figure is a rough
         * calibration, but the RATIO between a healthy and a throttled boot is not. */
        measured_mhz = (unsigned)((200000ull * 4ull) / us);
        (void)acc;
    }

    l_info("CLOCK: arm req=%d reported=%dMHz (rc=0x%08X) | gpu req=%d reported=%dMHz "
           "(rc=0x%08X) | bus reported=%dMHz || ★ MEASURED ~%uMHz from a timed work "
           "loop. TRUST THE MEASURED NUMBER: the scePowerGet* readbacks have been "
           "observed returning 111 for all four domains on a console that was provably "
           "running at full speed. If measured is also ~110 the CPU really is throttled; "
           "if measured is ~400+ the reported values are simply wrong.",
           want_arm, scePowerGetArmClockFrequency(), (unsigned)rc_arm,
           want_gpu, scePowerGetGpuClockFrequency(), (unsigned)rc_gpu,
           scePowerGetBusClockFrequency(), measured_mhz);

#ifdef USE_SCELIBC_IO
    if (fios_init(DATA_PATH) == 0)
        l_success("FIOS initialized.");
#endif

    if (!module_loaded("kubridge")) {
        l_fatal("kubridge is not loaded.");
        fatal_loader_error("The kubridge plugin is not running. The game needs it to load.\n\n"
                           "To fix it: copy kubridge.skprx into ur0:tai, add the line ur0:tai/kubridge.skprx under *KERNEL "
                           "in ur0:tai/config.txt "
                           "(or ux0:tai/config.txt), reboot the Vita, then open the game again.");
    }
    l_success("kubridge check passed.");
    /* Before the first-time setup, not after it: nobody should wait through an
     * 800 MB check only to be told this. glutil.c repeats it at renderer start. */
    mcsm_check_shader_compiler();

    mcsm_boot_settings_check();
    mcsm_data_prepare();
    mcsm_boot_settings_check();
    verify_data_files();

#ifdef USE_PVR_PSP2
    l_info("PVR: loading PVR kernel modules...");
    pvr_load_modules();
    l_info("PVR: initializing PVR apphint...");
    pvr_init_apphint();
    {
        const int fb_w = mcsm_get_framebuffer_width();
        const int fb_h = mcsm_get_framebuffer_height();
        l_info("PVR: initializing EGL early before Android module init...");
        pvr_init_gl(fb_w, fb_h);
        pvr_release_current();
    }
#endif

    load_all_modules();

    ensure_runtime_directories();
    /* Resolve language and mods before freezing game.txt for worker threads. */
    mcsm_write_default_settings();
    (void)mcsm_cfg();
    (void)mcsm_game();
    ensure_episode2_available_descriptor();
    ensure_all_chapter_descriptors();   /* CH2-CH8: auto-detect any chapter whose archives are present */
    migrate_stranded_saves();
    /* ☠ ORDER MATTERS, AND NOT THE WAY IT FIRST LOOKS.
     *
     * Completed transaction stages recover before migration/mirroring. The prefs
     * reconciliation still runs BEFORE backup restoration/refresh. Putting that pass
     * first loses settings: it restores Temp/prefs.prop from a copy that is one boot
     * old and file_copy stamps it with the CURRENT time, so the reconciliation that
     * follows sees the restored file as the newest of the pair and copies its stale
     * contents over an intact, current data-root copy. Both sides end up a generation
     * behind and the good one is gone -- the exact loss the mirror exists to prevent.
     *
     * Reconciling first means a truncated <Temp> copy is repaired from the data root
     * (real, current data) before the backup pass ever considers restoring it, and by
     * then the file is above its floor so no restore fires at all. The backup only
     * gets to act when BOTH copies are broken, which is the case it is actually for.
     *
     * Integrity still precedes seed_empty_prefs_files(), or a zero-length prefs.prop
     * would be indistinguishable from the empty seed. */
    mirror_crowd_choice_data();   /* MUST precede the empty seed — see there */
    if (!mcsm_sync_prefs_files()) {
        fatal_loader_error("Could not safely recover an interrupted preferences save.\n"
                    "All surviving generations were kept.\n"
                    "Check free space and retry before loading the game.");
    }
    mcsm_save_backup_pass();
    mcsm_online_start();
    mcsm_cloud_prepare();
    seed_empty_prefs_files();
    /* The replaceable starter cache lives in the data folder. Index it before
     * the engine starts; missing entries are appended there during gameplay. */
    mcsm_perf_start();
    mcsm_sampler_start();
    mcsm_program_cache_start();

    relocate_all_modules();
    resolve_all_imports();

    so_patch();
    l_success("Patches applied.");

    flush_all_caches();
    /* Constructors can cache the online CPU count before run_game starts.
     * Confirm the allowed mask before any Android initializer sizes a pool. */
    mcsm_apply_thread_core_mask("module initialization");
    initialize_all_modules();

#ifdef USE_PVR_PSP2
    l_info("PVR: EGL was initialized before Android module init; skipping gl_preload.");
#else
    gl_preload();
    l_success("OpenGL preloaded.");
#endif

    jni_init();
    l_success("FalsoJNI initialized.");

    controls_init();
    l_success("Controls initialized.");
}
