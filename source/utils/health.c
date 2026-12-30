/*
 * Copyright (C) 2026 Ellie J Turner
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

/*
 * Periodic whole-system health block. See health.h for why this exists at all.
 *
 * Design rules, because a diagnostic that costs something gets turned off and then is
 * not there when it is needed:
 *
 *   - The per-frame path is one increment and one compare. Everything else happens once
 *     per report interval.
 *   - Every number is a DELTA since the previous report. A total tells you a fault
 *     happened at some point in the last hour; a rate tells you whether it is happening
 *     NOW, which is the question being asked.
 *   - Each line is self-describing. These logs get read weeks later, and by people who
 *     did not write the counter.
 *   - The whole thing compiles out in a production build, because l_info/l_warn do.
 *     Nothing here is load-bearing for gameplay.
 */

#include "utils/health.h"
#include "utils/logger.h"
#include "utils/config.h"
#include "reimpl/io.h"

#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/processmgr.h>
#include <string.h>
#include <unistd.h>

#ifdef DEBUG_SOLOADER
/* ~10s at the 30fps this port targets. Short enough to localise a fault to a single
 * scene or a single loud passage, which is the resolution these reports are read at --
 * a 30s interval smears a chapter transition and an audio glitch into one sample.
 * Six lines per report; log_sync defaults on, so the tail survives a force-quit. */
#define HEALTH_REPORT_FRAMES 300u

extern void mcsm_audio_health_report(void);
extern volatile uint32_t g_mcsm_present_dt_us;

static unsigned g_frames_since_report = 0;
static unsigned g_report_index = 0;

static void health_report_memory(void) {
    SceKernelFreeMemorySizeInfo info;
    info.size = sizeof(info);
    if (sceKernelGetFreeMemorySize(&info) != 0) {
        return;
    }
    /* Free memory is reported as an ABSOLUTE, not a delta: what matters is how close to
     * the floor it is, and a slow leak shows up as a monotone fall across reports.
     *
     * ☠ DO NOT WARN ON free_cdram == 0. It is the NORMAL steady state, not a fault:
     * vglInit claims the whole CDRAM pool up front and hands textures out of it itself,
     * so the system allocator legitimately reports zero for the entire session. The
     * first version of this check treated it as an error and produced 58 identical
     * "★ LOW" warnings in one log -- the single most frequent line in the file, all of
     * it noise, sitting directly above the real findings. A diagnostic that cries wolf
     * is worse than no diagnostic: it trains you to skim past the block that matters.
     * Only free_user says anything here, because that is the pool the engine's own
     * allocations and vitaGL's RAM texture fallback actually come out of. */
    const unsigned user_kb  = (unsigned)(info.size_user / 1024);
    const unsigned cdram_kb = (unsigned)(info.size_cdram / 1024);
    if (user_kb < 8u * 1024u) {
        l_warn("HEALTH mem: ★ LOW USER MEMORY — free_user=%uKB (cdram=%uKB, which is "
               "expected to be 0: vitaGL owns that pool). Below ~8MB the engine's "
               "allocations and vitaGL's RAM texture fallback start failing, which is "
               "the shape of black textures and mid-session freezes.", user_kb, cdram_kb);
    } else {
        l_info("HEALTH mem: free_user=%uKB free_cdram=%uKB (cdram 0 is normal — "
               "vitaGL holds that pool)", user_kb, cdram_kb);
        /* Highest point the game's own heap has ever reached. */
        SceKernelMemBlockInfo heap;
        char *top = sbrk(0);
        memset(&heap, 0, sizeof(heap)); heap.size = sizeof(heap);
        if (top != (char *)-1 && sceKernelGetMemBlockInfoByAddr(top - 1, &heap) >= 0)
            l_info("HEALTH heap: reached %uKB of %uKB", (unsigned)((top - (char *)heap.mappedBase) / 1024),
                   (unsigned)(heap.mappedSize / 1024));
    }
}

static void health_report_io(void) {
    McsmIoHealth io;
    mcsm_io_health_snapshot(&io);

    static unsigned last_recovered = 0, last_failed = 0, last_trips = 0;
    const unsigned d_rec  = io.emfile_recovered - last_recovered;
    const unsigned d_fail = io.emfile_failed    - last_failed;
    const unsigned d_trip = io.breaker_trips    - last_trips;
    last_recovered = io.emfile_recovered;
    last_failed    = io.emfile_failed;
    last_trips     = io.breaker_trips;

    if (d_fail || d_trip) {
        l_warn("HEALTH io: ★ DESCRIPTOR EXHAUSTION — %u opens gave up, %u breaker "
               "trip(s), %u recovered. An open that gives up is a texture that does not "
               "load or a save that does not write, and it is silent from the couch. "
               "cached_archive_fds=%u save_fds=%u save_files=%u",
               d_fail, d_trip, d_rec, io.cached_raw_fds, io.savedata_fds_open,
               io.savedata_files_open);
    } else if (d_rec) {
        l_info("HEALTH io: fd pressure survived — %u open(s) recovered after trimming, "
               "none lost (cached_archive_fds=%u)", d_rec, io.cached_raw_fds);
    } else {
        l_info("HEALTH io: clean — cached_archive_fds=%u save_fds=%u save_files=%u",
               io.cached_raw_fds, io.savedata_fds_open, io.savedata_files_open);
    }

    if (io.savedata_overflowed) {
        l_warn("HEALTH io: ☠ the save-tracking table has overflowed at least once this "
               "session. Some save writes closed WITHOUT an fsync, so they may not "
               "survive a force-quit — this is the shape of 'my choices survive a few "
               "reboots and then vanish'.");
    }
}

static void health_report_pacing(void) {
    extern void mcsm_pace_take(uint32_t *, uint32_t *, uint32_t *, uint32_t *,
                               uint32_t *, uint32_t *);
    uint32_t n = 0, mean = 0, mn = 0, mx = 0, late = 0, stall = 0;
    mcsm_pace_take(&n, &mean, &mn, &mx, &late, &stall);
    if (!n) {
        return;
    }

    const int cap = mcsm_cfg()->fps_cap;
    /* fps x10 from the MEAN interval, plus the worst frame, plus how many missed. The
     * old version printed one instantaneous sample and consistently reported the cap
     * while the game was visibly hitching -- see the accumulator in glutil.c. */
    const unsigned mean_fps_x10 = mean ? (unsigned)(10000000ull / mean) : 0u;
    const unsigned worst_fps_x10 = mx ? (unsigned)(10000000ull / mx) : 0u;
    const unsigned late_pct = (unsigned)((unsigned long long)late * 100ull / n);

    if (late || stall) {
        l_warn("HEALTH pace: ★ %u frames | mean %uus (~%u.%u fps) | best %uus | WORST "
               "%uus (~%u.%u fps) | %u late (%u%%) %u stalls | cap %d. The mean sits near "
               "the cap because a capped presenter spends most frames ON it — the LATE "
               "count and the WORST frame are what the player actually feels, and a "
               "single-sample reading cannot see either.",
               n, mean, mean_fps_x10 / 10u, mean_fps_x10 % 10u, mn,
               mx, worst_fps_x10 / 10u, worst_fps_x10 % 10u, late, late_pct, stall, cap);
    } else {
        l_info("HEALTH pace: %u frames | mean %uus (~%u.%u fps) | best %uus worst %uus "
               "| no late frames | cap %d",
               n, mean, mean_fps_x10 / 10u, mean_fps_x10 % 10u, mn, mx, cap);
    }
}

static void health_report(const char *why) {
    g_report_index++;
    l_info("=== HEALTH #%u (%s) ===", g_report_index, why ? why : "periodic");
    /* Audio first: it is the subsystem the player hears failing, and the one that had no
     * telemetry at all until 2026-08-17. */
    mcsm_audio_health_report();
    health_report_io();
    mcsm_prefs_io_report("periodic");
    health_report_pacing();
    health_report_memory();
    { extern void mcsm_small_report(void); mcsm_small_report(); }
    { extern void mcsm_engine_memory_report(void); mcsm_engine_memory_report(); }
}

void mcsm_health_report_now(const char *why) {
    g_frames_since_report = 0;
    health_report(why);
}

void mcsm_health_tick(void) {
    if (++g_frames_since_report < HEALTH_REPORT_FRAMES) {
        return;
    }
    g_frames_since_report = 0;
    health_report("periodic");
}
#else
/* Logging macros alone do not remove side-effecting snapshot/kernel calls.
 * Shipping builds must not periodically lock IO metadata or query memory to
 * produce a report whose text is compiled out. */
void mcsm_health_report_now(const char *why) { (void)why; }
void mcsm_health_tick(void) { }
#endif
