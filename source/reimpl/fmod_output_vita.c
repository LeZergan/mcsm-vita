/*
 * FMOD output plugin for PS Vita (sceAudioOut). This IS the audio path -- the
 * OpenSL ES impersonation it replaced was deleted on 2026-07-29.
 *
 * MODEL: callback-based, polling = 0. FMOD does NOT run a pump on this platform
 * (registered with polling = 1 first, and device counters showed getposition/
 * lock/unlock called exactly zero times while we pushed empty buffers). So our
 * drain thread pulls: readfrommixer runs FMOD's entire mixer INLINE on our
 * thread -- DSP graph, resampling, codec decode -- and we hand the result to
 * sceAudioOutOutput, whose blocking is the clock. Two consequences that are easy
 * to forget and expensive to rediscover: the thread needs a real stack (256KB,
 * not the 16KB it started with), and its priority must not starve the sim.
 *
 * ABI: FMOD Studio 1.06.08, confirmed at runtime by FMOD_System_GetVersion
 * returning 0x00010608. FMOD_OUTPUT_DESCRIPTION below is the 1.x low-level
 * layout for that generation -- 14 members. The 1.10+ redesign does not apply.
 *
 * out_lock / out_unlock / out_getposition are retained because the descriptor
 * layout is fixed, but with polling = 0 FMOD never calls them; their counters
 * are a canary that would catch a silent revert to polling.
 *
 * FAILURE: there is no fallback. If registerOutput or setOutputByPlugin fails
 * the session has no audio, so both paths log that plainly rather than naming a
 * path that no longer exists.
 */

#include <stdint.h>
#include <stdatomic.h>
#include "utils/lifecycle.h"
#include "utils/crowd_perf.h"
#include "reimpl/pthr.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/audioout.h>
#include <psp2/kernel/threadmgr.h>
#include <kubridge.h>
#include <so_util/so_util.h>

#include "../utils/logger.h"
#include "../utils/audio_gain.h"

#ifndef DATA_PATH
#define DATA_PATH "ux0:data/mcsm/"
#endif

/* ---- FMOD Studio 1.06 low-level output ABI (see header comment) ---- */
typedef int FMOD_RESULT_T;
#define FMOD_OK_T            0
#define FMOD_ERR_INTERNAL_T  36

typedef struct FMOD_OUTPUT_STATE_T {
    void *plugindata;
    FMOD_RESULT_T (*readfrommixer)(struct FMOD_OUTPUT_STATE_T *, void *, unsigned int);
} FMOD_OUTPUT_STATE_T;

typedef struct {
    const char   *name;
    unsigned int  version;
    int           polling;
    FMOD_RESULT_T (*getnumdrivers)(FMOD_OUTPUT_STATE_T *, int *);
    FMOD_RESULT_T (*getdriverinfo)(FMOD_OUTPUT_STATE_T *, int, char *, short *, int, void *, int *, int *, int *);
    FMOD_RESULT_T (*init)(FMOD_OUTPUT_STATE_T *, int, unsigned int, int *, int *, int *, int *, int, int, void *);
    FMOD_RESULT_T (*start)(FMOD_OUTPUT_STATE_T *);
    FMOD_RESULT_T (*stop)(FMOD_OUTPUT_STATE_T *);
    FMOD_RESULT_T (*close)(FMOD_OUTPUT_STATE_T *);
    FMOD_RESULT_T (*update)(FMOD_OUTPUT_STATE_T *);
    FMOD_RESULT_T (*gethandle)(FMOD_OUTPUT_STATE_T *, void **);
    FMOD_RESULT_T (*getposition)(FMOD_OUTPUT_STATE_T *, unsigned int *);
    FMOD_RESULT_T (*lock)(FMOD_OUTPUT_STATE_T *, unsigned int, unsigned int, void **, void **, unsigned int *, unsigned int *);
    FMOD_RESULT_T (*unlock)(FMOD_OUTPUT_STATE_T *, void *, void *, unsigned int, unsigned int);
} FMOD_OUTPUT_DESCRIPTION_T;

#define FMOD_SOUND_FORMAT_PCM16_T 2

_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "audio admission must not allocate locks");

/* ---- ring buffer shared between FMOD's mixer thread and our drain thread ---- */
static struct {
    int16_t     *ring;          /* interleaved PCM16                      */
    unsigned     frames;        /* ring capacity in FRAMES                */
    unsigned     grain;         /* frames handed to sceAudioOut per write */
    int          channels;
    int          rate;
    int          port;
    volatile unsigned play_cursor;   /* frames consumed by hardware  */
    atomic_int        running;
    atomic_int        started;
    SceUID       thread;
    /* Diagnostics: the chain is FMOD mixer -> lock -> unlock -> our ring ->
     * drain thread -> sceAudioOutOutput. Silence means it breaks somewhere in
     * there; counting each stage says exactly where instead of guessing. */
    volatile unsigned n_lock, n_unlock, n_getpos, n_out, n_outfail;
    volatile int      last_out_rc;
    volatile unsigned nz_frames;   /* non-silent frames seen leaving the ring */
    FMOD_OUTPUT_STATE_T *state;    /* needed to call readfrommixer            */
    volatile unsigned n_read, n_readfail;
    atomic_int        thread_exited;
    volatile int      teardown_failed; /* old drain UID still live; never start another */
    atomic_int        in_callback;   /* admitted grain, through output completion */
    unsigned          generation;    /* stop invalidates pending PCM; lock protected */
    unsigned          ring_capacity; /* frames the allocation can hold          */
    /* ★ 2026-08-11 — SLOT ROTATION. See the crunch note in drain_thread(): the
     * mixer must never write into the grain the hardware is currently streaming. */
    unsigned          slots;         /* grain-sized buffers available (>= 2)    */
    unsigned          slot;          /* which one the next mix goes into        */
    SceUID            lock;          /* serialises mixer access vs teardown     */

    /* ★★★ 2026-08-17 — AUDIO HEALTH, AND IT IS **NOT** #ifdef DEBUG_SOLOADER.
     *
     * Every counter above this block is debug-only and none of them is ever reported
     * anywhere, so "the audio is crackly" has had exactly zero telemetry behind it for
     * the entire life of this port -- the one subsystem whose failures are audible to
     * the player and invisible to us. These four are always compiled in (four unsigned
     * increments on a loop that runs ~47 times a second is free) and are printed by
     * mcsm_audio_health_report(), which the frame loop calls periodically.
     *
     * What each one distinguishes, because they fail for different reasons:
     *   underruns   the mixer had nothing ready when the hardware needed a grain. This
     *               is a SCHEDULING problem -- the sim starved FMOD -- and it tracks
     *               load, frame rate and ARM clock.
     *   clipped     samples the gain stage had to saturate. This is a LEVEL problem and
     *               tracks nothing about the system, which is exactly why the crunch it
     *               caused looked inexplicable. Non-zero here means audio_gain > 100.
     *   outfail     sceAudioOutOutput refused the buffer.
     *   grains      total grains delivered, so the others can be read as a rate. */
    volatile unsigned health_underruns;
    volatile unsigned health_clipped;
    volatile unsigned health_outfail;
    volatile unsigned health_grains;

    /* ★★★ 2026-08-18 — SIGNAL MEASUREMENT, BECAUSE THE PIPELINE MEASURED CLEAN.
     *
     * The first instrumented device log settled the easy half: 58 reports, zero
     * underruns, zero clipping, zero output failures, and 431 grains per 10s = exactly
     * 44100Hz. The output stage delivers every sample the mixer produces, on time and
     * unaltered -- and the audio was still bad. That rules out this file and points at
     * what FMOD HANDS US, which nothing was looking at.
     *
     * These four describe the actual waveform, and each one names a different fault:
     *   peak   full-scale (32767) means the mix is already clipped BEFORE our gain
     *          stage ever sees it -- distortion baked in upstream, which our clip
     *          counter cannot see because it only counts what OUR multiply saturates.
     *   sumsq  with the sample count gives RMS. RMS close to peak (a low crest factor)
     *          is the signature of a squared-off, distorted waveform; music and speech
     *          normally sit far below their peak.
     *   dc     a persistent non-zero mean is a DC offset, heard as a click at every
     *          buffer boundary and as general harshness.
     *   runs   consecutive identical samples. A large count means repeated or stuck
     *          data -- a buffer being replayed, or the mixer returning stale memory --
     *          which is heard as buzzing and is invisible to every other counter here. */
    volatile unsigned health_peak;
    volatile unsigned long long health_sumsq;
    volatile long long health_dc;
    volatile unsigned health_runs;
    volatile unsigned health_samples;

    /* Real hardware-underrun detection: see the timing block in drain_thread(). A grain
     * is grain/rate seconds of audio, so a delivery gap longer than that means the
     * speaker had nothing to play for the difference. */
    uint64_t          last_submit_us;
    volatile unsigned health_late_grains;
    volatile unsigned health_worst_late_us;
} g_out;

#ifdef DEBUG_SOLOADER
/* Where a late grain's time goes. readfrommixer runs FMOD's whole mixer on this
 * thread, so a slow mix is either real mixing work (CPU time close to wall time)
 * or waiting: a lock held elsewhere, or higher-priority threads on every core.
 * The sampler looks at this thread while a mix is overdue (cpu_sampler.c). */
volatile uint32_t mcsm_audio_mix_since;   /* start time | 1 while mixing, else 0 */
volatile SceUID mcsm_audio_tid;
static volatile unsigned mix_n, mix_slow, mix_max_us, mix_sum_us, mix_slow_cpu_us, mix_slow_wall_us;
/* FMOD's file reads (voice and music streams, bank loads) through the engine's
 * archive layer, timed. A stream holds about a second of audio; a read that
 * stalls longer than what is buffered is heard as a dropout even though the
 * output above reports clean. Installed in diagnostics builds only. */
static volatile unsigned sread_n, sread_bytes, sread_max_us, sread_50ms, sread_200ms;
typedef int (*sound_read_fn)(void *, void *, unsigned, unsigned *, void *);
static sound_read_fn native_sound_read;
static int timed_sound_read(void *handle, void *buffer, unsigned size, unsigned *got, void *user) {
    const uint64_t t0 = sceKernelGetSystemTimeWide();
    const int rc = native_sound_read(handle, buffer, size, got, user);
    const unsigned us = (unsigned)(sceKernelGetSystemTimeWide() - t0);
    sread_n++; sread_bytes += size;
    if (us > sread_max_us) sread_max_us = us;
    if (us > 50000u) sread_50ms++;
    if (us > 200000u) sread_200ms++;
    return rc;
}
/* SoundFileIO2::Initialize hands FMOD its read callback as pc + literal; the
 * literal (+0x88) is rewritten to reach the wrapper instead. Cold, runs once. */
void mcsm_sound_read_timing_patch(so_module *engine) {
    const uintptr_t init = so_symbol(engine, "_ZN19SoundSystemInternal12SoundFileIO210InitializeEPN4FMOD6SystemE");
    if (!init || init - engine->text_base != 0x92e474u) return;
    const uint32_t *w = (const uint32_t *)init;
    if (w[0x68/4] != 0xe08f3003u || w[0x88/4] != 0x00000274u || w[0x6c/4] != 0xebf023aau) {
        l_warn("AUDIOREAD: SoundFileIO2::Initialize layout mismatch (%08X %08X %08X); reads not timed",
               (unsigned)w[0x68/4], (unsigned)w[0x6c/4], (unsigned)w[0x88/4]);
        return;
    }
    const uintptr_t pc = init + 0x68u + 8u;
    native_sound_read = (sound_read_fn)(pc + 0x274u);
    const uint32_t lit = (uint32_t)((uintptr_t)timed_sound_read - pc);
    kuKernelCpuUnrestrictedMemcpy((void *)(init + 0x88u), &lit, 4);
    kuKernelFlushCaches((void *)(init + 0x88u), 4);
    l_info("AUDIOREAD: FMOD stream reads timed (native read 0x%X)", (unsigned)(pc + 0x274u - engine->text_base));
}
static uint64_t thread_cpu_us(void) {
    SceKernelThreadInfo info; info.size = sizeof(info);
    return sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) >= 0 ? *(const uint64_t *)&info.runClocks : 0;
}
#endif

/* Approximate read-only snapshot; the mixer never waits for the log writer. */
void mcsm_audio_perf_snapshot(unsigned values[7]) {
    values[0]=(unsigned)g_out.rate; values[1]=g_out.grain;
    values[2]=g_out.health_grains; values[3]=g_out.health_underruns;
    values[4]=g_out.health_outfail; values[5]=g_out.health_late_grains;
    values[6]=g_out.health_worst_late_us;
}

/* ★ THE AUDIO VERDICT, IN ONE LINE. Called periodically from the frame loop.
 *
 * Reports DELTAS, not totals: a rate is what distinguishes "it glitched once during a
 * chapter load" from "it is glitching continuously", and a total buries the second in
 * the first after a few minutes of play. Reads the volatile counters without a lock --
 * they are unsigned 32-bit increments on one thread and this is a diagnostic, so a torn
 * read costs an inaccurate line and nothing else.
 *
 * How to read it:
 *   underruns > 0   the mixer missed its deadline. SCHEDULING. Tracks load/clock/fps;
 *                   expect a few at scene loads, a steady rate means the sim is
 *                   starving FMOD.
 *   clipped   > 0   the gain stage saturated. LEVEL, not load. Only possible with
 *                   audio_gain > 100 in game.txt; this is the "crunchy" cause and is
 *                   identical with the overclock on or off.
 *   outfail   > 0   sceAudioOutOutput rejected a buffer; the port is in a bad state. */
void mcsm_audio_health_report(void) {
#ifdef DEBUG_SOLOADER
    static unsigned last_under = 0, last_clip = 0, last_fail = 0, last_grain = 0;

    const unsigned under = g_out.health_underruns;
    const unsigned clip  = g_out.health_clipped;
    const unsigned fail  = g_out.health_outfail;
    const unsigned grain = g_out.health_grains;

    const unsigned d_under = under - last_under;
    const unsigned d_clip  = clip  - last_clip;
    const unsigned d_fail  = fail  - last_fail;
    const unsigned d_grain = grain - last_grain;
    last_under = under; last_clip = clip; last_fail = fail; last_grain = grain;
    {
        /* Mix time per grain. "slow" = more than half the grain's playing time;
         * cpu% of those says working (near 100) or waiting (low). */
        const unsigned n = mix_n, sum = mix_sum_us, mx = mix_max_us, slow = mix_slow,
                       sw = mix_slow_wall_us, sc = mix_slow_cpu_us;
        mix_n = 0; mix_sum_us = 0; mix_max_us = 0; mix_slow = 0; mix_slow_wall_us = 0; mix_slow_cpu_us = 0;
        if (n) l_info("AUDIOMIX: %u mixes avg=%uus max=%uus slow=%u (cpu %u%% of their %ums)",
                      n, sum / n, mx, slow, sw ? (unsigned)((uint64_t)sc * 100u / sw) : 0u, sw / 1000u);
        const unsigned rn = sread_n, rkb = sread_bytes >> 10, rmax = sread_max_us, r50 = sread_50ms, r200 = sread_200ms;
        sread_n = 0; sread_bytes = 0; sread_max_us = 0; sread_50ms = 0; sread_200ms = 0;
        {
            extern void mcsm_fmod_usage(int *, float[5]);
            int playing; float cpu[5]; mcsm_fmod_usage(&playing, cpu);
            if (playing >= 0) l_info("AUDIOVOICES: %d playing | FMOD cpu dsp=%.1f%% stream=%.1f%% update=%.1f%% total=%.1f%%",
                                     playing, (double)cpu[0], (double)cpu[1], (double)cpu[3], (double)cpu[4]);
        }
        if (rn) l_info("AUDIOREAD: %u stream reads %uKB max=%ums over50ms=%u over200ms=%u",
                       rn, rkb, rmax / 1000u, r50, r200);
    }

    if (d_grain == 0u && d_under == 0u && d_fail == 0u) {
        /* Nothing was played at all since the last report. Worth one line, because
         * silent-and-idle and silent-because-broken look identical from the couch. */
        l_warn("AUDIODIAG: no grains delivered since the last report (port=%d started=%d "
               "thread_exited=%d) — audio is not running", g_out.port, g_out.started,
               g_out.thread_exited);
        return;
    }

    /* --- the waveform itself, reset each window so every line is about THIS window --- */
    const unsigned           peak    = g_out.health_peak;
    const unsigned long long sumsq   = g_out.health_sumsq;
    const long long          dc_sum  = g_out.health_dc;
    const unsigned           runs    = g_out.health_runs;
    const unsigned           samples = g_out.health_samples;
    g_out.health_peak = 0; g_out.health_sumsq = 0; g_out.health_dc = 0;
    g_out.health_runs = 0; g_out.health_samples = 0;

    unsigned rms = 0, crest_x10 = 0, run_pct = 0;
    long long dc_avg = 0;
    if (samples) {
        unsigned long long mean_sq = sumsq / samples;
        /* Integer sqrt: this is a diagnostic, and the drain thread has no business
         * pulling in floating point. */
        unsigned long long r = 0, bit = 1ull << 30;
        while (bit > mean_sq) bit >>= 2;
        while (bit) {
            if (mean_sq >= r + bit) { mean_sq -= r + bit; r = (r >> 1) + bit; }
            else r >>= 1;
            bit >>= 2;
        }
        rms = (unsigned)r;
        if (rms) crest_x10 = (unsigned)((peak * 10u) / rms);
        dc_avg = dc_sum / (long long)samples;
        run_pct = (unsigned)((unsigned long long)runs * 100ull / samples);
    }

    /* A distorted waveform is a WARNING even when every pipeline counter is clean --
     * that combination is precisely what the first instrumented log produced, and it is
     * the case this block exists to catch. Full-scale peak with a low crest factor is
     * clipping that happened before we ever saw the samples. */
    /* Read-and-reset, so these are per-window like everything else here. No separate
     * "last" tracking is needed precisely because they are cleared on read. */
    const unsigned late_grains = g_out.health_late_grains;
    const unsigned worst_late  = g_out.health_worst_late_us;
    g_out.health_late_grains = 0;
    g_out.health_worst_late_us = 0;

    /* ☠ runs% ONLY MEANS ANYTHING ON AUDIBLE SIGNAL. The first version flagged any
     * window above 40% identical consecutive samples, and the device log immediately
     * produced runs=96% with rms=48 and peak=730 -- which is not a stuck buffer, it is
     * QUIET. Near-silence is mostly equal samples by definition, so the check fired on
     * every quiet moment and turned 8 reports into false alarms. Gate it on the signal
     * being loud enough for repetition to be meaningful. */
    const int signal_audible = (rms > 800u);
    const int signal_suspect = (peak >= 32700u && crest_x10 && crest_x10 < 25u) ||
                               (dc_avg > 400 || dc_avg < -400) ||
                               (signal_audible && run_pct > 60u);

    if (d_under == 0u && d_clip == 0u && d_fail == 0u && late_grains == 0u &&
        !signal_suspect) {
        l_info("AUDIODIAG: clean — %u grains, no underruns/clipping/output failures, "
               "none delivered late | signal peak=%u rms=%u crest=%u.%u dc=%lld runs=%u%% "
               "(rate=%d ch=%d grain=%u slots=%u)",
               d_grain, peak, rms, crest_x10 / 10u, crest_x10 % 10u, dc_avg, run_pct,
               g_out.rate, g_out.channels, g_out.grain, g_out.slots);
        return;
    }

    l_warn("AUDIODIAG: ★ %u grains | underruns=%u (readfrommixer returned nothing) | "
           "LATE=%u worst +%uus (delivered after the speaker had already run dry — this "
           "is the one that is HEARD as crunch on heavy loads, and it is a SCHEDULING "
           "problem: the mix runs inline on the audio thread, so a starved sim starves "
           "audio) | clipped=%u | outfail=%u || SIGNAL peak=%u rms=%u crest=%u.%u "
           "dc=%lld runs=%u%% | rate=%d ch=%d grain=%u slots=%u",
           d_grain, d_under, late_grains, worst_late, d_clip, d_fail,
           peak, rms, crest_x10 / 10u, crest_x10 % 10u, dc_avg, run_pct,
           g_out.rate, g_out.channels, g_out.grain, g_out.slots);

    if (signal_suspect) {
        l_warn("AUDIODIAG: ☠ THE WAVEFORM ITSELF LOOKS WRONG, and the pipeline above is "
               "clean — so this was already true when FMOD handed us the samples, "
               "BEFORE our gain stage. peak=%u (32767 = full scale) crest=%u.%u "
               "(music/speech normally 4.0+; under 2.5 with a full-scale peak means a "
               "squared-off, clipped waveform) dc=%lld (a persistent offset clicks at "
               "every buffer edge) runs=%u%% identical consecutive samples (high = "
               "repeated or stale buffers, heard as buzzing). Suspect the engine-side "
               "mix: set `audio_rate = engine` in graphics.txt to stop the loader "
               "overriding FMOD's software mix rate, and compare.",
               peak, crest_x10 / 10u, crest_x10 % 10u, dc_avg, run_pct);
    }
#endif
}

/* FMOD owns its hardware port. Android AudioQuit/AudioDeviceClose can close
 * the independent Java AudioTrack port without invalidating this stream. Only
 * the drain thread (or init/close after joining it) changes this port. */
static uint64_t last_port_retry_us;
static void output_port_close(void) {
    if (g_out.port >= 0) sceAudioOutReleasePort(g_out.port);
    g_out.port = -1;
}

static int output_port_open(int allow_rate_fallback) {
    int rate = g_out.rate;
    const SceAudioOutMode mode = g_out.channels == 1 ?
        SCE_AUDIO_OUT_MODE_MONO : SCE_AUDIO_OUT_MODE_STEREO;
    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, g_out.grain, rate, mode);
    if (port < 0 && allow_rate_fallback && rate != 48000) {
        rate = 48000;
        port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, g_out.grain, rate, mode);
    }
    /* MAIN is valid only at 48 kHz; recovery never changes the mix rate. */
    if (port < 0 && rate == 48000)
        port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, g_out.grain, rate, mode);
    if (port < 0) return port;
    int volume[2] = {SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB};
    sceAudioOutSetVolume(port,
        (SceAudioOutChannelFlag)(SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH), volume);
    g_out.port = port;
    g_out.rate = rate;
    g_out.last_submit_us = 0;
    return 0;
}

static void output_port_recover(int rc) {
    /* Invalid ports cannot recover by resubmitting. Do not reopen on BUSY,
     * pointer/size errors or a single scheduling failure. */
    if (g_out.port >= 0 && (unsigned)rc != SCE_AUDIO_OUT_ERROR_NOT_OPENED &&
        (unsigned)rc != SCE_AUDIO_OUT_ERROR_INVALID_PORT) return;
    const uint64_t now = sceKernelGetSystemTimeWide();
    if (last_port_retry_us && now - last_port_retry_us < 1000000ULL) return;
    last_port_retry_us = now;
    output_port_close();
    int open_rc = output_port_open(0);
    l_warn("FMODOUT: own-port recovery output=0x%08X reopen=0x%08X port=%d rate=%d",
           (unsigned)rc, (unsigned)open_rc, g_out.port, g_out.rate);
}

static int drain_thread(SceSize args, void *argp) {
    mcsm_thread_storage_reset();
    mcsm_apply_thread_core_mask("audio mixer");
#ifdef DEBUG_SOLOADER
    mcsm_audio_tid = sceKernelGetThreadId();
#endif
    (void)args; (void)argp;
    int16_t *pending_pcm = NULL;
    unsigned pending_frames = 0;
    unsigned pending_generation = 0;
    /* sceAudioOutOutput BLOCKS until the grain has been consumed, so it is the
     * clock. No sleeping, no polling, no guessing -- the hardware sets the pace
     * and play_cursor advances in lockstep with what was actually heard, which
     * is exactly what getposition must report for FMOD to write ahead correctly. */
    while (g_out.running) {
        /* Keep the already mixed grain across suspend/output errors. Pulling
         * another grain after each rejected write silently fast-forwards FMOD
         * and rotates back into the buffer the hardware may still be reading. */
        if (mcsm_lifecycle_background()) {
            g_out.last_submit_us = 0;
            sceKernelDelayThread(5000);
            continue; /* running is checked again, so close can still join */
        }
        /* Admission and stop share this short lock. No loader lock is held
         * across native mixing or hardware output. Stop closes admission first,
         * then waits for the release below before native FMOD destroys anything.
         * Pending retries must use this same gate, even when no mixing is needed. */
        sceKernelLockMutex(g_out.lock, 1, NULL);
        FMOD_OUTPUT_STATE_T *st = g_out.state;
        if (!g_out.started || !g_out.running || !g_out.ring || !st) {
            sceKernelUnlockMutex(g_out.lock, 1);
            g_out.last_submit_us = 0;
            sceKernelDelayThread(5000);
            continue;
        }
        if (pending_generation != g_out.generation) pending_pcm = NULL;
        pending_generation = g_out.generation;
        atomic_store_explicit(&g_out.in_callback, 1, memory_order_relaxed);
        sceKernelUnlockMutex(g_out.lock, 1);
        if (pending_pcm) goto submit_pending;
        if (g_out.port < 0) {
            output_port_recover((int)SCE_AUDIO_OUT_ERROR_NOT_OPENED);
            if (g_out.port < 0) {
                atomic_store_explicit(&g_out.in_callback, 0, memory_order_release);
                sceKernelDelayThread(5000);
                continue;
            }
        }
        /* CALLBACK-BASED OUTPUT (2026-07-29). polling=1 was wrong for this build:
         * device counters showed getposition/lock/unlock called ZERO times while
         * our drain thread happily pushed 264 empty buffers. FMOD never started a
         * pumping thread.
         *
         * That matches how the Android backend actually works, and the old code
         * proves it -- opensl_audio.c needed a feed thread precisely because
         * OpenSL is callback-driven there: the OUTPUT drives FMOD, and FMOD's
         * mixer runs on whatever thread the output hands it. FMOD does not own a
         * pump on this platform, so waiting to be filled waits forever.
         *
         * So pull instead. readfrommixer runs the mixer inline and hands back
         * exactly the frames we ask for, on our thread, immediately before we
         * give them to the hardware. Same relationship as the old feed thread but
         * through FMOD's real API -- and still no fake OpenSL, no guessed sleep
         * (sceAudioOutOutput blocking is the clock), and no cursor negotiation. */
        /* ★★ 2026-08-11 — THE CRUNCH: THE MIXER WAS OVERWRITING AUDIO THAT WAS
         * STILL PLAYING.
         *
         * Every iteration mixed into g_out.ring and then handed g_out.ring to
         * sceAudioOutOutput -- the same address, forever. But sceAudioOutOutput does
         * not copy: it blocks until the PREVIOUS buffer has drained, queues this one,
         * and returns while the hardware is still reading from it. So the very next
         * readfrommixer() wrote new samples straight into the memory being streamed.
         *
         * With a light mixer the write finishes before the DMA reaches those samples
         * and nothing is audible, which is why this survived so long. Load the mixer
         * up -- a crowd of NPCs, many voices, a busy scene -- and the write races the
         * read: the output tears mid-grain and you get exactly the reported "janky and
         * crunchy when a lot of shit and NPCs are on screen". It is a classic
         * single-buffer audio bug, and the buffer to fix it with was already
         * allocated: out_init reserves `nbuf` grains (>= 2) and only slot 0 was ever
         * used.
         *
         * Rotate. The hardware keeps reading the grain we just queued while the mixer
         * fills a different one, so a slow mix can never corrupt audio in flight -- at
         * worst it arrives late, which is a dropout the hardware handles cleanly
         * rather than a torn buffer. */
        unsigned chunk = g_out.grain;
        /* ☠ THE SLOT COUNT IS A BOUNDS LIMIT, NOT A PREFERENCE. My first version read
         * `(g_out.slots >= 2) ? g_out.slots : 2`, i.e. it rotated through TWO slots
         * even when the ring only held ONE -- writing a whole grain past the end of
         * the allocation, on the audio thread, every other iteration. That is a worse
         * bug than the tearing it was meant to fix. Derive the limit from what is
         * actually owned and never round it up. */
        unsigned nslots = g_out.slots;
        if (nslots == 0u) {
            nslots = 1u;   /* not published yet — stay on slot 0 */
        }
        if (g_out.slot >= nslots) {
            g_out.slot = 0u;   /* a re-init shrank the ring under us */
        }
        int16_t *src = g_out.ring + (size_t)g_out.slot * chunk * (unsigned)g_out.channels;
        g_out.slot = (g_out.slot + 1u) % nslots;
        int pulled = 0;
        if (st->readfrommixer) {
#ifdef DEBUG_SOLOADER
            const uint64_t mix_t0 = sceKernelGetSystemTimeWide(), mix_c0 = thread_cpu_us();
            mcsm_audio_mix_since = (uint32_t)mix_t0 | 1u;
#endif
            int rrc = st->readfrommixer(st, src, chunk);
#ifdef DEBUG_SOLOADER
            {
                mcsm_audio_mix_since = 0;
                const unsigned wall = (unsigned)(sceKernelGetSystemTimeWide() - mix_t0);
                const unsigned budget = g_out.rate > 0 ? (unsigned)((uint64_t)chunk * 1000000u / (unsigned)g_out.rate) : 42666u;
                mix_n++; mix_sum_us += wall;
                if (wall > mix_max_us) mix_max_us = wall;
                if (wall > budget / 2u) {
                    mix_slow++; mix_slow_wall_us += wall;
                    mix_slow_cpu_us += (unsigned)(thread_cpu_us() - mix_c0);
                }
            }
#endif
            if (rrc == FMOD_OK_T) {
#ifdef DEBUG_SOLOADER
                g_out.n_read++;
#endif
                pulled = 1;
            } else {
#ifdef DEBUG_SOLOADER
                g_out.n_readfail++;
                if (g_out.n_readfail <= 3u) l_warn("FMODOUT: readfrommixer rc=%d", rrc);
#endif
            }
        }
        if (!pulled) {
            g_out.health_underruns++;
            /* Use the grain already reserved above. Advancing again on mixer
             * failure could overwrite the hardware's current grain with two slots. */
            memset(src, 0, (size_t)chunk * (unsigned)g_out.channels * sizeof(int16_t));
        }

#ifdef DEBUG_SOLOADER
        /* Is the mixer actually giving us signal, or are we faithfully playing
         * silence? Diagnostic sampling is not part of the production mix path. */
        for (unsigned q = 0; q < chunk * (unsigned)g_out.channels; q += 64) {
            if (src[q]) { g_out.nz_frames++; break; }
        }
#endif
        /* MASTER GAIN. The deleted OpenSL path fed sceAudioOut through
         * audio_output_i16_frames(), which applies audio_gain_q8() -- a 1.25x
         * default plus a 50-200%% override from audio_gain.txt. Writing the ring
         * straight to the port bypassed that, so every build since was ~2dB
         * quieter than the one testers signed off on and the gain file did
         * nothing. sceAudioOutSetVolume is pinned at 0dB, so this is the only
         * volume control the loader has. */
        {
            /* Only ever gain a grain we actually just pulled. Applying it to a
             * stale buffer re-multiplies the same samples every iteration --
             * 1.25^N -- and saturates to a full-scale square wave within about a
             * second. The `continue` above makes that unreachable now; this is
             * belt-and-braces because the failure mode is loud enough to hurt. */
            const int g = pulled ? audio_gain_q8() : 256;
            if (g != 256) {
                /* COUNT THE SATURATIONS. Gain above unity on an already-full-scale mix
                 * flat-tops peaks, which is heard as crunch, and nothing used to say so
                 * -- the clamp did its job silently. Comparing before and after is one
                 * extra register compare on a loop that already touches every sample,
                 * and only runs at all when the player has raised the gain. */
                const unsigned n = chunk * (unsigned)g_out.channels;
#ifdef DEBUG_SOLOADER
                unsigned clipped = 0;
                for (unsigned i = 0; i < n; i++) {
                    const int16_t in = src[i];
                    const int16_t out = audio_apply_gain_i16(in, g);
                    if (((int32_t)in * g) >> 8 != (int32_t)out) clipped++;
                    src[i] = out;
                }
                g_out.health_clipped += clipped;
#else
                audio_gain_block(src, src, n, g);
#endif
            }
        }
        /* ★ MEASURE THE WAVEFORM WE ARE ABOUT TO PLAY. Sampled, not exhaustive: every
         * 8th frame is plenty to characterise peak/RMS/DC over a 10s window, and keeps
         * this to a few hundred cheap integer ops per grain on a loop that runs ~43
         * times a second. Done AFTER the gain stage so it describes exactly what the
         * hardware receives. */
#ifdef DEBUG_SOLOADER
        {
            const unsigned n = chunk * (unsigned)g_out.channels;
            unsigned peak = g_out.health_peak;
            unsigned long long sumsq = 0;
            long long dc = 0;
            unsigned runs = 0;
            unsigned counted = 0;
            int16_t prev = 0;
            for (unsigned i = 0; i < n; i += 8u) {
                const int32_t v = src[i];
                const uint32_t a = (uint32_t)(v < 0 ? -v : v);
                if (a > peak) peak = a;
                sumsq += (unsigned long long)((int64_t)v * v);
                dc += v;
                if (counted && src[i] == prev) runs++;
                prev = src[i];
                counted++;
            }
            g_out.health_peak    = peak;
            g_out.health_sumsq  += sumsq;
            g_out.health_dc     += dc;
            g_out.health_runs   += runs;
            g_out.health_samples += counted;
        }

#endif /* waveform inspection remains debug-only */
        /* ★★★ 2026-08-19 — DETECT A REAL HARDWARE UNDERRUN, WHICH health_underruns
         * CANNOT SEE.
         *
         * `health_underruns` counts one thing: readfrommixer failing to hand us data.
         * That is NOT the same as the speaker running dry, and the device log proved the
         * gap -- 128 reports with underruns=0 while the player still heard crunching on
         * heavy loads. The reason is that readfrommixer runs FMOD's whole mixer INLINE on
         * this thread, so when the sim starves us the mix still succeeds, just LATE, and
         * the hardware has already run out of queued audio by the time we deliver.
         * Nothing downstream of that is observable from a return code.
         *
         * It IS observable from a clock. A grain is exactly grain/rate seconds of audio,
         * so back-to-back deliveries must average that. If the wall-clock gap between one
         * delivery and the next exceeds it, the port had nothing to play for the
         * difference -- that silence is the crunch. Measured on the submit side, before
         * the blocking call, so it captures the time WE spent rather than the time the
         * hardware made us wait. */
        pending_pcm = src;
        pending_frames = chunk;
submit_pending:
        if (mcsm_lifecycle_background() || !g_out.running || !g_out.started) {
            atomic_store_explicit(&g_out.in_callback, 0, memory_order_release);
            continue;
        }
        if (g_out.port < 0) {
            output_port_recover((int)SCE_AUDIO_OUT_ERROR_NOT_OPENED);
            if (g_out.port < 0) {
                atomic_store_explicit(&g_out.in_callback, 0, memory_order_release);
                sceKernelDelayThread(10000);
                continue;
            }
        }
        {
            const uint64_t now_us = sceKernelGetSystemTimeWide();
            if (g_out.last_submit_us && g_out.rate > 0) {
                const uint64_t budget_us =
                    ((uint64_t)pending_frames * 1000000ull) / (uint64_t)g_out.rate;
                const uint64_t gap = now_us - g_out.last_submit_us;
                /* 1.5x the grain duration: generous enough that ordinary scheduling
                 * jitter never counts, tight enough that a genuine dropout always does. */
                if (budget_us && gap > budget_us + (budget_us / 2ull)) {
                    g_out.health_late_grains++;
                    const unsigned overshoot = (unsigned)(gap - budget_us);
                    if (overshoot > g_out.health_worst_late_us) {
                        g_out.health_worst_late_us = overshoot;
                    }
                }
            }
            g_out.last_submit_us = now_us;
        }

        int rc = sceAudioOutOutput(g_out.port, pending_pcm);
#ifdef DEBUG_SOLOADER
        g_out.last_out_rc = rc;
        if (rc < 0) g_out.n_outfail++;
#endif
        if (rc < 0) {
            g_out.health_outfail++;
            output_port_recover(rc);
            /* Failed output does not provide hardware pacing. Retry this exact
             * PCM after one grain, without more mixing, gain or slot rotation. */
            g_out.last_submit_us = 0;
            unsigned retry_us = g_out.rate > 0 ?
                (unsigned)((uint64_t)pending_frames * 1000000u / (unsigned)g_out.rate) : 10000u;
            atomic_store_explicit(&g_out.in_callback, 0, memory_order_release);
            sceKernelDelayThread(retry_us < 5000u ? 5000u : retry_us);
            continue;
        }
#ifdef DEBUG_SOLOADER
        g_out.n_out++;
#endif
        g_out.health_grains++;
        g_out.play_cursor += pending_frames;
        pending_pcm = NULL;
        atomic_store_explicit(&g_out.in_callback, 0, memory_order_release);
    }
    g_out.thread_exited = 1;
    return 0;
}

/* FMOD 1.06.08 calls stop at 0x36d8c BEFORE destroying its mixer resources;
 * close is later. The other stop site at 0x44ab4 also precedes destruction.
 * Both ignore callback errors. A timed-out reader cannot be made safe by
 * retaining our ring/UID: native FMOD still owns and frees its graph and state.
 *
 * The native output callback contract requires stopping the stream here. The
 * inspected paths release their mixer/command locks before calling stop;
 * SystemLockScope is a separate API mutex (+0x1552c), not mixer locks 0/2/3.
 * Never hold g_out.lock while waiting. Do not add calls to native FMOD here.
 * An abnormal stuck native callback remains a hang to diagnose, not permission
 * to return into destruction with a live reader. Log once without busy-spinning. */
static void output_quiesce(int closing) {
    if (g_out.lock >= 0) sceKernelLockMutex(g_out.lock, 1, NULL);
    g_out.started = 0;
    ++g_out.generation;
    if (closing) {
        g_out.running = 0;
        g_out.state = NULL;
    }
    if (g_out.lock >= 0) sceKernelUnlockMutex(g_out.lock, 1);
    unsigned waited = 0;
    while (atomic_load_explicit(&g_out.in_callback, memory_order_acquire)) {
        sceKernelDelayThread(2000);
        if (++waited == 1000u)
            l_error("FMODOUT: stop waiting for an admitted audio callback; "
                    "native resources must remain alive until it returns");
    }
}

/* Once admission is closed and the callback released, a bounded OS join is
 * safe: a late thread can only leave a sleep/return, never re-enter native FMOD.
 * Keep the UID/port/ring on failure, and refuse init until the actual join. */
static int drain_thread_stop(void) {
    output_quiesce(1);

    if (g_out.thread >= 0) {
        /* The thread can be inside a blocking sceAudioOutOutput of up to one grain,
         * so let the flag settle first and then make the join the real barrier. */
        for (int i = 0; i < 200 && !g_out.thread_exited; i++) sceKernelDelayThread(2000);
        SceUInt to = 3000000;
        if (sceKernelWaitThreadEnd(g_out.thread, NULL, &to) >= 0) {
            sceKernelDeleteThread(g_out.thread);
            g_out.thread = -1;
            g_out.teardown_failed = 0;
        } else {
            /* Keep the UID and latch the failure. Clearing thread=-1 here allowed the
             * next init to set running=1 and start a second drain while this old one
             * could still wake and re-enter the new mixer state. Refuse re-init until
             * the real thread has joined. */
            g_out.teardown_failed = 1;
            l_error("FMODOUT: drain thread would not join — retaining uid 0x%08X and "
                    "blocking re-init rather than risking two mixer threads",
                    (unsigned)g_out.thread);
            return 0;
        }
    }
    return 1;
}

static FMOD_RESULT_T out_getnumdrivers(FMOD_OUTPUT_STATE_T *s, int *n) { (void)s; if (n) *n = 1; return FMOD_OK_T; }

static FMOD_RESULT_T out_getdriverinfo(FMOD_OUTPUT_STATE_T *s, int id, char *name, short *nameW,
                                       int namelen, void *guid, int *rate, int *mode, int *modech) {
    (void)s; (void)id; (void)nameW; (void)guid;
    if (name && namelen > 0) { strncpy(name, "PS Vita sceAudioOut", (size_t)namelen - 1); name[namelen - 1] = 0; }
    if (rate)   *rate   = 48000;
    if (mode)   *mode   = 3;  /* FMOD_SPEAKERMODE_STEREO */
    if (modech) *modech = 2;
    return FMOD_OK_T;
}

static FMOD_RESULT_T out_init(FMOD_OUTPUT_STATE_T *s, int driver, unsigned int flags, int *outputrate,
                              int *speakermode, int *speakermodechannels, int *format,
                              int dspbufferlength, int dspnumbuffers, void *extra) {
    (void)driver; (void)flags; (void)extra;

    if (g_out.lock < 0) g_out.lock = sceKernelCreateMutex("mcsm_fmod_out", 0, 0, NULL);
    if (g_out.lock < 0) {
        l_error("FMODOUT: mixer teardown mutex creation failed uid=0x%08X — refusing "
                "an output that cannot be synchronized", (unsigned)g_out.lock);
        return FMOD_ERR_INTERNAL_T;
    }

    /* Reconfiguration must join the old drain before reusing its ring/port.
     * This also covers an init retry without an intervening successful close. */
    if (g_out.thread >= 0) {
        l_warn("FMODOUT: init with a live drain thread — tearing the old one down first");
        if (!drain_thread_stop()) {
            l_error("FMODOUT: old drain thread is still live — refusing double-init");
            return FMOD_ERR_INTERNAL_T;
        }
    }

    output_port_close();
    int rate = (outputrate && *outputrate > 0) ? *outputrate : 48000;
    int chans = 2;

    /* Honour FMOD's requested DSP buffering: the ring is exactly the span FMOD
     * expects to write ahead into, so its lock offsets map 1:1 onto our frames. */
    unsigned grain  = (dspbufferlength > 0) ? (unsigned)dspbufferlength : 1024u;
    unsigned nbuf   = (dspnumbuffers   > 0) ? (unsigned)dspnumbuffers   : 4u;
    if (grain < 256u)  grain = 256u;
    if (grain > 8192u) grain = 8192u;
    if (nbuf  < 2u)    nbuf  = 2u;

    /* sceAudioOut requires a multiple of 64 frames. */
    grain = (grain + 63u) & ~63u;
    g_out.port = -1;
    g_out.grain    = grain;
    g_out.channels = chans;
    g_out.rate     = rate;
    g_out.state    = s;
    /* Allocate once and REUSE across FMOD's close/init cycles. FMOD reconfigures
     * its output at scene transitions -- the stop/close pair seen at boot -- and
     * the previous version freed the ring in close() while the drain thread was
     * still reading it. That use-after-free is what killed the game after the
     * menu loaded: the counters simply stopped mid-session with no close ever
     * logged, because the ring had been freed out from under a live reader.
     * Growing only when a later init asks for more is safe here, since the thread
     * is confirmed stopped before this point. */
    /* Size is only published AFTER the allocation succeeds. Committing frames up
     * front meant a failed realloc left the OLD smaller block paired with the NEW
     * larger count -- and the memset below then wrote past the end of it, with the
     * !g_out.ring guard passing because realloc correctly preserves the old
     * pointer on failure. Compute into locals, publish on success only. */
    unsigned want = grain * nbuf;
    if (nbuf > 16u) { nbuf = 16u; want = grain * nbuf; }   /* clamp: was unbounded above */
    if (!g_out.ring || g_out.ring_capacity < want) {
        int16_t *nring = (int16_t *)realloc(g_out.ring, (size_t)want * chans * sizeof(int16_t));
        if (!nring) {
            l_error("FMODOUT: ring realloc %u frames FAILED — keeping %u", want, g_out.ring_capacity);
            if (!g_out.ring) return FMOD_ERR_INTERNAL_T;
            want = g_out.ring_capacity;                     /* stay within what we own */
        } else {
            g_out.ring = nring; g_out.ring_capacity = want;
        }
    }
    g_out.frames = want;
    /* grain drives every read/write in the drain loop, so it must never exceed
     * what we actually own. It was published above before the allocation, so a
     * failed realloc previously left a large grain against a small ring -- FMOD
     * writing grain frames into a buffer sized for fewer. Clamp it here. */
    /* Hardware and mixer must agree on the grain, and hardware may retain
     * the previous grain after Output returns. Never degrade to one slot or
     * change the grain behind the port when memory is tight. */
    g_out.slots = g_out.grain ? g_out.frames / g_out.grain : 0;
    if (g_out.slots < 2u) {
        g_out.state = NULL;
        l_error("FMODOUT: retained ring cannot hold two hardware grains");
        return FMOD_ERR_INTERNAL_T;
    }
    g_out.slot = 0u;
    memset(g_out.ring, 0, (size_t)g_out.frames * chans * sizeof(int16_t));
    g_out.play_cursor = 0;
    g_out.last_submit_us = 0;

    last_port_retry_us = 0;
    int port_rc = output_port_open(1);
    rate = g_out.rate;
    if (!g_out.ring || port_rc < 0) {
        l_error("FMODOUT: init FAILED ring=%p port=%d", (void *)g_out.ring, g_out.port);
        return FMOD_ERR_INTERNAL_T;
    }

    if (outputrate)          *outputrate          = rate;
    if (speakermode)         *speakermode         = 3;
    if (speakermodechannels) *speakermodechannels = chans;
    if (format)              *format              = FMOD_SOUND_FORMAT_PCM16_T;

    g_out.running = 1;
    g_out.thread_exited = 0;
    /* PRIORITY: 0x70, not 0x40. 0x40 is SCE_KERNEL_HIGHEST_PRIORITY_USER and was
     * harmless while this thread only blocked in sceAudioOutOutput. It is not
     * harmless now: readfrommixer runs FMOD's whole mixer inline here, so at 0x40
     * that DSP/decode work preempts the sim and render threads (both at the 0xA0
     * pthread default) ~47 times a second on a title that is sim-bound. 0x70
     * still outranks them for latency without owning the CPU outright.
     *
     * STACK SIZE IS LOAD-BEARING (2026-07-29). readfrommixer runs FMOD's ENTIRE
     * mixer inline on this thread -- DSP graph traversal, resampling, codec
     * decode -- which is a deep call chain, not a memcpy. This thread was created
     * with 0x4000 (16KB) and the game began dying shortly after audio started,
     * always somewhere unrelated: rendering carried on, the audio counters went
     * quiet, and ~20s later it fell over in the DLC/network path. That is the
     * signature of a stack overflow corrupting whatever follows it, not of a bug
     * where it appears to happen.
     *
     * The old OpenSL feed thread never hit this because it was a pthread, and
     * pthr.c hands those a 128KB default -- 8x what this had. FMOD was simply
     * being given room it no longer had. 256KB restores headroom over the old
     * path rather than merely matching it, since the mixer depth here is the same
     * code that used to run on the pthread. */
    g_out.thread = sceKernelCreateThread("mcsm_fmod_out", drain_thread, 0x70, 0x40000, 0, 0, NULL);
    int start_rc = (g_out.thread >= 0) ? sceKernelStartThread(g_out.thread, 0, NULL) : -1;
    l_info("FMODOUT: drain thread uid=0x%08X start=0x%08X", (unsigned)g_out.thread, (unsigned)start_rc);
    /* NOTHING pulls the mixer without this thread, so a failure here is total silence.
     * Reporting FMOD_OK anyway (the old behaviour) left FMOD believing it had a working
     * output and the log claiming a successful init -- a silent no-audio session with
     * no evidence of why. Fail the init instead, and undo the state so a later attempt
     * starts clean. */
    if (g_out.thread < 0 || start_rc < 0) {
        l_error("FMODOUT: drain thread would not start (uid=0x%08X start=0x%08X) — "
                "no audio; failing init rather than reporting a working output",
                (unsigned)g_out.thread, (unsigned)start_rc);
        if (g_out.thread >= 0) { sceKernelDeleteThread(g_out.thread); g_out.thread = -1; }
        g_out.running = 0;
        g_out.state = NULL;
        output_port_close();
        return FMOD_ERR_INTERNAL_T;
    }

    l_info("FMODOUT: init rate=%d ch=%d grain=%u nbuf=%u ring=%u frames port=%d",
           rate, chans, grain, nbuf, g_out.frames, g_out.port);
    return FMOD_OK_T;
}

static FMOD_RESULT_T out_start(FMOD_OUTPUT_STATE_T *s) {
    if (g_out.lock < 0) return FMOD_ERR_INTERNAL_T;
    sceKernelLockMutex(g_out.lock, 1, NULL);
    int ready = g_out.state == s && g_out.running && g_out.thread >= 0;
    if (ready) g_out.started = 1;
    sceKernelUnlockMutex(g_out.lock, 1);
    if (!ready) return FMOD_ERR_INTERNAL_T;
    l_info("FMODOUT: start");
    return FMOD_OK_T;
}
static FMOD_RESULT_T out_stop (FMOD_OUTPUT_STATE_T *s) {
    (void)s;
    output_quiesce(0);
    l_info("FMODOUT: stop");
    return FMOD_OK_T;
}
static FMOD_RESULT_T out_update(FMOD_OUTPUT_STATE_T *s) { (void)s; return FMOD_OK_T; }
static FMOD_RESULT_T out_gethandle(FMOD_OUTPUT_STATE_T *s, void **h) { (void)s; if (h) *h = (void *)(intptr_t)g_out.port; return FMOD_OK_T; }

static FMOD_RESULT_T out_close(FMOD_OUTPUT_STATE_T *s) {
    (void)s;
    l_info("FMODOUT: close ENTER (read=%u out=%u) — stopping drain thread",
           g_out.n_read, g_out.n_out);
    const int stopped = drain_thread_stop();
    if (stopped) output_port_close();
    /* Deliberately NOT freeing g_out.ring: it is reused by the next init. See the
     * note there -- freeing it here is what crashed the game after menu load. */
    l_info("FMODOUT: close DONE (buffer retained for reuse, stopped=%d)", stopped);
    return stopped ? FMOD_OK_T : FMOD_ERR_INTERNAL_T;
}

/* The hardware play cursor, in frames, wrapped to the ring. FMOD subtracts this
 * from its own write cursor to decide how much it may safely produce. */
static FMOD_RESULT_T out_getposition(FMOD_OUTPUT_STATE_T *s, unsigned int *pcm) {
    (void)s;
#ifdef DEBUG_SOLOADER
    g_out.n_getpos++;
#endif
    if (pcm) *pcm = g_out.frames ? (g_out.play_cursor % g_out.frames) : 0u;
    return FMOD_OK_T;
}

static FMOD_RESULT_T out_lock(FMOD_OUTPUT_STATE_T *s, unsigned int offset, unsigned int length,
                              void **ptr1, void **ptr2, unsigned int *len1, unsigned int *len2) {
    (void)s;
    if (!g_out.ring || !g_out.frames) return FMOD_ERR_INTERNAL_T;
#ifdef DEBUG_SOLOADER
    g_out.n_lock++;
#endif
    offset %= g_out.frames;
    if (length > g_out.frames) length = g_out.frames;
    unsigned first = length;
    if (offset + first > g_out.frames) first = g_out.frames - offset;   /* split at wrap */
    if (ptr1) *ptr1 = g_out.ring + (size_t)offset * g_out.channels;
    if (len1) *len1 = first;
    if (ptr2) *ptr2 = (length > first) ? g_out.ring : NULL;
    if (len2) *len2 = length - first;
    return FMOD_OK_T;
}

/* Nothing to copy: FMOD wrote straight into the ring, and the drain thread reads
 * it from there. Real hardware backends would commit here; we already own the
 * memory the mixer filled. */
static FMOD_RESULT_T out_unlock(FMOD_OUTPUT_STATE_T *s, void *p1, void *p2, unsigned int l1, unsigned int l2) {
    (void)s; (void)p1; (void)p2;
#ifdef DEBUG_SOLOADER
    g_out.n_unlock++;
    if (g_out.n_unlock <= 4u) l_info("FMODOUT: unlock #%u len1=%u len2=%u", g_out.n_unlock, l1, l2);
#else
    (void)l1; (void)l2;
#endif
    return FMOD_OK_T;
}

void mcsm_fmod_output_report(void) {
#ifndef DEBUG_SOLOADER
    return;
#else
    if (!g_out.ring && !g_out.n_read) return;   /* never initialised at all */
    l_info("FMODOUT: read=%u readfail=%u out=%u outfail=%u rc=0x%08X nonsilent=%u | lock=%u unlock=%u getpos=%u started=%d",
           g_out.n_read, g_out.n_readfail, g_out.n_out, g_out.n_outfail,
           (unsigned)g_out.last_out_rc, g_out.nz_frames,
           g_out.n_lock, g_out.n_unlock, g_out.n_getpos, g_out.started);
#endif
}

static FMOD_OUTPUT_DESCRIPTION_T g_desc = {
    "PS Vita sceAudioOut (MCSM loader)",
    0x00010608u,          /* built against FMOD Studio 1.06.08, as reported by the live system */
    0,                    /* callback-based: WE pull via readfrommixer. polling=1 was tried
                           * first and FMOD never called getposition/lock/unlock even once. */
    out_getnumdrivers, out_getdriverinfo, out_init, out_start, out_stop, out_close,
    out_update, out_gethandle, out_getposition, out_lock, out_unlock,
};


/* Returns 1 if the engine is now driven by this backend; 0 means no audio. */
int mcsm_fmod_output_install(void *low_level_system,
                             int (*reg)(void *, const void *, unsigned int *),
                             int (*setbyplugin)(void *, unsigned int)) {
    if (!low_level_system || !reg || !setbyplugin) {
        l_warn("FMODOUT: cannot install (system=%p reg=%p set=%p)", low_level_system, (void *)reg, (void *)setbyplugin);
        return 0;
    }
    /* Only initialise these ONCE. Blanking them unconditionally orphaned a live
     * drain thread on a second Studio::initialize: out_init's double-init guard
     * tests thread >= 0, so it saw nothing to tear down and started a SECOND
     * thread pulling the same mixer into the same ring; and lock = -1 leaked the
     * mutex while every `if (g_out.lock >= 0)` site silently became a no-op,
     * disabling the very teardown protection this file adds. */
    static int s_once = 0;
    if (!s_once) { s_once = 1; g_out.port = -1; g_out.thread = -1; g_out.lock = -1; }

    unsigned int handle = 0;
    int rc = reg(low_level_system, &g_desc, &handle);
    if (rc != FMOD_OK_T) {
        l_error("FMODOUT: registerOutput FAILED rc=%d — NO AUDIO this session (no fallback exists)", rc);
        return 0;
    }
    int rc2 = setbyplugin(low_level_system, handle);
    if (rc2 != FMOD_OK_T) {
        l_error("FMODOUT: setOutputByPlugin FAILED rc=%d handle=%u — NO AUDIO this session (no fallback exists)", rc2, handle);
        return 0;
    }
    l_info("FMODOUT: INSTALLED — engine now on a real FMOD output plugin (handle=%u), "
           "no OpenSL impersonation, no feed thread", handle);
    return 1;
}
