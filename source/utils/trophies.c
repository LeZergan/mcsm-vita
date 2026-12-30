/*
 * PS Vita trophy backend. See trophies.h for the contract.
 *
 * ★ WHY THE API IS DECLARED BY HAND: VitaSDK ships libSceNpTrophy_stub.a but NO
 * header for it (vita-headers has only psp2/np/common.h), so the prototypes below are
 * written out here. They are not guesses -- they match the calling convention used by
 * shipped Vita soloader ports that link the same stub. Getting these wrong would
 * corrupt the stack, so they are kept together, commented, and changed only with
 * evidence.
 *
 * ★ WHY UNLOCKS RUN ON THEIR OWN THREAD: sceNpTrophyUnlockTrophy writes the trophy
 * file and raises the system notification, and it BLOCKS while doing so. The engine
 * calls UnlockAchievement from its script thread mid-scene; blocking there would stall
 * the sim for the duration of a disk write. So the hook only records an ID and signals
 * a semaphore, and a dedicated low-priority thread performs the actual unlock.
 */
#include "utils/trophies.h"
#include "utils/logger.h"
#include "utils/utils.h"      /* mcsm_open_setting */
#include "utils/config.h"     /* trophy_test */
#include "utils/utils.h"      /* file_save_atomic, file_mkpath */

#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/error.h>
#include <psp2/sysmodule.h>
#include <psp2/common_dialog.h>
#include <stdio.h>
#include <errno.h>
#include <stdatomic.h>
#include <string.h>
#include <stdlib.h>
#include <stddef.h>
#include "reimpl/miniz_zlib.h"  /* ledger checksum */

/* vitaGL's swap, forward-declared: including <vitaGL.h> here collides with the
 * EGL/GLES headers this tree already pulls in.
 * ☠ The signature must match vitaGL.h EXACTLY -- `void vglSwapBuffers(GLboolean)`.
 * An earlier version here said `int vglSwapBuffers(int)`; a mismatched declaration is
 * undefined behaviour even when it happens to work on ARM, and it is the kind of thing
 * that only misbehaves once something else changes. GLboolean is unsigned char, so
 * that is spelled out rather than pulling in the GL headers. */
extern void vglSwapBuffers(unsigned char has_commondialog);

/* ---- the undocumented SceNpTrophy surface ------------------------------------- */
typedef struct {
    int sdkVersion;
    SceCommonDialogParam commonParam;
    int context;
    int options;
    uint8_t reserved[128];
} McsmTrophySetupParam;

typedef struct { uint32_t bits[4]; } McsmTrophyUnlockState;   /* 128 trophies max */

int  sceNpTrophyInit(void *unk);
int  sceNpTrophyCreateContext(int *context, const char *commId, const char *commSign, uint64_t options);
int  sceNpTrophyCreateHandle(int *handle);
int  sceNpTrophyDestroyHandle(int handle);
int  sceNpTrophyUnlockTrophy(int ctx, int handle, int id, int *platinum_id);
int  sceNpTrophyGetTrophyUnlockState(int ctx, int handle, McsmTrophyUnlockState *state, uint32_t *count);
int  sceNpTrophySetupDialogInit(McsmTrophySetupParam *param);
SceCommonDialogStatus sceNpTrophySetupDialogGetStatus(void);
int  sceNpTrophySetupDialogTerm(void);

/* ---- state -------------------------------------------------------------------- */

/* The NP communication ID -- NOT the title id. It comes from MCSM_NP_COMM_ID, the
 * single CMake variable that also names the sce_sys/trophy/<id>_00/ folder the pack is
 * packaged into, so the loader can no longer ask for an id the package does not
 * contain. That pairing used to be maintained by hand and drifted: packaged as
 * MCSM00002_00, requested as MCSM00001, declared as MCSM00001_00 inside the pack --
 * which silently disabled trophies on every fresh install.
 *
 * The third place, <npcommid> inside TROPHY.TRP, is a data file (tools/trophies.def)
 * and still has to be kept in step by hand when the pack is rebuilt;
 * `tools/trp_tool.py setcommid` rewrites it in an existing pack.
 *
 * Overridable at runtime from ux0:data/mcsm/settings/trophy_commid.txt so a
 * differently-built pack can be used without a rebuild. */
/* Set by CMake from whether extras/trophy/TROPHY.TRP was packaged. Defaults to 1 so
 * an out-of-tree build that never defines it keeps the old behaviour. */
#ifndef MCSM_HAVE_TROPHY_PACK
#define MCSM_HAVE_TROPHY_PACK 1
#endif
#if !MCSM_HAVE_TROPHY_PACK   /* built from the public source: most of this file has no caller */
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#endif

#ifndef MCSM_NP_COMM_ID
#error "MCSM_NP_COMM_ID must be defined by the build (see CMakeLists.txt)"
#endif
#if MCSM_HAVE_TROPHY_PACK
static char g_comm_id[16] = MCSM_NP_COMM_ID;

/* A DUMMY signature. Real titles carry a Sony-issued 160-byte NP communication
 * signature; homebrew cannot produce one, which is precisely the check NoTrpDrm
 * disables. The leading bytes are the standard header the system expects to parse
 * before the (now unverified) remainder. */
static char g_comm_sig[160] = { (char)0xb9, (char)0xdd, (char)0xe1, (char)0x3b, 0x01, 0x00 };

/* The sceNpTrophy context handle. Guarded with the two above because every use of
 * it -- create, unlock-state probe, setup dialog, worker unlock -- lives in the
 * pack-present path; a no-trophy build never opens a context at all. */
static int g_ctx = 0;
#endif /* MCSM_HAVE_TROPHY_PACK */

/* First-boot trophy setup, driven from gl_swap instead of blocking the boot.
 * g_setup_pending is read every present, so it is written last on completion.
 * Guarded: a no-trophy build never opens a dialog, so these would be unused. */
#if MCSM_HAVE_TROPHY_PACK
static atomic_int g_setup_pending = ATOMIC_VAR_INIT(0);
static char g_setup_marker[128];
static void remember_marker_path(const char *m) {
    size_t n = 0;
    while (n + 1 < sizeof(g_setup_marker) && m[n]) { g_setup_marker[n] = m[n]; n++; }
    g_setup_marker[n] = 0;
}
#endif

static int g_available = 0;

/* ★★ EARNED-ACHIEVEMENT LEDGER — WHY THE PLATINUM COULD NEVER ARRIVE.
 *
 * The engine fires AchievementManager_Unlock once, at the story beat that earns
 * it, and never again. If sceNpTrophy refuses that unlock -- the set is not
 * registered yet, NoTrpDrm is missing on that boot, the system dropped the
 * context after a suspend -- the achievement is gone for good: the beat does
 * not replay, so nothing re-sends it. Finish the game across a few sessions
 * with one bad boot among them and the system is permanently short a trophy,
 * which means the PLATINUM, which Sony awards only when every other trophy is
 * held, can never fire. That is not a theory: the device log of 2026-08-06
 * shows a whole session where every unlock returned 0x80551612.
 *
 * So keep our own record of what the GAME has awarded, independent of whether
 * the system accepted it, and re-push anything the system is missing -- at
 * boot, and again the moment a registration succeeds. The ledger is a superset
 * of the system's state by construction, because the system's own bitmap is
 * folded into it on load.
 *
 * Trophy 0 is the platinum and is never pushed: the system awards it itself. */
#define TROPHY_LEDGER_MAGIC 0x4c525447u   /* 'GTRL' */
#define TROPHY_LEDGER_VERSION 1u
typedef struct { uint32_t magic, version, bits[4], crc; } TrophyLedger;
static McsmTrophyUnlockState g_earned;
static char g_ledger_path[128];

static void ledger_load(void) {
    if (!g_ledger_path[0]) return;
    FILE *f = fopen(g_ledger_path, "rb");
    if (!f) return;
    TrophyLedger r;
    const int ok = fread(&r, 1, sizeof(r), f) == sizeof(r) && fgetc(f) == EOF && !ferror(f);
    fclose(f);
    if (!ok || r.magic != TROPHY_LEDGER_MAGIC || r.version != TROPHY_LEDGER_VERSION) return;
    if (r.crc != (uint32_t)mz_crc32(0, (const unsigned char *)&r, offsetof(TrophyLedger, crc)))
        return;
    for (unsigned i = 0; i < 4; ++i)
        __atomic_fetch_or(&g_earned.bits[i], r.bits[i], __ATOMIC_RELEASE);
}

/* Written through on every new id. At most 32 writes across a whole
 * playthrough, and losing one would cost a trophy, so this does not batch.
 *
 * ☠ THIS USED TO fopen(path, "wb"), WHICH TRUNCATES FIRST. The whole point of
 * the ledger is to survive a session that ended badly -- and an app killed or a
 * console powered off in the window between that truncate and the 32-byte write
 * would find an EMPTY ledger next boot. That is not a partial loss: it is every
 * achievement the game has ever awarded, erased by the very mechanism meant to
 * protect them, and the platinum becomes unreachable again. Every other durable
 * write in this tree goes through file_save_atomic (temp file, then rename) for
 * exactly this reason, and this one was the exception.
 *
 * The readback matches the preference and binding records: a save that cannot
 * be read back is reported as a failure rather than assumed good, because the
 * in-memory bit will happily claim the trophy is recorded either way.
 *
 * Only the worker thread reaches this after init (ledger_mark), and the one
 * init-time call runs before that thread is created, so no lock is needed. */
static int ledger_unsaved; /* the last write failed; the worker tries again */
static void ledger_save(void) {
    if (!g_ledger_path[0]) return;
    ledger_unsaved = 1;
    TrophyLedger r = { TROPHY_LEDGER_MAGIC, TROPHY_LEDGER_VERSION, { 0, 0, 0, 0 }, 0 };
    for (unsigned i = 0; i < 4; ++i)
        r.bits[i] = __atomic_load_n(&g_earned.bits[i], __ATOMIC_ACQUIRE);
    r.crc = (uint32_t)mz_crc32(0, (const unsigned char *)&r, offsetof(TrophyLedger, crc));
    if (!file_mkpath(g_ledger_path, 0777) ||
        !file_save_atomic(g_ledger_path, (const uint8_t *)&r, sizeof(r))) {
        l_warn("TROPHY: could not record the earned-achievement ledger; the "
               "previous one is still intact");
        return;
    }
    TrophyLedger back;
    FILE *f = fopen(g_ledger_path, "rb");
    const int ok = f && fread(&back, 1, sizeof(back), f) == sizeof(back) &&
                   fgetc(f) == EOF && !ferror(f) && !memcmp(&back, &r, sizeof(r));
    if (f) fclose(f);
    if (!ok)
        l_warn("TROPHY: the earned-achievement ledger did not read back; an "
               "achievement earned this session may need re-earning");
    else
        ledger_unsaved = 0;
}

/* Defined below, next to the unlock entry point it drives. */
static void trophy_reconcile(const char *why);

/* Returns 1 when this id was not already in the ledger. */
static int ledger_mark(uint32_t id) {
    if (id >= 128u) return 0;
    const uint32_t mask = 1u << (id & 31u);
    if (__atomic_fetch_or(&g_earned.bits[id >> 5], mask, __ATOMIC_ACQ_REL) & mask) {
        if (ledger_unsaved) ledger_save();
        return 0;
    }
    ledger_save();
    return 1;
}
static McsmTrophyUnlockState g_unlocked;

/* Worker plumbing. There are only 128 legal trophy IDs, so a 128-entry ring can hold
 * every distinct outstanding request. g_queued_bits covers both queued and in-flight
 * IDs: repeated story callbacks are collapsed without claiming the trophy is already
 * earned. The bit moves to g_unlocked only after sceNpTrophyUnlockTrophy succeeds.
 *
 * The engine calls this from its script thread. It must never wait behind Sony's
 * blocking trophy API -- or even behind the worker's queue mutex. The normal path
 * uses a try-lock and the rare contended path records the ID in g_deferred_bits. The
 * worker folds those bits into the same bounded ring under its own lock. Thus mutex
 * contention cannot stall the game and cannot drop the achievement. */
#define TROPHY_QUEUE_CAP 128u
/* Upper bound on how long the worker defers unlocks for the first-boot setup
 * dialog. Long enough that a user reading the dialog is never cut short, short
 * enough that a dialog which never completes cannot silently disable trophies. */
#define TROPHY_SETUP_WAIT_MAX_MS (60u * 1000u)

/* ★ 2026-08-06 — THE ERROR THAT PROVES THE SET IS NOT REGISTERED.
 *
 * Device log (r147, 17-minute session):
 *     TROPHY: unlock-state probe says not present (rc=0x80551612 count=0)
 *     TROPHY: set already installed (ur0:.../MCSM00001_00 exists) — skipping setup
 *     TROPHY: unlock id=6 FAILED rc=0x80551612
 *
 * The comment above the directory check argues the probe is untrustworthy because
 * it returns this same code on a system where the set IS fully registered, so the
 * presence of `conf/<COMMID>_00` was made a second way to answer "already there".
 * On this device that reasoning inverts the truth: the folder exists, setup is
 * skipped, and then the ACTUAL UNLOCK fails with the very same code. A stale conf
 * folder with no matching registration in the system store is exactly the state
 * [[mcsm-trophy-reset-method]] describes after a failed trophy reset.
 *
 * A failed probe is ambiguous and a present folder is ambiguous, but a failed
 * UNLOCK is not: if the system refuses to record a trophy, the set is not usable,
 * whatever the filesystem says. So treat that specific failure as the trigger to
 * run setup once and retry, instead of failing silently for the whole session --
 * which is the "achievements do not pop at all" report. */
#define TROPHY_ERR_NOT_REGISTERED 0x80551612u
/* ★ 2026-08-11 — CHARGED ON A FAILED REGISTRATION, NOT ON AN ATTEMPT.
 *
 * This was 1, and the counter was incremented the moment the dialog was REQUESTED.
 * So a dialog that opened and did not register the set -- cancelled, or the stale
 * conf-folder state described above -- spent the entire budget, and since the reset
 * at the success branch is unreachable when nothing can unlock, every remaining
 * achievement of that session was dropped with only a per-id warn. A whole
 * playthrough's trophies, lost quietly.
 *
 * Now the budget is charged in mcsm_trophies_setup_poll(), and only when a dialog
 * finished WITHOUT the system then reporting a usable set. A few attempts are
 * allowed, and when they run out the loader says so once, loudly, instead of
 * leaving the reader to infer it from repeated unlock failures. */
#define TROPHY_SETUP_RECOVERY_MAX 3u
static SceUID g_req_sema = -1;
static SceUID g_queue_mutex = -1;
static uint8_t g_queue[TROPHY_QUEUE_CAP];
static unsigned g_queue_head = 0;
static unsigned g_queue_tail = 0;
static unsigned g_queue_count = 0;
static atomic_uint_least32_t g_queued_bits[4];
static atomic_uint_least32_t g_deferred_bits[4];

/* Set by the worker when an unlock proves the set is not registered; consumed on
 * the GL thread by mcsm_trophies_setup_poll(), which is where a common dialog can
 * safely be opened and pumped. */
static atomic_int g_setup_request = ATOMIC_VAR_INIT(0);
static unsigned g_setup_recoveries = 0;

/* game.txt `trophy_setup_ingame`, LATCHED AT INIT rather than read from the poll.
 * mcsm_trophies_setup_poll runs from gl_swap on the render thread, and mcsm_game() is a
 * lazy loader with a plain flag and no lock — calling it from there would put a
 * first-touch stdio parse on the presenter (which has crashed boot before) and could
 * race another thread's parse. mcsm_trophies_init runs on the same thread but during
 * gl_init, where file I/O is already established as safe. */
/* ★ INITIALISED TO THE DOCUMENTED DEFAULT (on), not to 0.
 * mcsm_trophies_init() latches the real game.txt answer over this, but it does so
 * partway down, AFTER several early returns (sysmodule load failure, CreateContext
 * failure, the compiled-out no-pack path). A 0 here meant any of those silently
 * inverted the shipped default, so the poll would refuse to open the registration
 * dialog even though nothing had asked it to. Defaulting to the documented value makes
 * the failure modes agree with the documentation. */
static int g_setup_ingame_allowed = 1;
static char g_setup_marker_path[128];

/* The name -> id map lives in game.txt now; see mcsm_game_trophy_id_for(). */

/* ---- worker ------------------------------------------------------------------- */

#if MCSM_HAVE_TROPHY_PACK
/* ★ 2026-08-11 — ONE PLACE THAT ASKS THE SYSTEM, AND IT NEVER LIES BY OMISSION.
 *
 * Two call sites used to pass their live bitmap straight into
 * sceNpTrophyGetTrophyUnlockState and then use the result whatever the call
 * returned. Both were wrong in the same way, in opposite directions:
 *
 *   - init passed &g_unlocked directly, so anything the call wrote before failing
 *     stayed in the bitmap. A bit set there makes mcsm_trophies_unlock() skip that
 *     achievement for the whole session, silently.
 *   - the post-registration refresh ignored the return entirely and published its
 *     zero-initialised buffer, wiping every trophy unlocked earlier in the session
 *     and then logging "registered — 0 trophies now known", which contradicts the
 *     "set registered" line printed immediately above it.
 *
 * This queries into a LOCAL and reports success only when the system both answered
 * and knows about at least one trophy. On failure the caller's bitmap is untouched,
 * so the worst case is a redundant unlock attempt rather than a lost achievement.
 *
 * It is also the honest answer to "is the set registered?", which is why the
 * caller-visible contract is a plain yes/no. */
static int trophy_query_unlock_state(McsmTrophyUnlockState *out, uint32_t *count_out) {
    McsmTrophyUnlockState local;
    sceClibMemset(&local, 0, sizeof(local));
    uint32_t cnt = 0;
    int urc = -1;
    int h = 0;

    if (sceNpTrophyCreateHandle(&h) >= 0) {
        urc = sceNpTrophyGetTrophyUnlockState(g_ctx, h, &local, &cnt);
        sceNpTrophyDestroyHandle(h);
    }
    if (count_out) {
        *count_out = cnt;
    }
    if (urc < 0 || cnt == 0u) {
        return 0;   /* caller's bitmap deliberately left as it was */
    }
    if (out) {
        for (unsigned i = 0; i < 4u; i++) {
            __atomic_store_n(&out->bits[i], local.bits[i], __ATOMIC_RELEASE);
        }
    }
    return 1;
}

/* A stale ur0:.../trophy/conf/<COMMID>_00 folder is indistinguishable from a real
 * registration, and on the affected console it is the reason boot-time setup is
 * skipped and nothing ever unlocks (see TROPHY_ERR_NOT_REGISTERED above). This file
 * is how the previous session's evidence outlives the folder: the moment an unlock
 * is refused for want of a registration, the next boot stops believing the folder
 * and registers. A verified registration deletes it again, so a genuinely healthy
 * install never sees the dialog twice. */
static void trophy_needs_setup_path(char *out, size_t out_sz) {
    sceClibSnprintf(out, out_sz, DATA_PATH "trophy_needs_setup_%s.txt", g_comm_id);
}

static void trophy_mark_needs_setup(void) {
    char p[160];
    trophy_needs_setup_path(p, sizeof(p));
    FILE *f = fopen(p, "wb");
    if (f) {
        fputs("an unlock was refused for want of a registration; "
              "ignore the conf folder and register on the next boot\n", f);
        fclose(f);
    }
}

static void trophy_clear_needs_setup(void) {
    char p[160];
    trophy_needs_setup_path(p, sizeof(p));
    remove(p);
}

static int trophy_setup_was_requested_earlier(void) {
    char p[160];
    trophy_needs_setup_path(p, sizeof(p));
    return file_exists(p);
}

static void trophy_queue_refill_locked(void) {
    for (unsigned word = 0; word < 4u; word++) {
        uint32_t bits = (uint32_t)atomic_exchange_explicit(
            &g_deferred_bits[word], 0u, memory_order_acquire);
        while (bits != 0u) {
            const unsigned bit = (unsigned)__builtin_ctz(bits);
            bits &= bits - 1u;

            /* This cannot fill: queued + deferred + the one in flight contains at
             * most one entry for each of the 128 valid IDs. Keep the guard anyway so
             * a future range change fails recoverably instead of corrupting memory. */
            if (g_queue_count >= TROPHY_QUEUE_CAP) {
                atomic_fetch_or_explicit(&g_deferred_bits[word],
                                         bits | (1u << bit),
                                         memory_order_release);
                l_warn("TROPHY: internal queue full while refilling (id=%u)",
                       word * 32u + bit);
                return;
            }
            g_queue[g_queue_tail] = (uint8_t)(word * 32u + bit);
            g_queue_tail = (g_queue_tail + 1u) % TROPHY_QUEUE_CAP;
            g_queue_count++;
        }
    }
}

/* Waits for a request. A ledger that could not be written is tried again after 5
 * seconds, then after 10, up to about 5 minutes: a full card must not be written
 * to all the time. */
static int next_request(void) {
    for (unsigned tries = 0;; ++tries) {
        SceUInt patience = 5000000u << (tries < 6u ? tries : 6u);
        const int got = sceKernelWaitSema(g_req_sema, 1, ledger_unsaved ? &patience : NULL);
        if (got != (int)SCE_KERNEL_ERROR_WAIT_TIMEOUT) return got;
        ledger_save();
    }
}

static int trophy_worker(SceSize args, void *argp) {
    (void)args; (void)argp;
    for (;;) {
        if (next_request() < 0) break;

        /* A newly-installed set is not usable until its common dialog completes,
         * so hold early story callbacks until it does.
         *
         * ★ BOUNDED. This wait used to be unconditional (`while (pending) sleep`).
         * g_setup_pending is only ever cleared by mcsm_trophies_setup_poll(), which
         * runs from gl_swap and only clears once the dialog reports a non-RUNNING
         * status. If the dialog never reaches that state -- it opened but was never
         * completed, or presents stopped -- the flag stays set and this loop parks
         * the worker for the rest of the session, so NOTHING ever unlocks. That is
         * the "achievements do not pop at all" report. Give the dialog a generous
         * window, then proceed: an unlock attempted too early merely fails, gets
         * its queued bit cleared, and is retried by the next story callback. */
        {
            unsigned waited_ms = 0;
            while (atomic_load_explicit(&g_setup_pending, memory_order_acquire)) {
                if (waited_ms >= TROPHY_SETUP_WAIT_MAX_MS) {
                    l_warn("TROPHY: setup dialog still pending after %ums; "
                           "proceeding with queued unlocks", waited_ms);
                    break;
                }
                sceKernelDelayThread(50u * 1000u);
                waited_ms += 50u;
            }
        }

        int id = -1;
        const int lock_rc = sceKernelLockMutex(g_queue_mutex, 1, NULL);
        if (lock_rc < 0) {
            /* The semaphore token still represents a live request. Put the token
             * back after a short worker-only delay rather than stranding that ID. */
            l_warn("TROPHY: queue lock failed rc=0x%08X; retrying request",
                   (unsigned)lock_rc);
            sceKernelDelayThread(10u * 1000u);
            sceKernelSignalSema(g_req_sema, 1);
            continue;
        }
        trophy_queue_refill_locked();
        if (g_queue_count != 0u) {
            id = (int)g_queue[g_queue_head];
            g_queue_head = (g_queue_head + 1u) % TROPHY_QUEUE_CAP;
            g_queue_count--;
        }
        sceKernelUnlockMutex(g_queue_mutex, 1);
        if (id < 0) {
            /* A wake with no item is harmless (for example, recovery after a rare
             * signal overflow); never manufacture a trophy ID from it. */
            l_warn("TROPHY: request wake had no queue item");
            continue;
        }

        /* Record the award BEFORE attempting it. The whole point is to survive
         * the unlock failing: if this only ran on success, the ids that most
         * need re-pushing would be exactly the ones never written down. */
        if (ledger_mark((uint32_t)id))
            l_info("TROPHY: id=%d recorded in the earned ledger", id);

        int handle = 0;
        int platinum = -1;
        if (sceNpTrophyCreateHandle(&handle) >= 0) {
            const int rc = sceNpTrophyUnlockTrophy(g_ctx, handle, id, &platinum);
            if (rc < 0) {
                l_warn("TROPHY: unlock id=%d FAILED rc=0x%08X", id, (unsigned)rc);
                /* ★ UNCONDITIONAL, AND IT HAS TO BE.
                 *
                 * I briefly made this opt-in after achievements were reported broken.
                 * That was wrong and the logs say so plainly: on this device the set
                 * is NOT registered, every sceNpTrophyUnlockTrophy returns
                 * 0x80551612, and without this recovery NOTHING unlocks at all. With
                 * it, the log shows the set registering (51 trophies) and the trophy
                 * unlocking. Turning it off does not restore old behaviour -- it
                 * removes the only thing making any trophy work. */
                if ((unsigned)rc == TROPHY_ERR_NOT_REGISTERED &&
                    g_setup_recoveries < TROPHY_SETUP_RECOVERY_MAX) {
                    /* The set is not actually registered, whatever the conf folder
                     * said at init. Ask the GL thread to run setup, and put this id
                     * back so it is retried once the dialog completes -- otherwise
                     * the story beat that earned it never fires again this session.
                     *
                     * ☠ The budget is NOT charged here. It used to be, which meant a
                     * dialog that opened and failed to register spent the only
                     * attempt; it is now charged by mcsm_trophies_setup_poll() when a
                     * completed dialog leaves the set still unusable. Persist the
                     * evidence too, so a stale conf folder cannot make the next boot
                     * skip setup all over again. */
                    trophy_mark_needs_setup();
                    atomic_fetch_or_explicit(&g_deferred_bits[id >> 5],
                                             1u << (id & 31), memory_order_release);
                    atomic_store_explicit(&g_setup_request, 1, memory_order_release);
                    l_warn("TROPHY: set is not registered — requesting setup dialog, "
                           "id=%d requeued for retry", id);
                    sceNpTrophyDestroyHandle(handle);
                    /* Wait for the GL thread to actually pick the request up before
                     * re-arming, or the retry would be dequeued and fail again while
                     * g_setup_pending is still 0 and the one recovery is spent. */
                    for (unsigned waited = 0;
                         atomic_load_explicit(&g_setup_request, memory_order_acquire) &&
                         waited < 5000u;
                         waited += 50u) {
                        sceKernelDelayThread(50u * 1000u);
                    }
                    sceKernelSignalSema(g_req_sema, 1);
                    continue;   /* keep the queued bit: the retry is already pending */
                }
                if ((unsigned)rc == TROPHY_ERR_NOT_REGISTERED) {
                    /* ★ SAY IT ONCE, PLAINLY. Past this point every achievement of
                     * the session is dropped, and the only trace used to be one
                     * `unlock id=N FAILED` warn per beat -- a reader had to notice
                     * that they never stopped. State the conclusion instead. */
                    static int s_gave_up = 0;
                    if (!s_gave_up) {
                        s_gave_up = 1;
                        l_warn("TROPHY: ☠ GIVING UP for this session. %u registration "
                               "attempt(s) ran and the system still refuses to record a "
                               "trophy, so NO achievement will unlock until the game is "
                               "restarted. Most likely: NoTrpDrm is not installed, or "
                               "the trophy set for %s is present in "
                               "ur0:user/00/trophy/conf but broken in the system store. "
                               "The next boot will run setup again rather than trusting "
                               "that folder.",
                               g_setup_recoveries, g_comm_id);
                    }
                }
            }
            else {
                /* ★ A SUCCESSFUL UNLOCK PROVES THE SET IS USABLE, so give the
                 * recovery budget back. Without this the cap is one-per-session
                 * outright: register once, and if the store is later rejected again
                 * -- a suspend/resume, an account switch, the system dropping the
                 * context -- every remaining achievement of that session is lost
                 * silently, which is exactly the "most of them never unlock"
                 * complaint. Resetting only on SUCCESS cannot loop: repeated
                 * registration failures never reach here, so the cap still bites
                 * when the set is genuinely broken. */
                g_setup_recoveries = 0;
                __atomic_fetch_or(&g_unlocked.bits[id >> 5],
                                  1u << (id & 31), __ATOMIC_RELEASE);
                if (platinum >= 0 && platinum < 128)
                    __atomic_fetch_or(&g_unlocked.bits[platinum >> 5],
                                      1u << (platinum & 31), __ATOMIC_RELEASE);
                l_info("TROPHY: unlocked id=%d%s", id,
                       platinum >= 0 ? " (platinum condition met)" : "");
            }
            sceNpTrophyDestroyHandle(handle);
        } else {
            l_warn("TROPHY: could not create handle for id=%d", id);
        }

        /* Success is now recorded in g_unlocked. On failure, clearing only the
         * queued marker intentionally permits the next engine callback to retry. */
        atomic_fetch_and_explicit(&g_queued_bits[id >> 5],
                                  ~(1u << (id & 31)), memory_order_release);
    }
    return 0;
}
#endif /* MCSM_HAVE_TROPHY_PACK -- the worker is only ever started by the
        * pack-present init path, so it would be an unused-function warning
        * in a no-trophy build. */

/* ---- name -> id map ----------------------------------------------------------- */

/* The achievement-name -> trophy-id map moved into game.txt (repeated
 * `trophy_map = <name>:<id>` lines) so the loader ships exactly two settings
 * files. config.c owns the parsing; mcsm_game_trophy_id_for() is the lookup. */

/* ---- public ------------------------------------------------------------------- */

int mcsm_trophies_available(void) { return g_available; }

/* Called from gl_swap every present. Returns 1 while the first-boot setup dialog is
 * up, so the presenter knows to composite it (has_commondialog) -- the same contract
 * the IME uses. Finishes the registration the moment the system reports it done:
 * writes the once-only marker and re-reads the unlock bitmap so trophies earned in
 * past sessions do not all re-notify. */
/* Side-effect free: the presenter asks this once per frame purely to decide the
 * has_commondialog flag. Kept separate from the poll so asking cannot advance state. */
int mcsm_trophies_setup_active(void) {
#if !MCSM_HAVE_TROPHY_PACK
    return 0;
#else
    return atomic_load_explicit(&g_setup_pending, memory_order_acquire);
#endif
}

#if MCSM_HAVE_TROPHY_PACK
/* Open the registration dialog. Must run on the GL thread: a common dialog only
 * advances while frames are presented, and gl_swap is what pumps it. */
static int trophy_open_setup_dialog(const char *why) {
    McsmTrophySetupParam setup;
    sceClibMemset(&setup, 0, sizeof(setup));
    _sceCommonDialogSetMagicNumber(&setup.commonParam);
    setup.sdkVersion = PSP2_SDK_VERSION;
    setup.options = 0;
    setup.context = g_ctx;
    const int drc = sceNpTrophySetupDialogInit(&setup);
    if (drc >= 0) {
        if (g_setup_marker_path[0]) remember_marker_path(g_setup_marker_path);
        atomic_store_explicit(&g_setup_pending, 1, memory_order_release);
        l_info("TROPHY: setup dialog opened (%s), running alongside the game", why);
        return 1;
    }
    l_warn("TROPHY: setup dialog would not open (rc=0x%08X, %s) — trophies stay "
           "unavailable this session; next boot retries", (unsigned)drc, why);
    return 0;
}
#endif /* MCSM_HAVE_TROPHY_PACK */

int mcsm_trophies_setup_poll(void) {
#if !MCSM_HAVE_TROPHY_PACK
    return 0;
#else
    /* Recovery path: the worker proved the set is unregistered by having an unlock
     * rejected. Open the dialog here, where it can actually be pumped.
     *
     * ★★ 2026-08-16 — IT OPENS OVER GAMEPLAY, LIKE A REAL VITA TELLTALE TITLE.
     *
     * ☠ FIRST, THE DISTINCTION THAT MATTERS, because it is easy to conflate two very
     * different pieces of system UI:
     *   - The trophy NOTIFICATION -- the banner that slides in when an achievement is
     *     earned -- is raised by sceNpTrophyUnlockTrophy itself. It is not a dialog, it
     *     does not block, and NOTHING in this file gates it. It has always appeared
     *     over gameplay and still does.
     *   - This is the one-time REGISTRATION dialog (sceNpTrophySetupDialogInit), a
     *     full-screen modal. It normally runs once at boot, from mcsm_trophies_init.
     *     It only reaches gameplay when the set turns out to be unregistered at the
     *     exact moment an achievement fires.
     *
     * Default is to open it, because that is how the shipped Vita Telltale games
     * behave: the system trophy UI composites over the running game, and an
     * achievement earned during play is registered and shown during play. gl_swap
     * already passes has_commondialog=GL_TRUE while mcsm_trophies_setup_active() is
     * set, so the dialog genuinely composites rather than being invisible.
     *
     * `trophy_setup_ingame = off` in game.txt defers it instead: the request is written
     * to the card, this session's achievements are lost, and the next boot registers
     * the set over the loading screen. That trades a session for never showing a modal
     * mid-scene, which is the right call for anyone who reads an unexpected
     * full-screen dialog as a hang. */
    if (atomic_exchange_explicit(&g_setup_request, 0, memory_order_acq_rel)) {
        if (!g_setup_ingame_allowed) {
            /* ☠ SPEND THE RECOVERY BUDGET HERE, OR THIS LIVELOCKS.
             *
             * The worker only asks for setup while `g_setup_recoveries <
             * TROPHY_SETUP_RECOVERY_MAX`, and that counter is normally charged in the
             * else-branch below, after a dialog has actually run to completion. This
             * path opens no dialog, so without the line beneath, the counter would stay
             * at 0 forever and the worker would spin: unlock fails NOT_REGISTERED ->
             * request setup -> wait up to 5s for the request to clear -> we clear it and
             * refuse -> worker re-signals its own semaphore and re-queues the same id ->
             * unlock fails again, for the rest of the session. A permanently busy worker
             * issuing a failing sceNpTrophyUnlockTrophy every few seconds, and the
             * "GIVING UP for this session" message that is supposed to end it would be
             * unreachable.
             *
             * Refusing IS the decision, so it costs the whole budget rather than one
             * attempt: there is nothing further to try this launch. A later successful
             * unlock still resets it to 0 (see the worker), so a set that becomes usable
             * mid-session recovers normally. */
            g_setup_recoveries = TROPHY_SETUP_RECOVERY_MAX;
            static int s_said = 0;
            if (!s_said) {
                s_said = 1;
                l_warn("TROPHY: the system says the set is not registered, but the "
                       "game is already running — NOT opening the registration dialog "
                       "over gameplay (that reads as a freeze). The request has been "
                       "written to the card; the NEXT launch registers the set at boot "
                       "and achievements work from then on. No further unlock will be "
                       "attempted this session. Set \"trophy_setup_ingame = on\" in "
                       "game.txt to open the dialog over gameplay instead.");
            }
        } else if (!atomic_load_explicit(&g_setup_pending, memory_order_acquire) &&
            trophy_open_setup_dialog("unlock reported set not registered")) {
            /* Report "dialog up" for THIS frame instead of falling through to
             * GetStatus below. A dialog queried in the same call that created it
             * need not have reached RUNNING yet, and a non-RUNNING answer here
             * would Term it immediately and record a registration that never
             * happened. The next present polls it normally. */
            return 1;
        }
    }

    if (!atomic_load_explicit(&g_setup_pending, memory_order_acquire)) return 0;
    const SceCommonDialogStatus st = sceNpTrophySetupDialogGetStatus();
    if (st == SCE_COMMON_DIALOG_STATUS_RUNNING) return 1;

    sceNpTrophySetupDialogTerm();

    /* ★ 2026-08-11 — "THE DIALOG CLOSED" IS NOT "THE SET IS REGISTERED".
     *
     * Every non-RUNNING status arrives here, including a dialog the player cancelled
     * and one that errored. The old code wrote the completion marker and logged
     * "set registered" for all of them, then published a bitmap from a query whose
     * return value it discarded. On a console where that query fails -- documented
     * above, device-verified -- that meant: claim success, wipe the record of every
     * trophy unlocked so far this session, print "0 trophies now known" one line
     * after "set registered", and release the worker to keep failing.
     *
     * Ask the system whether the set is actually usable now, and let the answer
     * decide everything that follows. */
    uint32_t cnt = 0;
    const int usable = trophy_query_unlock_state(&g_unlocked, &cnt);

    if (usable) {
        g_setup_recoveries = 0;      /* a working set re-arms the recovery budget */
        trophy_clear_needs_setup();  /* the conf folder can be believed again */

        FILE *mf = g_setup_marker[0] ? fopen(g_setup_marker, "wb") : NULL;
        if (mf) {
            fputs("trophy setup dialog completed for this comm id\n", mf);
            fclose(mf);
        }
        l_info("TROPHY: setup finished and the system now reports a usable set — "
               "%u trophies known%s", cnt,
               mf ? "" : " (the record file could not be written, which is cosmetic)");
        /* The set is usable for the first time; everything earned while it was
         * not is still only in our ledger. */
        trophy_reconcile("registration completed");
    } else {
        /* Charge the budget HERE: a dialog ran to completion and the set is still not
         * usable. That is the only evidence that justifies spending an attempt. */
        if (g_setup_recoveries < TROPHY_SETUP_RECOVERY_MAX) {
            g_setup_recoveries++;
        }
        trophy_mark_needs_setup();
        l_warn("TROPHY: setup dialog closed but the system still does NOT report a "
               "usable set (count=%u). Not recording a registration, and NOT touching "
               "the unlock bitmap — publishing an empty one here is what used to "
               "discard trophies already earned this session. Attempt %u of %u.",
               cnt, g_setup_recoveries, (unsigned)TROPHY_SETUP_RECOVERY_MAX);
    }

    /* Release the worker only after the bitmap refresh above is complete. */
    atomic_store_explicit(&g_setup_pending, 0, memory_order_release);
    return 0;
#endif
}


int mcsm_trophies_init(void) {
#if !MCSM_HAVE_TROPHY_PACK
    /* ☠ NO PACK WAS SHIPPED -- DO NOTHING AT ALL. Not "try and fail gracefully":
     * sceNpTrophyCreateContext SUCCEEDS with no pack behind it, so the unlock-state
     * probe below reports 0 trophies, the code concludes the set is unregistered and
     * runs the SYSTEM SETUP DIALOG, which cannot complete without a pack. It then
     * burns the entire 3600-frame guard and leaves an NP error dialog on screen --
     * on every single boot. Observed on device 2026-07-31 with the pack removed from
     * an installed app:
     *     TROPHY: set not registered yet (rc=0x80551612 count=0) -- running setup once
     *     TROPHY: setup dialog did not finish in 3600 frames -- continuing anyway
     * Bailing here is what actually makes a no-trophy build quiet. */
    l_info("TROPHY: no trophy pack in this build — trophy support compiled out "
           "(no context, no setup dialog).");
    g_available = 0;
    return 0;
#else
    /* An override lets a pack built with a different comm id be used as-is.
     *
     * ☠ IT MUST ANNOUNCE ITSELF. This applied silently, and a stale
     * ux0:data/mcsm/settings/trophy_commid.txt holding "MCSM00002" survived on the
     * test console long after the build moved to MCSM00001 -- so every launch
     * shipped a pack at sce_sys/trophy/MCSM00001_00/ and then asked the system for
     * MCSM00002, which cannot ever match. That is the same packaged-vs-requested
     * drift CMakeLists.txt was written to prevent, reintroduced at RUNTIME by a
     * leftover file, and it was invisible precisely because nothing logged it.
     * A one-time override is a debugging tool; a permanent undetectable one is a
     * trap. If this line appears in a log and you did not put the file there,
     * DELETE THE FILE -- the compiled-in id is the correct one. */
    { const char *ov = mcsm_game()->trophy_commid;
      if (ov[0] && strcmp(ov, g_comm_id) != 0) {
          l_warn("TROPHY: ☠ comm id OVERRIDDEN by game.txt trophy_commid: "
                 "compiled-in '%s' -> '%s'. The packaged pack is "
                 "sce_sys/trophy/%s_00/TROPHY.TRP, so unless that matches the "
                 "override there will be NO trophies. Remove the line to use "
                 "the build's own id.", g_comm_id, ov, g_comm_id);
          strncpy(g_comm_id, ov, sizeof(g_comm_id) - 1);
          g_comm_id[sizeof(g_comm_id) - 1] = 0;
      } }

    if (sceSysmoduleLoadModule(SCE_SYSMODULE_NP_TROPHY) < 0) {
        l_warn("TROPHY: NP_TROPHY sysmodule failed to load — trophies disabled");
        return -1;
    }
    sceNpTrophyInit(NULL);

    const int rc = sceNpTrophyCreateContext(&g_ctx, g_comm_id, g_comm_sig, 0);
    if (rc < 0) {
        /* By far the most likely cause, and worth saying plainly rather than leaving
         * a bare error code: without NoTrpDrm the signature check rejects the dummy
         * signature above, and without the pack there is nothing to open. */
        l_warn("TROPHY: CreateContext(commId=%s) failed rc=0x%08X — trophies OFF. "
               "Expected causes: NoTrpDrm not installed, or no "
               "sce_sys/trophy/%s_00/TROPHY.TRP in the app folder.",
               g_comm_id, (unsigned)rc, g_comm_id);
        return rc;
    }

    /* ★ REGISTER ONCE, NOT EVERY LAUNCH (2026-07-31).
     *
     * sceNpTrophySetupDialogInit is the REGISTRATION step -- it is what writes the
     * set into the system's trophy store. This used to run unconditionally on every
     * boot, which is wrong twice over: it re-does an operation the system has
     * already recorded (and a trophy registration is exactly the state this port has
     * already seen get poisoned and become unrepairable in place), and, because a
     * common dialog only advances while frames are presented, it PRESENTS at least
     * one frame -- which threw away the boot picture and left a black screen for the
     * ~20 seconds of loading that follow.
     *
     * "Already registered?" is answered by asking for the unlock state rather than
     * by testing an error constant: if the set is registered the call succeeds and
     * reports how many trophies it knows about, and if it is not, it fails. That
     * needs no assumption about which of several plausible SCE_NP_TROPHY_ERROR_*
     * values this firmware returns -- an assumption there would silently either
     * re-register forever or never register at all. */
    sceClibMemset(&g_unlocked, 0, sizeof(g_unlocked));
    uint32_t trophy_count = 0;
    /* Queries into a local and only copies into g_unlocked on success. Passing
     * &g_unlocked straight in meant a FAILING call's partial writes were kept, and a
     * stray bit there makes mcsm_trophies_unlock() skip that achievement for the rest
     * of the session with nothing but a throttled "already held" line. */
    int registered = trophy_query_unlock_state(&g_unlocked, &trophy_count);
    if (!registered) {
        l_info("TROPHY: unlock-state probe says not present (count=%u)", trophy_count);
    }

    /* ★★ THE SYSTEM IS THE SOURCE OF TRUTH, CHECKED EVERY BOOT (2026-08-01).
     *
     * There WAS a marker file here that recorded "setup already completed once" and
     * suppressed the dialog on later boots. It was wrong: the marker lives in
     * ux0:data/mcsm/ and knows nothing about the trophy store, so after the trophies
     * were deleted from the system the marker still said "done" and registration never
     * happened again. Reported from device: deleted the trophies, second boot did not
     * re-initialise them.
     *
     * The marker only existed because setup used to BLOCK the boot for up to 3600
     * presents, which made re-running it every boot genuinely expensive. Setup is now
     * non-blocking (it is pumped from gl_swap), so the honest thing is also the cheap
     * thing: ask the system every boot, and register whenever it says the set is not
     * there. Present -> nothing happens. Absent for any reason, including the player
     * deleting it -> it comes back.
     *
     * The marker is still WRITTEN on completion, purely as a timestamped record for
     * the log. Nothing reads it to make a decision. */
    /* ★★★ THE PROBE IS NOT TRUSTWORTHY -- ASK THE FILESYSTEM (2026-08-01).
     *
     * sceNpTrophyGetTrophyUnlockState returns 0x80551612 on this system even when the
     * set is fully registered: device-verified with 51 rows in trophy_local.db and all
     * three trophy folders present. So it can NEVER answer "present", and registration
     * was being requested on every single boot. (Harmless -- the system just no-ops --
     * but it is the "trophies re-initialise every reboot" complaint, and it is why the
     * marker file got invented to paper over it.)
     *
     * Registration creates ur0:user/00/trophy/conf/<COMMID>_00 and deleting the
     * trophies removes it. That directory IS the state we are asking about, so testing
     * it directly is both more truthful than the API and correct in the case the marker
     * got wrong: delete the trophies and the folder is gone, so the next boot registers
     * again. Present -> skip. Absent -> register. Nothing cached, nothing to go stale.
     *
     * The API probe is still run first and still believed when it says YES -- it also
     * fills the unlock bitmap, which the folder check cannot. This only adds a second
     * way to say "already there". */
    /* ★ 2026-08-11 — THE FOLDER IS A HINT THAT A PREVIOUS SESSION CAN REVOKE.
     *
     * Making a present conf folder authoritative is what produced the device log
     * quoted at TROPHY_ERR_NOT_REGISTERED: folder exists -> setup skipped -> every
     * unlock refused with the same code the probe returned. A stale folder left by a
     * failed trophy reset is indistinguishable from a real registration, so the
     * folder alone cannot be trusted -- but ignoring it entirely reopens the
     * registration dialog on every single boot, which is the complaint it was added
     * to fix.
     *
     * Both are avoidable. The folder is believed UNLESS a previous session recorded
     * that an unlock was actually refused; that record is written the moment the
     * worker sees TROPHY_ERR_NOT_REGISTERED and deleted as soon as a registration is
     * verified. So a healthy install never sees the dialog twice, and a stale folder
     * costs at most one session instead of every session forever. */
    /* Latch the one game.txt answer the render-thread poll needs, here where parsing
     * game.txt is safe. See g_setup_ingame_allowed. */
    g_setup_ingame_allowed = mcsm_game()->trophy_setup_ingame;

    char trophy_dir[160];
    sceClibSnprintf(trophy_dir, sizeof(trophy_dir),
                    "ur0:user/00/trophy/conf/%s_00", g_comm_id);
    if (!registered && is_dir(trophy_dir)) {
        if (trophy_setup_was_requested_earlier()) {
            l_warn("TROPHY: %s exists but a previous session had an unlock REFUSED for "
                   "want of a registration — treating the folder as stale and running "
                   "setup rather than trusting it again", trophy_dir);
        } else {
            registered = 1;
            l_info("TROPHY: set already installed (%s exists) — skipping setup", trophy_dir);
        }
    }

    /* Published so the recovery path can open the dialog later with the same
     * marker path, without recomputing it off a stack buffer that is long gone. */
    sceClibSnprintf(g_setup_marker_path, sizeof(g_setup_marker_path),
                    DATA_PATH "trophy_registered_%s.txt", g_comm_id);

    /* The earned ledger lives beside those markers and is keyed the same way.
     * Fold in whatever the system already holds, so the ledger is a superset of
     * the store and a later reconcile never re-pushes something needlessly. */
    sceClibSnprintf(g_ledger_path, sizeof(g_ledger_path),
                    DATA_PATH "trophy_earned_%s.bin", g_comm_id);
    ledger_load();
    {
        uint32_t added = 0;
        for (unsigned i = 0; i < 4; ++i) {
            const uint32_t have = __atomic_load_n(&g_unlocked.bits[i], __ATOMIC_ACQUIRE);
            const uint32_t was = __atomic_fetch_or(&g_earned.bits[i], have, __ATOMIC_ACQ_REL);
            added |= have & ~was;
        }
        if (added) ledger_save();
    }

    if (!registered) {
        /* ★★ START THE DIALOG, DO NOT SIT ON IT (2026-08-01).
         *
         * This used to spin here until the dialog finished -- up to 3600 presents,
         * which at a 30fps cap is TWO MINUTES of a blocked GL thread, in the middle of
         * the ~30s asset load, on the one boot a new player ever has. A common dialog
         * only advances while frames are presented, and that was the excuse for pumping
         * it inline; but gl_swap already pumps a common dialog every frame for the IME,
         * so the correct place is there. Kick it off and return: the game keeps loading,
         * the dialog composites over it, and mcsm_trophies_setup_poll() finishes the job
         * when the system says it is done. No stall, and no arbitrary frame budget that
         * can expire mid-registration. */
        (void)trophy_open_setup_dialog("not registered at boot");
    }

    l_info("TROPHY: context ready (commId=%s, %u trophies in pack, %s)",
           g_comm_id, trophy_count,
           registered ? "already registered" : "registered this launch");

    g_queue_head = g_queue_tail = g_queue_count = 0u;
    for (unsigned i = 0; i < 4u; i++) {
        atomic_store_explicit(&g_queued_bits[i], 0u, memory_order_relaxed);
        atomic_store_explicit(&g_deferred_bits[i], 0u, memory_order_relaxed);
    }
    g_queue_mutex = sceKernelCreateMutex("mcsm_trp_queue", 0, 0, NULL);
    g_req_sema = sceKernelCreateSema("mcsm_trp_req", 0, 0,
                                     (int)TROPHY_QUEUE_CAP, NULL);
    if (g_queue_mutex < 0 || g_req_sema < 0) {
        l_warn("TROPHY: queue synchronisation creation failed — trophies disabled");
        if (g_req_sema >= 0) sceKernelDeleteSema(g_req_sema);
        if (g_queue_mutex >= 0) sceKernelDeleteMutex(g_queue_mutex);
        g_req_sema = g_queue_mutex = -1;
        return -1;
    }
    /* Low priority: this thread does one blocking call at a time and must never compete
     * with the sim or render threads. 64KB stack rather than the 16KB first written
     * here -- sceNpTrophyUnlockTrophy writes the trophy file and drives the system
     * notification, and its stack use is not documented, so this matches the size a
     * shipped Vita port uses instead of guessing low and risking an overflow inside
     * a Sony library. */
    SceUID thd = sceKernelCreateThread("mcsm_trophy", &trophy_worker, 0x10000100, 0x10000, 0, 0, NULL);
    if (thd < 0) {
        l_warn("TROPHY: worker thread creation failed — trophies disabled");
        sceKernelDeleteSema(g_req_sema);
        sceKernelDeleteMutex(g_queue_mutex);
        g_req_sema = g_queue_mutex = -1;
        return -1;
    }
    const int start_rc = sceKernelStartThread(thd, 0, NULL);
    if (start_rc < 0) {
        l_warn("TROPHY: worker thread start failed rc=0x%08X — trophies disabled",
               (unsigned)start_rc);
        sceKernelDeleteThread(thd);
        sceKernelDeleteSema(g_req_sema);
        sceKernelDeleteMutex(g_queue_mutex);
        g_req_sema = g_queue_mutex = -1;
        return start_rc;
    }

    g_available = 1;

    /* PIPELINE SELF-TEST. Telltale achievements are driven by story-progress Lua, so
     * without this the only way to find out whether ANY of this works is to play to a
     * beat. This fires the identical path -- worker thread, blocking
     * sceNpTrophyUnlockTrophy, system notification -- immediately after init.
     * Deliberately AFTER g_available is set, since mcsm_trophies_unlock() is a no-op
     * until then. Re-firing on later boots is harmless: the unlock-state bitmap seeded
     * above already holds the trophy, so it is skipped. */
    /* Anything earned in an earlier session that the system never recorded --
      * the whole reason the ledger exists -- goes back in now. */
     trophy_reconcile("boot");

    /* ONE LINE THAT ANSWERS "DO TROPHIES WORK?". Until now a reader had to add up
     * scattered per-id warnings to find out whether the system and our ledger
     * agreed, and the platinum -- which Sony awards itself, and which no API call
     * of ours can force -- had no status at all. earned is what the GAME has
     * awarded, held is what the SYSTEM admits to; the two diverging is the exact
     * failure the ledger exists to repair, so print both. */
    {
        unsigned earned = 0, held = 0;
        for (uint32_t id = 1; id < 128u; ++id) {
            const uint32_t mask = 1u << (id & 31u);
            if (__atomic_load_n(&g_earned.bits[id >> 5], __ATOMIC_ACQUIRE) & mask) ++earned;
            if (__atomic_load_n(&g_unlocked.bits[id >> 5], __ATOMIC_ACQUIRE) & mask) ++held;
        }
        const int platinum = mcsm_trophies_already_unlocked(0);
        l_info("TROPHY: earned=%u held=%u platinum=%s%s", earned, held,
               platinum ? "yes" : "no",
               earned > held ? " — the system is behind the ledger; the re-send above "
                               "is what closes that gap" : "");
    }

    { const int t = mcsm_cfg()->trophy_test;
      if (t > 0) {
          l_info("TROPHY: SELF-TEST unlocking id=%d (graphics.txt trophy_test) — "
                 "a system notification here proves context, worker and unlock all work", t);
          mcsm_trophies_unlock((uint32_t)t);
      } }
    return 0;
#endif /* MCSM_HAVE_TROPHY_PACK */
}

/* Push every earned id the system does not hold. Safe to call repeatedly: the
 * enqueue path drops anything already held, and the queue bit stops duplicates. */
static void trophy_reconcile(const char *why) {
    if (!g_available) return;
    unsigned pushed = 0;
    for (uint32_t id = 1; id < 128u; ++id) {
        if (!(__atomic_load_n(&g_earned.bits[id >> 5], __ATOMIC_ACQUIRE) &
              (1u << (id & 31u)))) continue;
        if (mcsm_trophies_already_unlocked(id)) continue;
        mcsm_trophies_unlock(id);
        ++pushed;
    }
    if (pushed)
        l_info("TROPHY: %s — re-sending %u earned achievement(s) the system does "
               "not hold. Without this they stay missing for good and the platinum "
               "can never complete.", why, pushed);
}

int mcsm_trophies_already_unlocked(uint32_t id) {
    if (id >= 128u) return 0;
    return (__atomic_load_n(&g_unlocked.bits[id >> 5], __ATOMIC_ACQUIRE) &
            (1u << (id & 31u))) != 0u;
}

void mcsm_trophies_unlock(uint32_t id) {
    if (!g_available) {
        /* ★ SAY IT ONCE. This was a bare `return`: with trophies unavailable --
         * no pack, no NoTrpDrm, context creation refused -- EVERY achievement the
         * game ever awards was dropped here in complete silence, and the log gave
         * no hint at the point of loss. The init failure is logged far earlier, at
         * boot, where it is easy to miss in a long capture. */
        static int s_said = 0;
        if (!s_said) {
            s_said = 1;
            l_warn("TROPHY: achievement id=%u DROPPED — the trophy backend is "
                   "unavailable (see the TROPHY lines at boot). Every achievement "
                   "this session will be lost the same way.", (unsigned)id);
        }
        return;
    }
    if (id >= 128u) { l_warn("TROPHY: id %u out of range", (unsigned)id); return; }
    /* Local bitmap check first: this is what keeps a story beat that re-fires from
     * queueing a redundant blocking unlock every time it plays. The bitmap is seeded
     * at init from the SYSTEM's store, so trophies earned in past sessions count. */
    if (mcsm_trophies_already_unlocked(id)) {
        /* Normally correct and very common -- a story beat replays and the trophy is
         * genuinely already held -- so it stays quiet after the first few. But it is
         * ALSO the exact path that swallows an achievement if g_unlocked is ever
         * populated wrongly (it is overwritten wholesale from
         * sceNpTrophyGetTrophyUnlockState after a registration), and until now that
         * case was indistinguishable from "nothing happened". */
        static unsigned s_skipped = 0;
        if (s_skipped++ < 24u)
            l_info("TROPHY: id=%u already held per the system bitmap — not re-unlocking "
                   "(skip #%u)", (unsigned)id, s_skipped);
        return;
    }

    const unsigned word = id >> 5;
    const uint32_t mask = 1u << (id & 31u);
    if ((atomic_fetch_or_explicit(&g_queued_bits[word], mask,
                                  memory_order_acq_rel) & mask) != 0u)
        return;

    /* The worker may have completed between the first bitmap check and our queue-bit
     * reservation. Do not enqueue a redundant system call in that narrow window. */
    if (mcsm_trophies_already_unlocked(id)) {
        atomic_fetch_and_explicit(&g_queued_bits[word], ~mask, memory_order_release);
        return;
    }

    int in_ring = 0;
    if (sceKernelTryLockMutex(g_queue_mutex, 1) >= 0) {
        if (g_queue_count < TROPHY_QUEUE_CAP) {
            g_queue[g_queue_tail] = (uint8_t)id;
            g_queue_tail = (g_queue_tail + 1u) % TROPHY_QUEUE_CAP;
            g_queue_count++;
            in_ring = 1;
        }
        sceKernelUnlockMutex(g_queue_mutex, 1);
    }

    /* Queue contention never reaches the script thread. The worker transfers this
     * atomic fallback into the ring before dequeuing its next request. */
    if (!in_ring)
        atomic_fetch_or_explicit(&g_deferred_bits[word], mask, memory_order_release);

    const int signal_rc = sceKernelSignalSema(g_req_sema, 1);
    if (signal_rc < 0) {
        /* With one bit per valid ID and a 128-slot semaphore this cannot overflow.
         * Retain the request so another successful wake can recover it. */
        l_warn("TROPHY: could not wake worker for id=%u rc=0x%08X; request retained",
               (unsigned)id, (unsigned)signal_rc);
    }
}

/* ★ DERIVE THE TROPHY ID FROM THE NAME — no configuration required.
 *
 * This is not a guess. The game's own data settles it: the engine's Lua calls
 * AchievementManager_Unlock("achievement_NN"), and achievementmanager.lua resolves
 * that through achievement_ids.prop, which carries a per-platform id column for
 * PS3 / PS4 / Steam / Vita / XB1 / Xbox360. Extracting that prop from
 * MCSM_android-pvr_Project_all.ttarch2 shows the Vita column is a PERFECT 1:1 map:
 *     achievement_01 -> Vita "001",  achievement_02 -> "002",  ... all 32 records,
 *     zero exceptions.
 * Trophy 000 is the platinum (pid -1 in TROPCONF), which is why the numbering starts
 * at 1 and why it lines up with the 51-icon pack exactly.
 *
 * Which of the two forms actually reaches us depends on whether the Lua's platform
 * lookup resolves (the prop has no Android column, and this build reports as
 * Platform_Android), so BOTH are accepted: the key "achievement_07" and the resolved
 * id "007" both yield 7. Anything else falls through to the map file.
 * Returns -1 when no id can be derived. */
static int trophy_id_from_name(const char *name) {
    const char *p = name;
    /* Accept an optional "achievement_" prefix, then require the remainder to be all
     * digits -- refusing anything else keeps a stray name from unlocking a random
     * trophy, which would be worse than not unlocking at all. */
    const char *pfx = "achievement_";
    size_t plen = strlen(pfx);
    if (strncmp(p, pfx, plen) == 0) p += plen;
    if (!*p) return -1;
    int v = 0;
    for (const char *q = p; *q; q++) {
        if (*q < '0' || *q > '9') return -1;
        v = v * 10 + (*q - '0');
        if (v > 127) return -1;
    }
    /* Trophy 000 is the PLATINUM (pid -1 in TROPCONF, see above). The system awards
     * it when its conditions are met; forcing it directly is exactly the "unlocking a
     * random trophy" this function's digit check exists to prevent, and 0 was the one
     * value that slipped through. The shipped data only ever emits achievement_01..32,
     * so nothing reaches this today -- but the guard was being upheld by the game's
     * data rather than by the code, and a game.txt trophy_map typo would reach it. */
    if (v == 0) return -1;
    return v;
}

/* Shared tail for both resolution paths. The engine re-fires achievement unlocks
 * whenever a story beat replays, so an id we already hold is dropped WITHOUT a log
 * line -- otherwise a replayed chapter writes the same "unlock" over and over and
 * buries whatever else the log was meant to show. Throttled confirmation only. */
static void trophy_unlock_resolved(const char *name, int id, const char *how) {
    if (mcsm_trophies_already_unlocked((uint32_t)id)) {
        static unsigned s_dup = 0;
        if (s_dup++ < 8u)
            l_info("TROPHY: achievement \"%s\" (id %d) is already held — ignoring "
                   "(further repeats are not logged)", name, id);
        return;
    }
    l_info("TROPHY: achievement \"%s\" -> trophy id %d (%s)", name, id, how);
    mcsm_trophies_unlock((uint32_t)id);
}

void mcsm_trophies_unlock_by_name(const char *name) {
    if (!name || !*name) return;
    /* An explicit mapping always wins, so a wrong derivation can be corrected on
     * device without a rebuild. The map now lives in game.txt as repeated
     * `trophy_map = <name>:<id>` lines; it used to be its own trophies.txt. */
    const int mapped = mcsm_game_trophy_id_for(name);
    if (mapped >= 0) {
        trophy_unlock_resolved(name, mapped, "mapped");
        return;
    }
    const int derived = trophy_id_from_name(name);
    if (derived >= 0) {
        trophy_unlock_resolved(name, derived, "derived");
        return;
    }
    /* Only reached by a name shaped like nothing the game data contains. Throttled so
     * a repeating story beat cannot flood the log. */
    static unsigned s_unmapped = 0;
    if (s_unmapped++ < 64u)
        l_info("TROPHY: achievement \"%s\" is UNMAPPED — add a line "
               "\"trophy_map = %s:<id>\" to ux0:data/mcsm/settings/game.txt", name, name);
}
