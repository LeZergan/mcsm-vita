/*
 * Copyright (C) 2021      Andy Nguyen
 * Copyright (C) 2021-2022 Rinnegatamante
 * Copyright (C) 2022-2024 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "utils/init.h"

#include "utils/dialog.h"
#include "utils/glutil.h"
#ifdef USE_PVR_PSP2
#include "utils/pvr_init.h"
#endif
#include "utils/logger.h"
#include "utils/utils.h"
#include "utils/telemetry.h"
#include "java_runtime.h"

#include <reimpl/controls.h>

#include <string.h>
#include <strings.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <dirent.h>
#include <sys/stat.h>

#include <psp2/appmgr.h>
#include <psp2/apputil.h>
#include <psp2/kernel/clib.h>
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
        { DATA_PATH "diag", DATA_PATH "diag/.keep" },
        { DATA_PATH "diag/shaders", DATA_PATH "diag/shaders/.keep" },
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

/* CH2 REAL MOUNT, take 2 (2026-07-02): the patch.c runtime approach (pcall
 * NetworkAPICloudMountAllContent / DoString+RegisterSetDescription from a
 * native hook) was confirmed non-functional by device log: all three calls
 * returned rc=0 (no Lua error) but ResourceSetExists('Minecraft102') stayed
 * false — RegisterSetDescription is not a real _G global reachable from an
 * ad-hoc DoString chunk; it's only injected into the sandboxed environment
 * the engine's own resource-description FILE LOADER builds when it scans a
 * directory for _resdesc_50_*.lua files (that's how NetworkAPICloudMount*
 * would normally deliver content on Android too — by dropping files where
 * the scanner looks, not by calling Lua directly).
 *
 * The 101-102_Available descriptor above proves that scanner path works:
 * a .lua file written into assets/ before boot gets discovered, executed
 * with a real RegisterSetDescription, and shows up as
 * "TRACE: ResourceSetEnable('101-102_Available')" in the log. Do the same
 * for the REAL Minecraft102 episode set — write its descriptor into
 * assets/ (where the scanner looks) with gameDataArchives pointing at
 * absolute Net/ paths (where the actual ~767MB of episode data lives, left
 * there so we don't copy it). Only the single verified-correct 1004-byte
 * upstream descriptor is used as source of truth; the other *_02*.lua
 * files the chapter-2 upload dropped into Net/ are 1-byte placeholders
 * (not real content) and must NOT be re-registered. */
/* CH2 take 3 (2026-07-02 production): the Net/-based descriptor registered
 * the set (menu showed Ep2 installed) but the engine NEVER opened the Net/
 * archives -- launching Ep2 hung forever on a blank screen with zero
 * archive I/O. Every archive that actually works in this port loads from
 * DATA_PATH "assets/" through the AAssetManager flow. So Episode 2's
 * archives were MOVED into assets/ (FTP, 2026-07-02) and the ORIGINAL
 * upstream 102 descriptors (Minecraft102 + Android102 + JesseMale102 +
 * Shaders102 + languages + D102 packs, all `_currentDirectory`-relative)
 * were dropped verbatim into assets/, where the boot ResDesc scanner
 * registers them exactly like the working 101 sets. This fallback
 * generator now only covers a fresh install where the descriptor is
 * missing but the archive is already in assets/ -- and emits the same
 * assets/-relative content as the upstream file. */
static void ensure_minecraft102_descriptor(void) {
    const char *marker_archive = DATA_PATH "assets/MCSM_android_Minecraft102_data.ttarch2";
    const char *desc_path = DATA_PATH "assets/_resdesc_50_Minecraft102_android-pvr.lua";

    if (!file_exists(marker_archive) || file_exists(desc_path)) {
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
        "set.name = \"Minecraft102\"\n"
        "set.setName = \"Minecraft102\"\n"
        "set.descriptionFilenameOverride = \"_resdesc_50_Minecraft102_android-pvr.lua\"\n"
        "set.logicalName = \"<Minecraft102>\"\n"
        "set.logicalDestination = \"<>\"\n"
        "set.priority = 102\n"
        "set.localDir = _currentDirectory\n"
        "set.enableMode = \"bootable\"\n"
        "set.version = \"trunk\"\n"
        "set.descriptionPriority = 0\n"
        "set.gameDataName = \"Minecraft102 Game Data\"\n"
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
        "    _currentDirectory .. \"MCSM_android-pvr_Minecraft102_txmesh.ttarch2\",\n"
        "    _currentDirectory .. \"MCSM_android_Minecraft102_anichore.ttarch2\",\n"
        "    _currentDirectory .. \"MCSM_android_Minecraft102_data.ttarch2\",\n"
        "    _currentDirectory .. \"MCSM_android_Minecraft102_ms.ttarch2\",\n"
        "    _currentDirectory .. \"MCSM_android_Minecraft102_voice.ttarch2\"\n"
        "}\n"
        "RegisterSetDescription(set)\n";

    const size_t len = strlen(k_desc);
    const size_t written = fwrite(k_desc, 1, len, fp);
    if (fflush(fp) != 0 || written != len) {
        l_warn("CH2: failed writing %s errno=%d", desc_path, errno);
    } else {
        l_info("CH2: created real Minecraft102 episode descriptor at %s", desc_path);
    }
    fclose(fp);
}

/* GENERIC CHAPTER AUTO-DETECT (2026-07-06): for any chapter N whose data archive
 * is present in assets/ but has no descriptor yet, generate a working descriptor
 * (same shape as the Minecraft102 one, templated with the chapter number). This is
 * a FALLBACK — if the user drops the chapter's REAL _resdesc_50_*.lua alongside the
 * archives, file_exists(desc_path) is true and we skip (real one wins). Result:
 * drop a chapter's archives (+ optional real descriptors) into ux0:data/mcsm/assets/
 * and it is detected + mounts on next boot, with NO code change per chapter. */
static void ensure_chapter_descriptor(int ch) {
    char marker[256], desc_path[256], buf[2048];
    snprintf(marker, sizeof(marker), DATA_PATH "assets/MCSM_android_Minecraft10%d_data.ttarch2", ch);
    snprintf(desc_path, sizeof(desc_path), DATA_PATH "assets/_resdesc_50_Minecraft10%d_android-pvr.lua", ch);
    if (!file_exists(marker) || file_exists(desc_path)) return;
    if (!file_mkpath(desc_path, 0777)) { l_warn("CH%d: mkpath fail %s", ch, desc_path); return; }
    FILE *fp = fopen(desc_path, "wb");
    if (!fp) { l_warn("CH%d: create fail %s errno=%d", ch, desc_path, errno); return; }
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
    if (n > 0 && (size_t)n < sizeof(buf) && fwrite(buf, 1, (size_t)n, fp) == (size_t)n) {
        fflush(fp);
        l_info("CH%d: auto-generated Minecraft10%d descriptor (archive present, no real desc)", ch, ch);
    }
    fclose(fp);
}
static void ensure_all_chapter_descriptors(void) {
    for (int ch = 3; ch <= 8; ch++) ensure_chapter_descriptor(ch);
}

/* SAVE SYSTEM SUPPORT (2026-07-02, production pass) ---------------------
 *
 * 1) migrate_stranded_saves(): one intermediate build (SAVEREDIRECT2, with
 *    the since-removed GetBaseUserDirectory override active) wrote the real
 *    save files to the doubled path DATA_PATH "User/Temp/..." instead of
 *    DATA_PATH "Temp/...". Any saves made on that build are invisible to
 *    the fixed builds. Move them to the right place at boot (same volume;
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
static int save_name_is_backed_up(const char *name);
static long long save_min_size(const char *name);

/* Only an explicit rollback file proves that a missing destination was
 * being replaced. Orphan backups alone could belong to a deleted slot. */
static int name_has_suffix(const char *name, size_t n, const char *suffix, size_t sn) {
    return n > sn && strcmp(name + n - sn, suffix) == 0;
}

static void scan_save_repairs(const char *dir, int migrate) {
    const char suffix[] = ".mcsm-prev";
    /* utils.c stage_copy's scratch file. It is only ever published by rename, so
     * one left behind is a mirror/backup copy cut off by a crash or power loss and
     * safe to drop before the game starts. When the cut-off copy was a restore,
     * the file it was replacing is in .mcsm-prev, which the code below puts back
     * whatever its size so the backup pass can run the restore again. */
    const char scratch[] = ".mcsm-copy";
    /* The short live file the repair below moves aside while it swaps a rollback
     * in. One left behind means that repair was cut off: it was never a complete
     * copy, so it is put back only when nothing else holds the name. */
    const char aside[] = ".mcsm-empty";
    DIR *d = opendir(dir);
    if (!d) return;
    struct Pending { struct Pending *next; char name[]; } *list = NULL;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (migrate) {
            if (!save_name_is_backed_up(e->d_name)) continue;
        } else if (!name_has_suffix(e->d_name, n, suffix, sizeof(suffix) - 1) &&
                   !name_has_suffix(e->d_name, n, scratch, sizeof(scratch) - 1) &&
                   !name_has_suffix(e->d_name, n, aside, sizeof(aside) - 1)) continue;
        struct Pending *item = malloc(sizeof(*item) + n + 1);
        if (!item) { l_warn("SAVEGUARD: incomplete scan of %s", dir); break; }
        memcpy(item->name, e->d_name, n + 1);
        item->next = list;
        list = item;
    }
    closedir(d);
    /* Modifying the directory during readdir can skip subsequent entries. */
    while (list) {
        struct Pending *item = list;
        list = item->next;
        char name[512];
        int len_name = snprintf(name, sizeof(name), "%s", item->name);
        free(item);
        if ((size_t)len_name >= sizeof(name)) continue;
        if (migrate) {
            char src[512], dst[512];
            if ((size_t)snprintf(src, sizeof(src), "%s%s", dir, name) >= sizeof(src) ||
                (size_t)snprintf(dst, sizeof(dst), DATA_PATH "Temp/%s", name) >= sizeof(dst)) continue;
            struct stat st;
            if (stat(src, &st) || !S_ISREG(st.st_mode) ||
                st.st_size < save_min_size(name)) continue;
            if (stat(dst, &st) == 0 || errno != ENOENT) continue;
            if (rename(src, dst)) l_warn("SAVEMIGRATE: kept %s after failed move", src);
            continue;
        }
        char prev[512], live[512];
        if ((size_t)snprintf(prev, sizeof(prev), "%s%s", dir, name) >= sizeof(prev)) continue;
        if (name_has_suffix(name, (size_t)len_name, scratch, sizeof(scratch) - 1)) {
            if (remove(prev)) l_warn("SAVEGUARD: cannot remove stale %s", prev);
            else l_info("SAVEGUARD: removed interrupted copy %s", prev);
            continue;
        }
        if (name_has_suffix(name, (size_t)len_name, aside, sizeof(aside) - 1)) {
            /* `prev` holds the .mcsm-empty path here. */
            size_t alen = strlen(prev) - (sizeof(aside) - 1);
            memcpy(live, prev, alen);
            live[alen] = 0;
            struct stat ast;
            if (stat(live, &ast) == 0) {
                if (remove(prev)) l_warn("SAVEGUARD: cannot remove stale %s", prev);
            } else if (errno == ENOENT) {
                /* A rollback for the name, if any, is handled on its own entry and
                 * replaces this. If there is none, a short live file is still worth
                 * more than a missing one: the backup pass restores a short file. */
                char rb[544];
                snprintf(rb, sizeof(rb), "%s%s", live, suffix);
                if (!file_exists(rb) && rename(prev, live) != 0)
                    l_warn("SAVEGUARD: could not put back %s", prev);
            }
            continue;
        }
        size_t len = strlen(prev) - (sizeof(suffix) - 1);
        memcpy(live, prev, len);
        live[len] = 0;
        const char *base = live + strlen(dir);
        if (!save_name_is_backed_up(base) && strcasecmp(base, "choice.prop")) continue;
        long long minimum = save_min_size(base);
        struct stat st;
        if (!stat(live, &st)) {
            if (!S_ISREG(st.st_mode)) {
                continue;
            }
            if (st.st_size >= minimum) {
                if (remove(prev)) l_warn("SAVEGUARD: cannot retire %s", prev);
            } else if (file_size(prev) >= minimum) {
                /* Preserve both if the live entry cannot safely be moved. A
                 * leftover .mcsm-empty from an earlier cut-off repair is only ever
                 * a short file, so it must not block this one. */
                char empty[544];
                snprintf(empty, sizeof(empty), "%s%s", live, aside);
                if (file_exists(empty)) remove(empty);
                if (!file_exists(empty) && !rename(live, empty)) {
                    if (rename(prev, live)) rename(empty, live);
                    else remove(empty);
                }
            } else if (remove(prev)) {
                /* Neither copy is complete, so the rollback is worth no more than
                 * the live file. Left in place it would make every later replace
                 * of this name fail, the restore from backup below included. */
                l_warn("SAVEGUARD: cannot retire %s", prev);
            }
        } else if (errno == ENOENT && rename(prev, live) != 0) {
            /* The live file was moved aside and never replaced. Put it back WHATEVER
             * ITS SIZE: the backup pass restores a short live file but never a
             * missing one, so a short rollback left here would lose the slot even
             * with a good backup (a boot-time restore cut off between its two
             * renames leaves exactly that). */
            l_warn("SAVEGUARD: could not recover %s, kept %s", live, prev);
        }
    }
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
    static const char *k_paths[] = {
        DATA_PATH "prefs.prop",
        DATA_PATH "user.prop",
        DATA_PATH "game_prefs.prop",
        DATA_PATH "Temp/prefs.prop",
        DATA_PATH "Temp/user.prop",
        DATA_PATH "Temp/game_prefs.prop",
        /* choicestats.prop -- the "which choice screens has this player seen" list.
         * Kept for the case where the engine resolves the bare name directly.
         * ☠ NOTE, from reading the shipped choicestats.lua constant table: the real
         * copy lives INSIDE the save bundle, not as a loose file --
         *     read:  BundleGetResource(SaveLoad_GetSlot(), "choicestats.prop")
         *     write: BundleCreateResource(...) + PropertyCreate("Seen", ...) + Save(bundle)
         * so these two files are a harmless belt-and-braces seed, NOT the thing the
         * game actually reads. The save-bundle redirects are what make that path work. */
        DATA_PATH "choicestats.prop",
        DATA_PATH "Temp/choicestats.prop",
        /* Do NOT seed choice.prop. That is the offline crowd-statistics dataset,
         * not a generic preference file. A zero-byte placeholder makes
         * ResourceExists succeed and produces a blank/misleading results screen.
         * The builder supplies and hash-verifies the real dataset at both paths;
         * when it is absent the honest behaviour is to report stats unavailable. */
    };

    for (int i = 0; i < (int)(sizeof(k_paths) / sizeof(k_paths[0])); ++i) {
        if (file_exists(k_paths[i])) {
            continue;
        }
        FILE *fp = fopen(k_paths[i], "wb");
        if (fp) {
            fclose(fp);
            l_info("SAVESEED: created empty %s (SavePrefs needs the file to pre-exist)", k_paths[i]);
        } else {
            l_warn("SAVESEED: could not create %s errno=%d", k_paths[i], errno);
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
 * The default newlib path now mirrors at close. Only the optional bridge
 * uses the timestamp snapshots, as its stream descriptors are opaque. */
typedef struct {
    int       present;
    long long size;
    time_t    mtime;
} PrefsStamp;

static const char *const k_prefs_names[] = {
    "prefs.prop",
    "user.prop",
    "game_prefs.prop",
};
#define PREFS_NAME_COUNT ((int)(sizeof(k_prefs_names) / sizeof(k_prefs_names[0])))

#ifdef USE_SCELIBC_IO
static PrefsStamp g_prefs_before[PREFS_NAME_COUNT][2];
static int g_prefs_before_valid = 0;
#endif

static void prefs_paths(int i, char *root, size_t root_sz, char *temp, size_t temp_sz) {
    sceClibSnprintf(root, root_sz, DATA_PATH "%s", k_prefs_names[i]);
    sceClibSnprintf(temp, temp_sz, DATA_PATH "Temp/%s", k_prefs_names[i]);
}

static PrefsStamp prefs_stamp(const char *path) {
    PrefsStamp s = { 0, 0, 0 };
    struct stat st;
    if (stat(path, &st) == 0) {
        s.present = 1;
        s.size    = (long long)st.st_size;
        s.mtime   = st.st_mtime;
    }
    return s;
}

#ifdef USE_SCELIBC_IO
static int prefs_stamp_changed(const PrefsStamp *a, const PrefsStamp *b) {
    return a->present != b->present || a->size != b->size || a->mtime != b->mtime;
}
#endif
/* Byte comparison, so an identical mirror is skipped entirely. Rewriting a file with
 * its own contents is not harmless here: it moves the mtime, and the mtime is the
 * tie-breaker the boot-time reconciliation depends on. */
static int files_identical(const char *a, const char *b) {
    const long long sa = file_size(a);
    const long long sb = file_size(b);
    if (sa < 0 || sb < 0 || sa != sb) {
        return 0;
    }
    if (sa == 0) {
        return 1;
    }

    FILE *fa = fopen(a, "rb");
    if (!fa) {
        return 0;
    }
    FILE *fb = fopen(b, "rb");
    if (!fb) {
        fclose(fa);
        return 0;
    }

    long long left = sa;
    char ba[2048], bb[2048];
    while (left > 0) {
        size_t n = left > (long long)sizeof(ba) ? sizeof(ba) : (size_t)left;
        if (fread(ba, 1, n, fa) != n || fread(bb, 1, n, fb) != n ||
            memcmp(ba, bb, n)) break;
        left -= n;
    }
    int same = !left && !ferror(fa) && !ferror(fb);
    if (fclose(fb)) same = 0;
    return fclose(fa) == 0 && same;
}

static void prefs_mirror(const char *src, const char *dst, const char *why) {
    if (files_identical(src, dst)) {
        return; /* already in sync — do not churn the mtime */
    }
    if (file_copy(src, dst)) {
        l_info("PREFSYNC: mirrored %s -> %s (%s)", src, dst, why);
    } else {
        l_warn("PREFSYNC: FAILED to mirror %s -> %s (%s) — the two copies now "
               "disagree and the next boot will pick the newer one", src, dst, why);
    }
}

/* Called immediately before the native SavePrefs runs. */
#ifdef USE_SCELIBC_IO
void mcsm_prefs_snapshot_before_save(void) {
    for (int i = 0; i < PREFS_NAME_COUNT; ++i) {
        char root[256];
        char temp[256];
        prefs_paths(i, root, sizeof(root), temp, sizeof(temp));
        g_prefs_before[i][0] = prefs_stamp(root);
        g_prefs_before[i][1] = prefs_stamp(temp);
    }
    g_prefs_before_valid = 1;
}

/* Called immediately after the native SavePrefs returns. */
void mcsm_sync_prefs_after_save(void) {
    if (!g_prefs_before_valid) {
        /* No stamp to compare against (a save we did not see the start of). Fall
         * back to the boot rule, which is newest-wins rather than a fixed direction. */
        mcsm_sync_prefs_files();
        return;
    }
    g_prefs_before_valid = 0;

    int any_changed = 0;

    for (int i = 0; i < PREFS_NAME_COUNT; ++i) {
        char root[256];
        char temp[256];
        prefs_paths(i, root, sizeof(root), temp, sizeof(temp));

        const PrefsStamp root_after = prefs_stamp(root);
        const PrefsStamp temp_after = prefs_stamp(temp);
        const int root_changed = prefs_stamp_changed(&g_prefs_before[i][0], &root_after);
        const int temp_changed = prefs_stamp_changed(&g_prefs_before[i][1], &temp_after);

        if (!root_changed && !temp_changed) {
            continue;
        }
        any_changed = 1;

        if (root_changed && !temp_changed) {
            if (root_after.size > 0) {
                prefs_mirror(root, temp, "the engine wrote the data-root copy");
            }
        } else if (temp_changed && !root_changed) {
            if (temp_after.size > 0) {
                prefs_mirror(temp, root, "the engine wrote the <Temp> copy");
            }
        } else {
            /* Both moved. Take the newer, then the larger; a serialized property set
             * only grows as keys are added, so the larger one is the later state when
             * FAT's two-second timestamp cannot tell them apart. */
            const char *src = NULL;
            if (root_after.mtime > temp_after.mtime)      src = root;
            else if (temp_after.mtime > root_after.mtime) src = temp;
            else if (root_after.size > temp_after.size)   src = root;
            else if (temp_after.size > root_after.size)   src = temp;
            if (src) {
                prefs_mirror(src, src == root ? temp : root, "both copies changed");
            }
        }
    }

    if (!any_changed) {
        /* ☠ THIS LINE USED TO ASSERT THAT THE SAVE HAD FAILED. IT WAS WRONG, AND IT
         * COST A ROUND OF DEVICE TESTING.
         *
         * Device log 2026-08-11, inside SavePrefs #1:
         *     SAVEIO open fd=4 flags=0x601 ux0:data/mcsm/Temp/prefs.prop
         *     SAVEIO write fd=4 count=64 -> 64
         *     SAVETRACE: SavePrefs RETURN #1
         *     PREFSYNC: ...NO preference file changed...      <- said while it HAD
         * and the file on the card is a valid 64-byte MSV5 property set. The write
         * lands while the descriptor is still open, and stat() does not see the new
         * size until close, so a stamp taken in this window legitimately reads
         * "unchanged" for a save that worked perfectly.
         *
         * So this is now what it always was in truth: an observation that the mirror
         * had nothing to do YET, not a diagnosis. The close (and the size it makes
         * visible) happens after this hook returns; the next boot's reconciliation
         * picks the copies up. Report it as information, and say what it does not
         * mean, because the previous wording is exactly what made a working write
         * look like the bug. */
        l_info("PREFSYNC: no preference file had changed SIZE OR MTIME by the time "
               "SavePrefs returned. This does NOT mean the save failed — the engine "
               "writes through a descriptor that is still open here, and the card's "
               "directory entry only updates on close. Check for a 'SAVEIO write' on "
               "a prefs path just above this line before concluding anything.");
    }
}
#else
/* SavePrefs returning is not evidence of a committed write. */
void mcsm_prefs_snapshot_before_save(void) {}
void mcsm_sync_prefs_after_save(void) {}
#endif

/* Boot-time reconciliation: no save just happened, so the only usable signal is
 * which copy is newer. Never overwrites a newer file with an older one. */
void mcsm_sync_prefs_files(void) {
    for (int i = 0; i < PREFS_NAME_COUNT; ++i) {
        char root[256];
        char temp[256];
        prefs_paths(i, root, sizeof(root), temp, sizeof(temp));

        const PrefsStamp r = prefs_stamp(root);
        const PrefsStamp t = prefs_stamp(temp);
        const int have_root = r.present && r.size > 0;
        const int have_temp = t.present && t.size > 0;
        const char *src = NULL;

        if (have_root && !have_temp)      src = root;
        else if (have_temp && !have_root) src = temp;
        else if (have_root && have_temp) {
            if (r.mtime > t.mtime)      src = root;
            else if (t.mtime > r.mtime) src = temp;
            else if (!files_identical(root, temp))
                l_warn("PREFSYNC: different contents with matching timestamps for %s, preserving both files", root);
        }

        if (src) {
            prefs_mirror(src, src == root ? temp : root, "boot reconciliation");
        }
    }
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
 *   - a truncated live file with an intact backup can be restored;
 *     an absent slot stays absent without evidence of an interrupted rename;
 *   - a file with content whose backup differs is copied forward, so the backup is
 *     always the previous good state;
 *   - a leftover `.new` sidecar from an interrupted file_save_atomic() is either
 *     dropped (the real file survived) or promoted (the real file did not).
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
        if (n > exts[i].len && strcasecmp(name + n - exts[i].len, exts[i].ext) == 0) {
            /* choice.prop is the shipped read-only crowd dataset, not player data:
             * 114KB duplicated every boot for a file the game never writes. */
            return strcasecmp(name, "choice.prop") != 0;
        }
    }
    return 0;
}

/* The smallest size a file of this kind can legitimately have. Only ".bundle" has a
 * known floor: an EMPTY save bundle still serializes its 40-byte header, so anything
 * shorter is a write that stopped partway rather than a small save. Everything else
 * gets the one corruption signal that cannot be argued with, zero bytes. */
static long long save_min_size(const char *name) {
    const size_t n = strlen(name);
    if (n > 7 && strcasecmp(name + n - 7, ".bundle") == 0) {
        return 40;
    }
    return 1;
}

static void save_backup_one(const char *dir, const char *backup_dir, const char *name) {
    const long long floor_sz = save_min_size(name);
    char live[512];
    char bak[512];
    char sidecar[512];
    sceClibSnprintf(live, sizeof(live), "%s%s", dir, name);
    sceClibSnprintf(bak, sizeof(bak), "%s%s", backup_dir, name);
    sceClibSnprintf(sidecar, sizeof(sidecar), "%s%s.new", dir, name);

    long long live_sz = file_size(live);

    /* Legacy builds wrote .new before replacing a file. Prefer a complete
     * backup when available. Never unlink the live name to make room. */
    const long long bak_sz = file_size(bak);
    if (live_sz < 0) return;
    if (live_sz < floor_sz && bak_sz < floor_sz && file_size(sidecar) >= floor_sz) {
        if (file_commit_staged(sidecar, live))
            l_warn("SAVEGUARD: could not recover legacy sidecar %s", sidecar);
        return;
    }

    if (live_sz < floor_sz && bak_sz >= floor_sz) {
        if (file_copy(bak, live)) {
            l_warn("SAVEGUARD: ★ RESTORED %s from backup (%lld bytes) — the live copy "
                   "was %lld bytes, below the %lld-byte minimum for this file, so the "
                   "last write to it never completed",
                   name, bak_sz, live_sz, floor_sz);
        } else {
            l_warn("SAVEGUARD: %s is broken and the restore from %s FAILED", live, bak);
        }
        return;
    }

    /* Timestamps on the card are coarse. Same-size choice pages and
     * preferences can be rewritten within a single tick. Compare bytes. */
    if (live_sz < floor_sz) {
        return;
    }
    struct stat live_st;
    struct stat bak_st;
    const int have_live_st = stat(live, &live_st) == 0;
    const int have_bak_st  = stat(bak,  &bak_st)  == 0;
    if (!(have_live_st && have_bak_st &&
          live_st.st_size == bak_st.st_size &&
          files_identical(live, bak)) &&
        !file_copy(live, bak)) {
        l_warn("SAVEGUARD: could not refresh the backup of %s — the next "
               "interrupted save has nothing to fall back to", name);
        return;
    }

    /* Live file and backup are both good now, so a legacy .new sidecar can only
     * ever be used to restore data older than either of them. Left in place it
     * would be promoted the day both copies break, bringing back a save (and
     * its choices) from whichever old build wrote it. Only 1.11 and earlier wrote
     * .new, so this runs once per leftover. */
    if (file_size(sidecar) >= 0) {
        if (remove(sidecar) == 0) l_info("SAVEGUARD: removed stale legacy sidecar %s", sidecar);
        else l_warn("SAVEGUARD: could not remove stale legacy sidecar %s", sidecar);
    }
}

#define SAVE_NAME_MAX 256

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
    size_t capacity = 64;
    char (*names)[SAVE_NAME_MAX] = malloc(sizeof(*names) * capacity);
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
        if (!save_name_is_backed_up(e->d_name)) {
            continue;
        }
        if (strlen(e->d_name) >= SAVE_NAME_MAX) {
            continue;
        }
        char probe[512];
        sceClibSnprintf(probe, sizeof(probe), "%s%s", kDir, e->d_name);
        struct stat st;
        if (stat(probe, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        if ((size_t)considered == capacity) {
            if (capacity > SIZE_MAX / sizeof(*names) / 2) { truncated = 1; break; }
            void *more = realloc(names, capacity * 2 * sizeof(*names));
            if (!more) { truncated = 1; break; }
            names = more;
            capacity *= 2;
        }
        sceClibSnprintf(names[considered], SAVE_NAME_MAX, "%s", e->d_name);
        considered++;
    }
    closedir(d);

    if (truncated) {
        l_warn("SAVEGUARD: ran out of memory after %d entries in %s", considered, kDir);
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

/* PRE-WARMED SHADER CACHE (2026-07-03) -------------------------------------
 * The stutters during scene streaming (luaScenePreload bursts) are ShaccCg
 * GLSL->GXM compiles, 400-900ms each, once per never-before-seen shader --
 * a Vita hardware limit (shaders compile at runtime, there is no offline
 * path). The loader-side program cache (glutil.c) already eliminates the
 * SECOND+ encounter of every shader, but a FRESH install / cleared data
 * starts cold and stutters through the first playthrough while the cache
 * fills. Ship the cache pre-filled: a full-playthrough's worth of compiled
 * .gxp binaries (1001 programs, ~2.3MB) is bundled in the VPK as
 * app0:/progcache_seed.bin (a simple [MCPB|count|{nameLen,name,dataLen,data}
 * ...] blob) and unpacked into ux0:data/mcsm_progcache/ on first boot. Files
 * that already exist are SKIPPED (never clobber a newer/user-compiled entry),
 * so this is a one-time cold-start seed that self-disables once populated.
 * Result: a fresh device plays already-covered content with ZERO shader
 * stutters -- the compiles happened once, on the dev device, and ship
 * pre-done (the console "precompiled PSO cache" model). */
static void seed_shader_cache(void) {
    const char *dir = "ux0:data/mcsm_progcache";
    const char *blob_path = "app0:/progcache_seed.bin";

    /* Always ensure the progcache dir exists at boot, even when NO seed blob is
     * bundled (the shipping case — cache accumulates on-device). Previously the
     * mkdir lived AFTER the no-blob early-return, so a fresh install had no dir
     * until progcache_save happened to create it. Create it up front. */
    sceIoMkdir(dir, 0777);

    if (!file_exists(blob_path)) {
        return; /* no bundled cache — dir is ready, device will fill it */
    }

    FILE *bf = fopen(blob_path, "rb");
    if (!bf) {
        return;
    }

    unsigned char hdr[8];
    if (fread(hdr, 1, 8, bf) != 8 || hdr[0] != 'M' || hdr[1] != 'C' ||
        hdr[2] != 'P' || hdr[3] != 'B') {
        fclose(bf);
        l_warn("SHADERSEED: bad blob header");
        return;
    }
    sceIoMkdir(dir, 0777);
    uint32_t count = (uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) |
                     ((uint32_t)hdr[6] << 16) | ((uint32_t)hdr[7] << 24);

    static unsigned char buf[65536];
    uint32_t written = 0, skipped = 0;
    for (uint32_t i = 0; i < count; ++i) {
        unsigned char nl[2];
        if (fread(nl, 1, 2, bf) != 2) break;
        uint32_t name_len = (uint32_t)nl[0] | ((uint32_t)nl[1] << 8);
        char name[128];
        if (name_len == 0 || name_len >= sizeof(name)) break;
        if (fread(name, 1, name_len, bf) != name_len) break;
        name[name_len] = '\0';

        unsigned char dl[4];
        if (fread(dl, 1, 4, bf) != 4) break;
        uint32_t data_len = (uint32_t)dl[0] | ((uint32_t)dl[1] << 8) |
                            ((uint32_t)dl[2] << 16) | ((uint32_t)dl[3] << 24);

        char out_path[192];
        sceClibSnprintf(out_path, sizeof(out_path), "%s/%s", dir, name);

        if (file_exists(out_path) || data_len > (16u * 1024u * 1024u)) {
            /* already present (user/newer) -- skip its bytes without writing */
            uint32_t remaining = data_len;
            while (remaining > 0) {
                uint32_t chunk = remaining < sizeof(buf) ? remaining : sizeof(buf);
                if (fread(buf, 1, chunk, bf) != chunk) { remaining = 0; break; }
                remaining -= chunk;
            }
            skipped++;
            continue;
        }

        FILE *of = fopen(out_path, "wb");
        int ok = of != NULL;
        uint32_t remaining = data_len;
        while (remaining > 0) {
            uint32_t chunk = remaining < sizeof(buf) ? remaining : sizeof(buf);
            if (fread(buf, 1, chunk, bf) != chunk) { ok = 0; break; }
            if (of && fwrite(buf, 1, chunk, of) != chunk) { ok = 0; }
            remaining -= chunk;
        }
        if (of) { fflush(of); fclose(of); }
        if (ok) {
            written++;
        } else {
            if (of) remove(out_path);
        }
    }
    fclose(bf);
    l_info("SHADERSEED: pre-warmed shader cache seeded (%u written, %u already present, %u total)",
           written, skipped, count);
}

static void verify_data_files(void) {
    for (int i = 0; i < (int)(sizeof(g_modules) / sizeof(g_modules[0])); ++i) {
        if (!file_exists(g_modules[i].path)) {
            fatal_error("Missing %s at %s.\n\nCopy Android native libraries from your legally obtained APK to this path.",
                        g_modules[i].name, g_modules[i].path);
        }
    }
}

static void load_all_modules(void) {
    for (int i = 0; i < (int)(sizeof(g_modules) / sizeof(g_modules[0])); ++i) {
        if (so_file_load(g_modules[i].mod, g_modules[i].path, g_modules[i].load_addr) < 0) {
            l_fatal("Could not load %s.", g_modules[i].name);
            fatal_error("Error: could not load %s from %s.", g_modules[i].name, g_modules[i].path);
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
    /* ☠ log_reset_file() USED TO BE HERE, AND IT DESTROYED EVIDENCE.
     * telemetry_reset() at the top of main() already truncates DATA_PATH
     * "loader.log"; main() then logs `main entered`, the telemetry path, the compile
     * date/time, the heap size, and -- since r100 -- whether the boot picture came
     * up. Truncating the SAME file again here threw all of that away, so the log a
     * tester sends back could never contain the one line that says whether pic0 was
     * shown. Reset moved to the first statement of main(), ahead of every writer. */
    /* BUILD STAMP — first line of every log so old vs new eboot is unmistakable.
     * If this line is ABSENT, an OLD eboot is running (VitaShell kept it on a
     * same-Title-ID install → delete the bubble and reinstall). */
    /* telemetry_stamp, NOT telemetry_log: the stamp has to survive
     * ENABLE_TELEMETRY_LOGGING=OFF, or a production/test build is unidentifiable
     * from its own log -- which is precisely how a stale eboot gets measured. */
    /* Hand-maintained, and it HAS gone stale: an r110 device log still announced
     * itself as r109, which is actively misleading when the whole point of pulling a
     * log is to confirm which build ran. `[BOOT] build:` right below carries the
     * compiler's own __DATE__/__TIME__ and cannot drift -- cross-check against that
     * whenever this line matters. Bump this string with every build worth naming. */
    telemetry_stamp("[BOOT] BUILD=2026-08-02-r147-PUBLIC-SOURCE");
    /* What changed, in the order it matters:
     * 1. NO BOOT PICTURE, AND NO OVERLAY. r100 held pic0 until the engine drew its
     *    first frame; on device that made the (legitimately multi-minute) asset load
     *    look like a frozen picture rather than a black screen, which reads as a
     *    hang, so it was removed in r101 along with splash.c/.h and splash.raw. The
     *    procedural loading-screen overlay (loading_screen.c, loadscreen.txt /
     *    noloadscreen.txt) is gone too. The boot is blank until the engine presents.
     *    ☠ THE LOAD LENGTH IS UNCHANGED by any of this -- the picture only ever
     *    altered what was on screen while it happened.
     * 0. STICK/PAD INPUT (r105). Two independent causes of "the controls work, then
     *    stop": (a) sceCtrlSetSamplingModeExt was set ONCE at boot, and any common
     *    dialog / PS-button overlay / resume hands the pad back in the SYSTEM default
     *    mode, after which every axis reads dead-centre forever while buttons keep
     *    working; (b) sceCtrlPeekBufferPositiveExt2's return value was discarded, so a
     *    failed peek fed uninitialised stack memory in as buttons and stick positions.
     *    Both fixed in reimpl/controls.c; touch sampling got the same re-assert.
     * 1b. IDLE TIMER TICKED DURING THE LOAD (r102). sceKernelPowerTick only ran from
     *    gl_swap, which does not run until the engine's first present -- so for the
     *    whole multi-minute asset load NOTHING kept the console awake. Now ticked
     *    once a second from the watchdog thread as well. See the note in main.c.
     * 2. CHOICES SAVE. menu_stats.lua writes the choice_tracker document to
     *    "logical://<User>/choice.prop" -- TWO slashes -- and the redirect only
     *    matched one, so that write went to a location that does not bind on this
     *    port and was dropped. Both spellings are accepted now. Nothing about this
     *    needed the game to be online.
     * 3. CROWD DATA. The pre-baked choice.prop is mirrored between the data root
     *    and Temp/ so the "% of players chose" screen is never fed a zero-byte
     *    placeholder that the loader created itself.
     * 4. TROPHIES. The set is registered ONCE, not on every launch: the setup
     *    dialog only runs when the system does not already know the set. The comm
     *    id also agreed with nothing before -- packaged as MCSM00002_00, requested
     *    as MCSM00001, declared as MCSM00001_00 inside the pack -- which meant no
     *    trophies at all on a fresh install. All shipping paths now derive from the
     *    single MCSM_NP_COMM_ID definition (currently MCSM00001). */
    telemetry_log("BOOT", "soloader_init_all start");

	// Launch `app0:configurator.bin` on `-config` init param
    sceAppUtilInit(&(SceAppUtilInitParam){}, &(SceAppUtilBootParam){});
    SceAppUtilAppEventParam eventParam;
    sceClibMemset(&eventParam, 0, sizeof(SceAppUtilAppEventParam));
    sceAppUtilReceiveAppEvent(&eventParam);
    if (eventParam.type == 0x05) {
        char buffer[2048];
        sceAppUtilAppEventParseLiveArea(&eventParam, buffer);
        if (strstr(buffer, "-config"))
            sceAppMgrLoadExec("app0:/configurator.bin", NULL, NULL);
    }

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
    if (rc_arm < 0 && want_arm > 444) { scePowerSetArmClockFrequency(444); want_arm = 444; }
    scePowerSetBusClockFrequency(222);
    int rc_gpu = scePowerSetGpuClockFrequency(want_gpu);
    if (rc_gpu < 0 && want_gpu > 222) { scePowerSetGpuClockFrequency(222); want_gpu = 222; }
    scePowerSetGpuXbarClockFrequency(166);
    l_info("CLOCK: arm req=%d got=%dMHz (rc=0x%08X) | gpu req=%d got=%dMHz (rc=0x%08X) | bus=%dMHz",
           want_arm, scePowerGetArmClockFrequency(), (unsigned)rc_arm,
           want_gpu, scePowerGetGpuClockFrequency(), (unsigned)rc_gpu,
           scePowerGetBusClockFrequency());

#ifdef USE_SCELIBC_IO
    if (fios_init(DATA_PATH) == 0)
        l_success("FIOS initialized.");
#endif

    if (!module_loaded("kubridge")) {
        l_fatal("kubridge is not loaded.");
        fatal_error("Error: kubridge.skprx is not installed.");
    }
    l_success("kubridge check passed.");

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
    ensure_episode2_available_descriptor();
    ensure_minecraft102_descriptor();
    ensure_all_chapter_descriptors();   /* CH3-CH8: auto-detect any chapter whose archives are present */
    scan_save_repairs(DATA_PATH, 0);
    scan_save_repairs(DATA_PATH "Temp/", 0);
    scan_save_repairs(DATA_PATH "Temp/backup/", 0);
    scan_save_repairs(DATA_PATH "User/Temp/", 1);
    /* ☠ ORDER MATTERS, AND NOT THE WAY IT FIRST LOOKS.
     *
     * The prefs reconciliation runs BEFORE the backup pass. Putting the backup pass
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
    mcsm_sync_prefs_files();      /* recover whichever side has real settings */
    mcsm_save_backup_pass();
    seed_empty_prefs_files();
    seed_shader_cache();

    relocate_all_modules();
    resolve_all_imports();

    so_patch();
    l_success("Patches applied.");

    flush_all_caches();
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
