/*
 * Copyright (C) 2021      Andy Nguyen
 * Copyright (C) 2022      Rinnegatamante
 * Copyright (C) 2022-2024 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "reimpl/log.h"
#include "utils/logger.h"
#include <psp2/kernel/clib.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>

#define RECENT_ALOG_MAX 64
#define RECENT_ALOG_TAG_MAX 32
#define RECENT_ALOG_TEXT_MAX 224

#ifdef DEBUG_SOLOADER
typedef struct RecentAlog {
    int prio;
    char tag[RECENT_ALOG_TAG_MAX];
    char text[RECENT_ALOG_TEXT_MAX];
} RecentAlog;

static RecentAlog g_recent_alog[RECENT_ALOG_MAX];
static atomic_flag g_recent_guard = ATOMIC_FLAG_INIT;
static unsigned g_recent_alog_head, g_recent_alog_count;

static const char *prio_name(int prio) {
    switch (prio) {
        case ANDROID_LOG_VERBOSE: return "V";
        case ANDROID_LOG_DEBUG: return "D";
        case ANDROID_LOG_INFO: return "I";
        case ANDROID_LOG_WARN: return "W";
        case ANDROID_LOG_ERROR: return "E";
        case ANDROID_LOG_FATAL: return "F";
        default: return "?";
    }
}

static void alog_copy(char *dest, size_t cap, const char *s) {
    size_t n = sceClibStrnlen(s, cap - 1);
    memcpy(dest, s, n);
    dest[n] = 0;
}

static void alog_store(int prio, const char *tag, const char *text) {
    /* The watchdog reads this short history from a different thread. Drop
     * the optional history entry on contention, never stall the game. */
    if (atomic_flag_test_and_set_explicit(&g_recent_guard, memory_order_acquire)) return;
    RecentAlog *e = &g_recent_alog[g_recent_alog_head++ % RECENT_ALOG_MAX];
    e->prio = prio;
    alog_copy(e->tag, sizeof(e->tag), tag);
    alog_copy(e->text, sizeof(e->text), text);
    if (g_recent_alog_count < RECENT_ALOG_MAX) ++g_recent_alog_count;
    atomic_flag_clear_explicit(&g_recent_guard, memory_order_release);
}

static int should_suppress_alog_print(int prio, const char *tag, const char *text) {
    return prio <= ANDROID_LOG_INFO &&
           tag && text &&
           strncmp(tag, "SDL/APP", 7) == 0 &&
           strncmp(text, "Found file:", 11) == 0;
}

static void print_common(int prio, const char *tag, const char *text) {
    if (!tag) tag = "(null)";
    if (!text) text = "(null)";
    if (!should_suppress_alog_print(prio, tag, text)) {
        switch (prio) {
            case ANDROID_LOG_INFO:
                l_info("[ALOG][%s] %s", tag, text);
                break;
            case ANDROID_LOG_WARN:
                l_warn("[ALOG][%s] %s", tag, text);
                break;
            case ANDROID_LOG_ERROR:
                l_error("[ALOG][%s] %s", tag, text);
                break;
            case ANDROID_LOG_FATAL:
                l_fatal("[ALOG][%s] %s", tag, text);
                break;
            case ANDROID_LOG_UNKNOWN:
            case ANDROID_LOG_DEFAULT:
            case ANDROID_LOG_VERBOSE:
            case ANDROID_LOG_DEBUG:
            case ANDROID_LOG_SILENT:
            default:
                l_debug("[ALOG][%s] %s", tag, text);
                break;
        }
    }
    alog_store(prio, tag, text);
}
#else
static int alog_is_important(int prio) {
    return prio == ANDROID_LOG_ERROR || prio == ANDROID_LOG_FATAL;
}

static void print_common(int prio, const char *tag, const char *text) {
    if (!tag) tag = "(null)";
    if (!text) text = "(null)";
    if (prio == ANDROID_LOG_FATAL) {
        l_fatal("[ALOG][%s] %s", tag, text);
    } else if (prio == ANDROID_LOG_ERROR) {
        l_error("[ALOG][%s] %s", tag, text);
    }
}
#endif

int __android_log_write(int prio, const char* tag, const char* text) {
#ifndef DEBUG_SOLOADER
    if (!alog_is_important(prio)) {
        return 0;
    }
#endif
    print_common(prio, tag, text);
    return 0;
}

int __android_log_print(int prio, const char* tag, const char* fmt, ...) {
    if (!fmt) return -1;
#ifndef DEBUG_SOLOADER
    if (!alog_is_important(prio) || !log_maybe_enabled()) {
        return 0;
    }
#endif
    va_list list;
    char text[1024];

    va_start(list, fmt);
    sceClibVsnprintf(text, sizeof(text), fmt, list);
    va_end(list);

    print_common(prio, tag, text);

    return 0;
}

int __android_log_vprint(int prio, const char* tag, const char* fmt, va_list ap) {
    if (!fmt) return -1;
#ifndef DEBUG_SOLOADER
    if (!alog_is_important(prio) || !log_maybe_enabled()) {
        return 0;
    }
#endif
    char text[1024];

    sceClibVsnprintf(text, sizeof(text), fmt, ap);

    print_common(prio, tag, text);

    return 0;
}

void android_log_dump_recent(char *out, size_t out_size) {
    if (!out || out_size == 0) {
        return;
    }
    out[0] = '\0';

#ifndef DEBUG_SOLOADER
    sceClibSnprintf(out, out_size, "none");
    return;
#else
    if (atomic_flag_test_and_set_explicit(&g_recent_guard, memory_order_acquire)) {
        sceClibSnprintf(out, out_size, "busy");
        return;
    }
    unsigned count = g_recent_alog_count, head = g_recent_alog_head;
    if (!count) sceClibSnprintf(out, out_size, "none");

    unsigned written = 0;
    for (unsigned i = 0; i < count; ++i) {
        unsigned idx = (head + RECENT_ALOG_MAX - count + i) % RECENT_ALOG_MAX;
        RecentAlog *e = &g_recent_alog[idx];
        int n = sceClibSnprintf(
            out + written,
            (written < out_size) ? (out_size - written) : 0,
            "%s[%s][%s] %s",
            (i == 0) ? "" : "\n",
            prio_name(e->prio),
            e->tag,
            e->text);
        if (n <= 0) {
            break;
        }
        written += (unsigned)n;
        if (written + 1 >= out_size) {
            break;
        }
    }
    atomic_flag_clear_explicit(&g_recent_guard, memory_order_release);
#endif
}

void __android_log_assert(const char* cond, const char* tag, const char* fmt, ...) {
    if (fmt) {
        va_list list;
        char text[1024];

        va_start(list, fmt);
        sceClibVsnprintf(text, sizeof(text), fmt, list);
        va_end(list);

        l_fatal("[ALOG][ASSERT] %s", text);
    } else {
        if (cond) {
            l_fatal("[ALOG][ASSERT] Assertion failed: %s", cond);
        } else {
            l_fatal("[ALOG][ASSERT] Unspecified assertion failed");
        }
    }

    abort();
}
