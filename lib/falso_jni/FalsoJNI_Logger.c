/*
 * FalsoJNI_Logger.c
 *
 * Fake Java Native Interface, providing JavaVM and JNIEnv objects.
 *
 * Copyright (C) 2022-2023 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include <stdarg.h>
#include <stdint.h>
#include <errno.h>
#include <psp2/kernel/clib.h>
#include "FalsoJNI_Logger.h"
#include "utils/logger.h"

/* Use the loader's single synchronized log and its settings. The old JNI
 * writer opened four extra aliases per message and held a second file
 * descriptor for loader.log. Keep the format string intact until use. */
/* ★ RATE LIMIT PER CALL SITE. FalsoJNI's WARN/ERROR lines are compiled into
 * the release build, and the loader writes every WARN/ERROR line to the card
 * synchronously (plus the debug console). A JNI miss the engine repeats -- an
 * unknown method or field looked up or called every frame -- therefore cost a
 * card write per occurrence. Each site logs its first 8 messages, then one in
 * 1024, which keeps every distinct problem visible in loader.log. */
#define FJNI_SITE_SLOTS 512u
static unsigned int s_fjni_site_hits[FJNI_SITE_SLOTS];

static int fjni_site_should_log(const char *file, int line, unsigned int *hits_out) {
    const unsigned int key = ((unsigned int)(uintptr_t)file * 2654435761u ^ (unsigned int)line)
                             % FJNI_SITE_SLOTS;
    const unsigned int hits = __atomic_add_fetch(&s_fjni_site_hits[key], 1u, __ATOMIC_RELAXED);
    *hits_out = hits;
    return hits <= 8u || (hits & 1023u) == 0u;
}

static void fjni_emit(int priority, const char *file, int line, const char *fn,
                      const char *fmt, va_list args) {
    if (!fmt || !log_maybe_enabled()) return;
    unsigned int hits = 0;
    if (!fjni_site_should_log(file, line, &hits)) return;
    int saved = errno;
    char msg[1024];
    msg[0] = 0;
    sceClibVsnprintf(msg, sizeof(msg), fmt, args);
    msg[sizeof(msg) - 1] = 0;
    if (hits <= 8u)
        _log_print(priority, "[JNI][%s:%d][%s] %s%s", file ? file : "?", line, fn ? fn : "?", msg,
                   hits == 8u ? " (repeats from here are logged 1 in 1024)" : "");
    else
        _log_print(priority, "[JNI][%s:%d][%s] %s (occurrence %u)", file ? file : "?", line,
                   fn ? fn : "?", msg, hits);
    errno = saved;
}

void _fjni_log_info(const char *fi, int li, const char *fn, const char *fmt, ...) {
#if FALSOJNI_DEBUGLEVEL <= FALSOJNI_DEBUG_INFO
    va_list args;
    va_start(args, fmt);
    fjni_emit(LT_INFO, fi, li, fn, fmt, args);
    va_end(args);
#endif
}

void _fjni_log_warn(const char *fi, int li, const char *fn, const char *fmt, ...) {
#if FALSOJNI_DEBUGLEVEL <= FALSOJNI_DEBUG_WARN
    va_list args;
    va_start(args, fmt);
    fjni_emit(LT_WARN, fi, li, fn, fmt, args);
    va_end(args);
#endif
}

void _fjni_log_debug(const char *fi, int li, const char *fn, const char *fmt, ...) {
#if FALSOJNI_DEBUGLEVEL <= FALSOJNI_DEBUG_ALL
    va_list args;
    va_start(args, fmt);
    fjni_emit(LT_DEBUG, fi, li, fn, fmt, args);
    va_end(args);
#endif
}

void _fjni_log_error(const char *fi, int li, const char *fn, const char *fmt, ...) {
#if FALSOJNI_DEBUGLEVEL <= FALSOJNI_DEBUG_ERROR
    va_list args;
    va_start(args, fmt);
    fjni_emit(LT_ERROR, fi, li, fn, fmt, args);
    va_end(args);
#endif
}
