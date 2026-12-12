/*
 * Copyright (C) 2022-2024 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "utils/logger.h"
#include "utils/utils.h"
#include "utils/config.h"   /* mcsm_flag_raw -- the non-logging reader */

#include <psp2/io/fcntl.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>

#include <stdbool.h>
#include <errno.h>
#include <string.h>
#include <stdarg.h>
#include <stdatomic.h>

static SceKernelLwMutexWork _log_mutex;
static atomic_int log_state; /* 0 uninitialized, 1 creating, 2 ready */
static SceUID _log_fd = -1;

static char buffer_b[2048];
/* Only coalesce exact consecutive Android error repeats. Save errors,
 * fatal reports and explicit synchronous logging must always get through. */
static char last_android_error[sizeof(buffer_b)];
static size_t last_android_length;
static unsigned android_repeat;

/* Complete logging kill-switch: if settings/nolog.txt exists, ALL logging
 * (file + debug console) is suppressed so we can definitively rule logging out as
 * a performance factor. Checked once, lazily, under the log mutex. */
static atomic_int _log_enabled = ATOMIC_VAR_INIT(-1);
static int log_enabled_locked(void) {
    if (_log_enabled < 0) {
        /* game.txt `logging`. Read through mcsm_flag_raw(), NOT mcsm_game():
         * this runs under the log mutex, and the normal parser writes a summary
         * line through l_info -- which would re-enter the logger while it holds
         * that lock. The raw reader neither logs nor opens anything else. */
        _log_enabled = mcsm_flag_raw("game.txt", "logging", 1);
    }
    return _log_enabled;
}

/* Diagnostic flush-every-line mode: if settings/logsync.txt exists, EVERY
 * log line is flushed to disk immediately (no RAM batching). Lets us see the
 * exact pre-hang/pre-crash tail when a boot hangs (which never flushes the
 * accumulated buffer). Costs write latency, so only for debugging — not the
 * shipping default. Checked once, lazily, under the log mutex. */
static int _log_sync = -1; /* -1 unchecked, 1 sync-every-line, 0 batched */
static int log_sync_locked(void) {
    if (_log_sync < 0) {
        /* game.txt `log_sync`; raw reader for the same re-entrancy reason as above. */
        _log_sync = mcsm_flag_raw("game.txt", "log_sync", 0);
    }
    return _log_sync;
}

static void log_open_file_locked(void) {
    if (_log_fd >= 0) {
        return;
    }

    _log_fd = sceIoOpen(DATA_PATH "loader.log", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0644);
    if (_log_fd < 0) {
        _log_fd = sceIoOpen("ux0:data/loader.log", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0644);
    }
    if (_log_fd < 0) {
        _log_fd = sceIoOpen("ux0:/data/loader.log", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0644);
    }
}

/* PERF 2026-06-29: previously every l_info did a synchronous sceIoWrite to the
 * ux0 memory card from the render/sim thread. Memory-card write latency spikes
 * intermittently to tens of ms -> periodic frame dips (the gameplay stutter).
 * Batch log text into a RAM buffer and flush in bulk: one sceIoWrite per ~28KB
 * instead of per line. Important events (WARN/ERROR/FATAL) force a flush so the
 * pre-crash tail is preserved. Buffer + fd are only touched under _log_mutex. */
#define LOG_ACCUM_CAP 32768
static char _log_accum[LOG_ACCUM_CAP];
static size_t _log_accum_len = 0;

static void log_flush_locked(void) {
    size_t sent = 0;
    while (_log_fd >= 0 && sent < _log_accum_len) {
        int n = sceIoWrite(_log_fd, _log_accum + sent, _log_accum_len - sent);
        if (n <= 0) {
            sceIoClose(_log_fd);
            _log_fd = -1;
            break;
        }
        sent += (size_t)n;
    }
    _log_accum_len -= sent;
    if (sent && _log_accum_len) memmove(_log_accum, _log_accum + sent, _log_accum_len);
}

static void log_write_file_locked(const char *line, size_t n, int force_flush) {
    log_open_file_locked();
    if (_log_fd < 0 || !line) {
        return;
    }

    if (n == 0) {
        return;
    }
    if (n > LOG_ACCUM_CAP - _log_accum_len) {
        log_flush_locked();
        if (n > LOG_ACCUM_CAP - _log_accum_len) return;
    }
    sceClibMemcpy(_log_accum + _log_accum_len, line, n);
    _log_accum_len += n;

    if (force_flush || _log_accum_len >= (LOG_ACCUM_CAP - 2048)) {
        log_flush_locked();
    }
}

static int log_lock(void) {
    while (atomic_load_explicit(&log_state, memory_order_acquire) != 2) {
        int expected = 0;
        if (atomic_compare_exchange_strong(&log_state, &expected, 1)) {
            int rc = sceKernelCreateLwMutex(&_log_mutex, "log_lock", 0, 0, NULL);
            atomic_store_explicit(&log_state, rc < 0 ? 0 : 2, memory_order_release);
            if (rc < 0) return 0;
            break;
        }
        if (expected == 1) sceKernelDelayThread(50);
    }
    return sceKernelLockLwMutex(&_log_mutex, 1, NULL) >= 0;
}

void log_reset_file(void) {
    if (!log_lock()) return;
    if (_log_fd >= 0) {
        log_flush_locked();
        if (_log_fd >= 0) sceIoClose(_log_fd);
        _log_fd = -1;
    }
    _log_accum_len = 0;
    last_android_length = 0;
    android_repeat = 0;

    SceUID fd = sceIoOpen(DATA_PATH "loader.log", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0644);
    if (fd < 0) {
        fd = sceIoOpen("ux0:data/loader.log", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0644);
    }
    if (fd < 0) {
        fd = sceIoOpen("ux0:/data/loader.log", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0644);
    }
    if (fd >= 0) {
        sceIoClose(fd);
    }
    sceKernelUnlockLwMutex(&_log_mutex, 1);
}

static void log_emit_locked(int t, const char *fmt, va_list args) {
    if (!log_enabled_locked()) return;

    const char *tag = "INFO";
    switch (t) {
        case LT_DEBUG:
            tag = "DEBUG";
            break;
        case LT_INFO:
            tag = "INFO";
            break;
        case LT_WARN:
            tag = "WARN";
            break;
        case LT_ERROR:
            tag = "ERROR";
            break;
        case LT_FATAL:
            tag = "FATAL";
            break;
        case LT_SUCCESS:
            tag = "OK";
            break;
        case LT_WAIT:
            tag = "WAIT";
            break;
        default:
            return;
    }

    /* Tag strings are fixed. Format the payload only once and pass the
     * final byte count through to the buffered writer. */
    const size_t prefix = strlen(tag) + 3;
    buffer_b[0] = '[';
    memcpy(buffer_b + 1, tag, prefix - 3);
    buffer_b[prefix - 2] = ']';
    buffer_b[prefix - 1] = ' ';
    buffer_b[prefix] = 0;
    sceClibVsnprintf(buffer_b + prefix, sizeof(buffer_b) - prefix - 1, fmt, args);
    buffer_b[sizeof(buffer_b) - 2] = 0;
    size_t n = prefix + strlen(buffer_b + prefix);
    buffer_b[n++] = '\n';
    buffer_b[n] = 0;

    if (t == LT_ERROR && !strncmp(fmt, "[ALOG]", 6) && !log_sync_locked()) {
        if (last_android_length == n && !memcmp(buffer_b, last_android_error, n)) {
            /* Report early occurrences and then a count for long bursts. */
            unsigned count = ++android_repeat;
            if (count > 4 && (count & 255u)) return;
            if (count > 4) {
                int len = sceClibSnprintf(buffer_b, sizeof(buffer_b),
                    "[ERROR] [ALOG] Same Android error repeated %u times in total.\n", count);
                if (len <= 0 || (size_t)len >= sizeof(buffer_b)) return;
                n = (size_t)len;
            }
        } else {
            memcpy(last_android_error, buffer_b, n);
            last_android_length = n;
            android_repeat = 1;
        }
    } else if (t == LT_ERROR || t == LT_FATAL) {
        last_android_length = 0;
    }

    /* Flush to disk immediately only for important events; INFO/DEBUG just
     * accumulate in RAM (flushed in bulk). Skip the per-line sceClibPrintf for
     * routine logs — it goes to the kernel debug console and adds hot-path cost
     * for no benefit on a retail unit; keep it for errors. */
    const int important = (t == LT_WARN || t == LT_ERROR || t == LT_FATAL);
    if (important) {
        sceClibPrintf("%s", buffer_b);
    }
    log_write_file_locked(buffer_b, n, important || log_sync_locked());
}

int log_maybe_enabled(void) {
    return atomic_load_explicit(&_log_enabled, memory_order_relaxed) != 0;
}

void _log_print(int t, const char *fmt, ...) {
    if (!fmt || atomic_load_explicit(&_log_enabled, memory_order_relaxed) == 0) return;
    int err = errno;
    if (log_lock()) {
        va_list args;
        va_start(args, fmt);
        log_emit_locked(t, fmt, args);
        va_end(args);
        sceKernelUnlockLwMutex(&_log_mutex, 1);
    }
    /* IO wrappers log before returning failures to Android callers. */
    errno = err;
}
