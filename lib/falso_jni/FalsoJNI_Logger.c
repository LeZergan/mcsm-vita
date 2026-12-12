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
/* ★ RATE LIMIT PER DISTINCT MESSAGE. FalsoJNI's WARN/ERROR lines are compiled
 * into the release build, and the loader writes every WARN/ERROR line to the card
 * synchronously (plus the debug console). A JNI miss the engine repeats -- an
 * unknown method or field looked up or called every frame -- therefore cost a
 * card write per occurrence. Each distinct message (call site plus formatted
 * text, so two different missing methods from the same lookup site count
 * separately) logs its first 8 occurrences, then one in 1024. Formatting first is
 * cheap next to the card write it saves. DEBUG/INFO lines only exist in verbose
 * JNI builds (FALSOJNI_DEBUGLEVEL < 2) whose point is the full trace, and they are
 * not written synchronously, so they are never limited.
 *
 * A message carrying a value that changes every time (a pointer, a counter) would
 * never repeat as the same text, so each call site also has a ceiling: after 256
 * lines from one site, only every 1024th message from it is written. A hash
 * collision merges two counters, which at worst limits one of them early. */
#define FJNI_MSG_SLOTS  1024u
#define FJNI_SITE_SLOTS 512u
#define FJNI_SITE_CEILING 256u
static unsigned int s_fjni_msg_hits[FJNI_MSG_SLOTS];
static unsigned int s_fjni_site_hits[FJNI_SITE_SLOTS];

static unsigned int fjni_bump(unsigned int *slots, unsigned int nslots, uint32_t h) {
    return __atomic_add_fetch(&slots[h % nslots], 1u, __ATOMIC_RELAXED);
}

static void fjni_emit(int priority, const char *file, int line, const char *fn,
                      const char *fmt, va_list args) {
    if (!fmt || !log_maybe_enabled()) return;
    int saved = errno;
    char msg[1024];
    msg[0] = 0;
    sceClibVsnprintf(msg, sizeof(msg), fmt, args);
    msg[sizeof(msg) - 1] = 0;
    unsigned int hits = 1u;
    if (priority >= LT_WARN) {
        uint32_t h = 2166136261u;
        h = (h ^ (uint32_t)(uintptr_t)file) * 16777619u;
        h = (h ^ (uint32_t)line) * 16777619u;
        const unsigned int site = fjni_bump(s_fjni_site_hits, FJNI_SITE_SLOTS, h);
        for (const unsigned char *p = (const unsigned char *)msg; *p; ++p) {
            h = (h ^ *p) * 16777619u;
        }
        hits = fjni_bump(s_fjni_msg_hits, FJNI_MSG_SLOTS, h);
        const int fresh = hits <= 8u && site <= FJNI_SITE_CEILING;
        if (!fresh && (hits & 1023u) != 0u && (site & 1023u) != 0u) {
            errno = saved;
            return;
        }
    }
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
