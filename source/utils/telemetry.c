/* Copyright (C) 2026 Ellie J Turner. MIT; see LICENSE.
 * Boot/diagnostic messages share the logger's queue, fd and flush policy.
 * A second truncating writer used to erase startup messages and reopen the
 * same card file for every diagnostic event. */
#include "utils/telemetry.h"
#include "utils/logger.h"
#include <psp2/kernel/clib.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <limits.h>

static atomic_uint emitted;
void telemetry_reset(void) {
    atomic_store_explicit(&emitted,0,memory_order_relaxed);
    telemetry_stamp("[BOOT] telemetry reset");
}
void telemetry_stamp(const char *line) {
    if (!line || !mcsm_logging_enabled()) return;
    _log_print(LT_INFO,"%s",line);
    atomic_fetch_add_explicit(&emitted,1,memory_order_relaxed);
}
void telemetry_log_impl(const char *tag,const char *fmt,...) {
#ifdef DEBUG_SOLOADER
    if (!mcsm_logging_enabled() || !fmt) return;
    char msg[1536];
    va_list ap; va_start(ap,fmt);
    int rc=sceClibVsnprintf(msg,sizeof(msg),fmt,ap);
    va_end(ap);
    if (rc<0) return;
    _log_print(LT_INFO,"[%s] %s",tag?tag:"TRACE",msg);
    atomic_fetch_add_explicit(&emitted,1,memory_order_relaxed);
#else
    (void)tag; (void)fmt;
#endif
}
/* Historical API name: reports queued messages, not disk durability. */
int telemetry_success_count(void) {
    unsigned n=atomic_load_explicit(&emitted,memory_order_relaxed);
    return n>INT_MAX?INT_MAX:(int)n;
}
const char *telemetry_last_path(void) {
    return atomic_load_explicit(&emitted,memory_order_relaxed)?DATA_PATH "logging/loader.log":NULL;
}
