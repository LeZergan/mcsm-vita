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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/audioout.h>
#include <psp2/kernel/threadmgr.h>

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

/* ---- ring buffer shared between FMOD's mixer thread and our drain thread ---- */
static struct {
    int16_t     *ring;          /* interleaved PCM16                      */
    unsigned     frames;        /* ring capacity in FRAMES                */
    unsigned     grain;         /* frames handed to sceAudioOut per write */
    int          channels;
    int          rate;
    int          port;
    atomic_uint play_cursor;
    atomic_int running;
    atomic_int started;
    atomic_uint stop_generation; /* invalidate a pending block across stop/start */
    SceUID       thread;
    /* Diagnostics: the chain is FMOD mixer -> lock -> unlock -> our ring ->
     * drain thread -> sceAudioOutOutput. Silence means it breaks somewhere in
     * there; counting each stage says exactly where instead of guessing. */
    atomic_uint n_lock, n_unlock, n_getpos, n_out, n_outfail;
    atomic_int last_out_rc;
    atomic_uint nz_frames;
    FMOD_OUTPUT_STATE_T *state; /* immutable until the drain thread joins */
    atomic_uint n_read, n_readfail;
    unsigned          ring_capacity; /* frames the allocation can hold          */
    /* ★ 2026-08-11 — SLOT ROTATION. See the crunch note in drain_thread(): the
     * mixer must never write into the grain the hardware is currently streaming. */
    unsigned          slots;         /* grain-sized buffers available (>= 2)    */
    unsigned          slot;          /* which one the next mix goes into        */
} g_out = { .port = -1, .thread = -1 };

/* Never block an FMOD callback on a lifecycle operation that is waiting
 * for FMOD itself. Only init/close can change ring geometry or ownership. */
static atomic_flag lifecycle_busy = ATOMIC_FLAG_INIT;

static int drain_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    const unsigned chunk = g_out.grain;
    const unsigned samples = chunk * (unsigned)g_out.channels;
    const unsigned slots = g_out.slots;
    FMOD_OUTPUT_STATE_T *const st = g_out.state;
    int gain = 0;
    while (atomic_load_explicit(&g_out.running, memory_order_acquire)) {
        const unsigned generation = atomic_load_explicit(&g_out.stop_generation, memory_order_acquire);
        if (!atomic_load_explicit(&g_out.started, memory_order_acquire)) {
            sceKernelDelayThread(5000);
            continue;
        }
        /* Keep the slot idle until output actually succeeds. Advancing on a
         * mixer/output failure could wrap back onto a buffer still playing. */
        int16_t *src = g_out.ring + (size_t)g_out.slot * samples;
        int pulled = 0;
        if (st->readfrommixer) {
            int rrc = st->readfrommixer(st, src, chunk);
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
        if (!atomic_load_explicit(&g_out.running, memory_order_acquire)) break;
        if (!atomic_load_explicit(&g_out.started, memory_order_acquire)) continue;
        if (!pulled) { sceKernelDelayThread(2000); continue; }
#ifdef DEBUG_SOLOADER
        /* Is the mixer actually giving us signal, or are we faithfully playing
         * silence? Diagnostic sampling is not part of the production mix path. */
        for (unsigned q = 0; q < chunk * (unsigned)g_out.channels; q += 64) {
            if (src[q]) { g_out.nz_frames++; break; }
        }
#endif
        if (!gain) gain = audio_gain_q8();
        if (gain != 256) audio_gain_block(src, src, samples, gain);
        /* readfrommixer advances by a full grain. On a transient hardware
         * failure, retry these samples rather than consuming another grain
         * every 2 ms and running dialogue ahead of the displayed scene.
         * Stop/start invalidates pending audio even during the retry sleep. */
        int rc = -1;
        unsigned delay_us = 2000;
        while (atomic_load_explicit(&g_out.running, memory_order_acquire) &&
               atomic_load_explicit(&g_out.started, memory_order_acquire) &&
               generation == atomic_load_explicit(&g_out.stop_generation, memory_order_acquire)) {
            rc = sceAudioOutOutput(g_out.port, (void *)src);
#ifdef DEBUG_SOLOADER
            g_out.last_out_rc = rc;
            if (rc < 0) g_out.n_outfail++;
#endif
            if (rc >= 0) break;
            sceKernelDelayThread(delay_us);
            if (delay_us < 16000) delay_us *= 2;
        }
        if (rc < 0) continue;
#ifdef DEBUG_SOLOADER
        g_out.n_out++;
#endif
        if (++g_out.slot == slots) g_out.slot = 0;
        atomic_store_explicit(&g_out.play_cursor, g_out.slot * chunk, memory_order_relaxed);
    }
    return 0;
}

/* FMOD can call close while holding its mixer lock. On timeout keep
 * ownership of the thread, port and allocation. A later close/init retries
 * the join before the old worker's storage can be reused. */
static int drain_thread_stop(void) {
    atomic_store_explicit(&g_out.started, 0, memory_order_release);
    atomic_store_explicit(&g_out.running, 0, memory_order_release);
    if (g_out.thread >= 0) {
        SceUInt timeout = 3000000;
        if (sceKernelWaitThreadEnd(g_out.thread, NULL, &timeout) < 0) {
            l_error("FMODOUT: worker 0x%08X has not joined, deferring reuse",
                    (unsigned)g_out.thread);
            return 0;
        }
        sceKernelDeleteThread(g_out.thread);
        g_out.thread = -1;
    }
    if (g_out.port >= 0 && g_out.port == mcsm_audio_port_id()) audio_close_port();
    g_out.port = -1;
    g_out.state = NULL;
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

static FMOD_RESULT_T init_locked(FMOD_OUTPUT_STATE_T *s, int driver, unsigned int flags, int *outputrate,
                              int *speakermode, int *speakermodechannels, int *format,
                              int dspbufferlength, int dspnumbuffers, void *extra) {
    (void)driver; (void)flags; (void)extra;

    if (!s || !drain_thread_stop()) return FMOD_ERR_INTERNAL_T;

    int rate = (outputrate && *outputrate > 0) ? *outputrate : 48000;
    int chans = 2;

    /* Honour FMOD's requested DSP buffering: the ring is exactly the span FMOD
     * expects to write ahead into, so its lock offsets map 1:1 onto our frames. */
    unsigned grain  = (dspbufferlength > 0) ? (unsigned)dspbufferlength : 1024u;
    unsigned nbuf   = (dspnumbuffers   > 0) ? (unsigned)dspnumbuffers   : 4u;
    if (grain < 256u)  grain = 256u;
    if (grain > 8192u) grain = 8192u;
    if (nbuf  < 2u)    nbuf  = 2u;

    if (nbuf > 16u) nbuf = 16u;
    int actual_grain = audio_open_port(rate, chans, (int)grain);
    g_out.port = mcsm_audio_port_id();
    if (actual_grain <= 0 || actual_grain > 8192 || g_out.port < 0)
        return FMOD_ERR_INTERNAL_T;
    grain = (unsigned)actual_grain;
    /* Report the rate the hardware port really runs at, not the one requested:
     * an unsupported request is opened at 48000, and telling FMOD otherwise makes
     * it mix at the wrong speed. */
    {
        const int port_rate = mcsm_audio_port_rate();
        if (port_rate > 0 && port_rate != rate) {
            l_warn("FMODOUT: requested %d Hz, hardware port opened at %d Hz -- mixing at %d",
                   rate, port_rate, port_rate);
            rate = port_rate;
        }
    }
    g_out.grain    = grain;
    g_out.channels = chans;
    g_out.rate     = rate;
    g_out.state    = s;
    /* Hardware always consumes a full grain. Never shrink the software
     * grain to fit an old allocation or fall back to one in-flight slot. */
    unsigned want = grain * nbuf;
    if (g_out.ring_capacity < want) {
        int16_t *next = realloc(g_out.ring, (size_t)want * chans * sizeof(*next));
        if (next) {
            g_out.ring = next;
            g_out.ring_capacity = want;
        } else {
            nbuf = g_out.ring_capacity / grain;
            if (nbuf < 2u) {
                l_error("FMODOUT: insufficient storage for two %u-frame buffers", grain);
                return FMOD_ERR_INTERNAL_T;
            }
            want = grain * nbuf;
        }
    }
    g_out.frames = want;
    g_out.slots = nbuf;
    g_out.slot = 0u;
    memset(g_out.ring, 0, (size_t)g_out.frames * chans * sizeof(int16_t));
    g_out.play_cursor = 0;

    if (outputrate)          *outputrate          = rate;
    if (speakermode)         *speakermode         = 3;
    if (speakermodechannels) *speakermodechannels = chans;
    if (format)              *format              = FMOD_SOUND_FORMAT_PCM16_T;

    g_out.running = 1;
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
        return FMOD_ERR_INTERNAL_T;
    }

    l_info("FMODOUT: init rate=%d ch=%d grain=%u nbuf=%u ring=%u frames port=%d",
           rate, chans, grain, nbuf, g_out.frames, g_out.port);
    return FMOD_OK_T;
}

static FMOD_RESULT_T out_init(FMOD_OUTPUT_STATE_T *s, int driver, unsigned int flags,
                              int *rate, int *mode, int *channels, int *format,
                              int grain, int buffers, void *extra) {
    if (atomic_flag_test_and_set_explicit(&lifecycle_busy, memory_order_acquire))
        return FMOD_ERR_INTERNAL_T;
    int rc = init_locked(s, driver, flags, rate, mode, channels, format, grain, buffers, extra);
    if (rc != FMOD_OK_T && g_out.thread < 0) drain_thread_stop();
    atomic_flag_clear_explicit(&lifecycle_busy, memory_order_release);
    return rc;
}

static FMOD_RESULT_T out_start(FMOD_OUTPUT_STATE_T *s) {
    if (atomic_flag_test_and_set_explicit(&lifecycle_busy, memory_order_acquire))
        return FMOD_ERR_INTERNAL_T;
    int valid = s && s == g_out.state && g_out.running;
    if (valid) atomic_store_explicit(&g_out.started, 1, memory_order_release);
    atomic_flag_clear_explicit(&lifecycle_busy, memory_order_release);
    return valid ? FMOD_OK_T : FMOD_ERR_INTERNAL_T;
}

static FMOD_RESULT_T out_stop(FMOD_OUTPUT_STATE_T *s) {
    if (atomic_flag_test_and_set_explicit(&lifecycle_busy, memory_order_acquire))
        return FMOD_ERR_INTERNAL_T;
    if (s && s == g_out.state) {
        atomic_store_explicit(&g_out.started, 0, memory_order_release);
        atomic_fetch_add_explicit(&g_out.stop_generation, 1, memory_order_release);
    }
    atomic_flag_clear_explicit(&lifecycle_busy, memory_order_release);
    return FMOD_OK_T;
}
static FMOD_RESULT_T out_update(FMOD_OUTPUT_STATE_T *s) { (void)s; return FMOD_OK_T; }
static FMOD_RESULT_T out_gethandle(FMOD_OUTPUT_STATE_T *s, void **h) { (void)s; if (h) *h = (void *)(intptr_t)g_out.port; return FMOD_OK_T; }

static FMOD_RESULT_T out_close(FMOD_OUTPUT_STATE_T *s) {
    if (atomic_flag_test_and_set_explicit(&lifecycle_busy, memory_order_acquire))
        return FMOD_ERR_INTERNAL_T;
    /* A delayed close for an old instance must not stop a newer one. */
    int ok = (g_out.state && s != g_out.state) || drain_thread_stop();
    atomic_flag_clear_explicit(&lifecycle_busy, memory_order_release);
    return ok ? FMOD_OK_T : FMOD_ERR_INTERNAL_T;
}

/* The hardware play cursor, in frames, wrapped to the ring. FMOD subtracts this
 * from its own write cursor to decide how much it may safely produce. */
static FMOD_RESULT_T out_getposition(FMOD_OUTPUT_STATE_T *s, unsigned int *pcm) {
    (void)s;
#ifdef DEBUG_SOLOADER
    g_out.n_getpos++;
#endif
    /* The drain thread publishes slot * grain after wrapping the slot. */
    if (pcm) *pcm = atomic_load_explicit(&g_out.play_cursor, memory_order_relaxed);
    return FMOD_OK_T;
}

static FMOD_RESULT_T out_lock(FMOD_OUTPUT_STATE_T *s, unsigned int offset, unsigned int length,
                              void **ptr1, void **ptr2, unsigned int *len1, unsigned int *len2) {
    (void)s;
    if (!g_out.ring || !g_out.frames) return FMOD_ERR_INTERNAL_T;
#ifdef DEBUG_SOLOADER
    g_out.n_lock++;
#endif
    if (offset >= g_out.frames) offset %= g_out.frames;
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
    if (!g_out.n_read && !g_out.running) return;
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
