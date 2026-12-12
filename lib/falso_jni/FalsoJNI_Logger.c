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
#include <errno.h>
#include <psp2/kernel/clib.h>
#include "FalsoJNI_Logger.h"
#include "utils/logger.h"

/* Use the loader's single synchronized log and its settings. The old JNI
 * writer opened four extra aliases per message and held a second file
 * descriptor for loader.log. Keep the format string intact until use. */
static void fjni_emit(int priority, const char *file, int line, const char *fn,
                      const char *fmt, va_list args) {
    if (!fmt) return;
    int saved = errno;
    char msg[1024];
    msg[0] = 0;
    sceClibVsnprintf(msg, sizeof(msg), fmt, args);
    msg[sizeof(msg) - 1] = 0;
    _log_print(priority, "[JNI][%s:%d][%s] %s", file ? file : "?", line, fn ? fn : "?", msg);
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
