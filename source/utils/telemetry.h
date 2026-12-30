/*
 * Copyright (C) 2026 Ellie J Turner
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#ifndef SOLOADER_TELEMETRY_H
#define SOLOADER_TELEMETRY_H

#ifdef __cplusplus
extern "C" {
#endif

void telemetry_reset(void);

/* Minimal build identity when the logging directory enables diagnostics. */
void telemetry_stamp(const char *line);

void telemetry_log_impl(const char *tag, const char *fmt, ...)
                        __attribute__((format(printf, 2, 3)));

#ifdef DEBUG_SOLOADER
#define telemetry_log(...) telemetry_log_impl(__VA_ARGS__)
#else
/* Keep compiler format checking, but erase the call and all argument evaluation
 * from the production object. An out-of-line early-return stub still costs a BL
 * (and can evaluate expensive arguments) without LTO. */
#define telemetry_log(...) \
    do { if (0) telemetry_log_impl(__VA_ARGS__); } while (0)
#endif
int telemetry_success_count(void);
const char *telemetry_last_path(void);

#ifdef __cplusplus
};
#endif

#endif // SOLOADER_TELEMETRY_H
