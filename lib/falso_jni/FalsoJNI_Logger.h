/*
 * FalsoJNI_Logger.h
 *
 * Fake Java Native Interface, providing JavaVM and JNIEnv objects.
 *
 * Copyright (C) 2022-2023 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#pragma clang diagnostic push
#pragma ide diagnostic ignored "bugprone-reserved-identifier"

#ifndef FALSOJNI_LOGGER_H
#define FALSOJNI_LOGGER_H

#include <stdio.h>
#include "FalsoJNI.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Gate the call site as well as the implementation. Argument preparation
 * and the cross-object variadic call otherwise survive release builds. */
#if FALSOJNI_DEBUGLEVEL <= FALSOJNI_DEBUG_ALL
#define fjni_logv_dbg(...) _fjni_log_debug(__FILE__, __LINE__, __func__, __VA_ARGS__)
#define fjni_log_dbg(fmt)   fjni_logv_dbg(fmt)
#else
#define fjni_logv_dbg(...) ((void)0)
#define fjni_log_dbg(fmt)   ((void)0)
#endif

#if FALSOJNI_DEBUGLEVEL <= FALSOJNI_DEBUG_INFO
#define fjni_logv_info(...) _fjni_log_info(__FILE__, __LINE__, __func__, __VA_ARGS__)
#define fjni_log_info(fmt)   fjni_logv_info(fmt)
#else
#define fjni_logv_info(...) ((void)0)
#define fjni_log_info(fmt)   ((void)0)
#endif

#if FALSOJNI_DEBUGLEVEL <= FALSOJNI_DEBUG_WARN
#define fjni_logv_warn(...) _fjni_log_warn(__FILE__, __LINE__, __func__, __VA_ARGS__)
#define fjni_log_warn(fmt)   fjni_logv_warn(fmt)
#else
#define fjni_logv_warn(...) ((void)0)
#define fjni_log_warn(fmt)   ((void)0)
#endif

#if FALSOJNI_DEBUGLEVEL <= FALSOJNI_DEBUG_ERROR
#define fjni_logv_err(...) _fjni_log_error(__FILE__, __LINE__, __func__, __VA_ARGS__)
#define fjni_log_err(fmt)   fjni_logv_err(fmt)
#else
#define fjni_logv_err(...) ((void)0)
#define fjni_log_err(fmt)   ((void)0)
#endif

void _fjni_log_info(const char *fi, int li, const char *fn, const char* fmt, ...);
void _fjni_log_warn(const char *fi, int li, const char *fn, const char* fmt, ...);
void _fjni_log_debug(const char *fi, int li, const char *fn, const char* fmt, ...);
void _fjni_log_error(const char *fi, int li, const char *fn, const char* fmt, ...);

#ifdef __cplusplus
};
#endif

#endif // FALSOJNI_LOGGER_H
