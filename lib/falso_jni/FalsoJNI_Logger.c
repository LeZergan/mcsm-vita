/*
 * FalsoJNI_Logger.c
 * Fake Java Native Interface, providing JavaVM and JNIEnv objects.
 * Copyright (C) 2022-2023 Volodymyr Atamanenko
 * Distributed under the MIT license; see LICENSE.
 */
#include <stdarg.h>
#include <stdio.h>
#include "FalsoJNI_Logger.h"
#include "FalsoJNI.h"
#include "utils/logger.h"

/* Share the loader's opt-in, buffer, lock and destination. Separate JNI file
 * handles used to bypass the switch and duplicate output across data roots. */
static void fjni_log(int level, const char *fi, int li, const char *fn,
                     const char *fmt, va_list args) {
    if (!mcsm_logging_enabled()) return;
    char message[1536];
    vsnprintf(message, sizeof(message), fmt, args);
    _log_print(level, "[JNI][%s:%d][%s] %s", fi, li, fn, message);
}
#define FJNI_EMIT(threshold, level) do { \
    if (FALSOJNI_DEBUGLEVEL <= (threshold) && mcsm_logging_enabled()) { \
        va_list args; va_start(args, fmt); \
        fjni_log((level), fi, li, fn, fmt, args); \
        va_end(args); \
    } \
} while (0)

void _fjni_log_info(const char *fi, int li, const char *fn, const char *fmt, ...) {
    FJNI_EMIT(FALSOJNI_DEBUG_INFO, LT_INFO);
}
void _fjni_log_warn(const char *fi, int li, const char *fn, const char *fmt, ...) {
    FJNI_EMIT(FALSOJNI_DEBUG_WARN, LT_WARN);
}
void _fjni_log_debug(const char *fi, int li, const char *fn, const char *fmt, ...) {
    FJNI_EMIT(FALSOJNI_DEBUG_ALL, LT_DEBUG);
}
void _fjni_log_error(const char *fi, int li, const char *fn, const char *fmt, ...) {
    FJNI_EMIT(FALSOJNI_DEBUG_ERROR, LT_ERROR);
}
