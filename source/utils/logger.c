/* Copyright (C) 2022-2024 Volodymyr Atamanenko. MIT; see LICENSE.
 * Optional logging: no directory creation, allocations, or worker when disabled.
 * Producers only format and queue. The worker owns card IO; short writes retain
 * their unwritten tail. Errors/fatal events explicitly drain the queue. */
#include "utils/logger.h"
#include "utils/utils.h"
#ifdef __vita__
#include <psp2/kernel/processmgr.h>
#endif
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#define LOG_CAP 32768u
#define LOG_LINE 2048u
static SceKernelLwMutexWork queue_lock, io_lock;
static atomic_int diagnostics_enabled, asynchronous;
static atomic_bool worker_attempted;
static SceUID log_fd = -1;
static char *queued, *pending;
static unsigned queued_bytes, pending_bytes, pending_offset, dropped;

void mcsm_logging_init(void) {
    SceIoStat st;
    int enabled = sceIoGetstat(DATA_PATH "logging", &st) >= 0 && SCE_S_ISDIR(st.st_mode);
    if (enabled) {
        queued=malloc(2u*LOG_CAP);
        if (!queued) enabled=0;
        else pending=queued+LOG_CAP;
    }
    /* Initialization runs once, before every other loader/engine worker. */
    if (enabled && sceKernelCreateLwMutex(&queue_lock,"log_queue",0,0,NULL) < 0) enabled=0;
    if (enabled && sceKernelCreateLwMutex(&io_lock,"log_io",0,0,NULL) < 0) {
        sceKernelDeleteLwMutex(&queue_lock); enabled=0;
    }
    if (!enabled) { free(queued); queued=pending=NULL; }
    atomic_store_explicit(&diagnostics_enabled,enabled,memory_order_release);
}
int mcsm_logging_enabled(void) {
    return atomic_load_explicit(&diagnostics_enabled,memory_order_relaxed);
}

void mcsm_logging_flush(void) {
    if (!mcsm_logging_enabled()) return;
    /* Lock order is always IO -> queue. Producers release queue before flushing.
     * Keep IO outside queue_lock so slow cards do not stall routine producers. */
    sceKernelLockLwMutex(&io_lock,1,NULL);
    for (unsigned pass=0;pass<2;++pass) {
        if (pending_offset==pending_bytes) {
            sceKernelLockLwMutex(&queue_lock,1,NULL);
            pending_bytes=queued_bytes; pending_offset=0;
            sceClibMemcpy(pending,queued,queued_bytes); queued_bytes=0;
            sceKernelUnlockLwMutex(&queue_lock,1);
        }
        if (!pending_bytes) break;
        if (log_fd<0) log_fd=sceIoOpen(DATA_PATH "logging/loader.log",SCE_O_WRONLY|SCE_O_CREAT|SCE_O_APPEND,0644);
        if (log_fd<0) break;
        while (pending_offset<pending_bytes) {
            int rc=sceIoWrite(log_fd,pending+pending_offset,pending_bytes-pending_offset);
            if (rc<=0) {
                /* Retry remaining bytes on the next tick using a fresh fd.
                 * APPEND prevents a reopened handle overwriting history. */
                sceIoClose(log_fd); log_fd=-1; break;
            }
            pending_offset+=(unsigned)rc;
        }
        if (pending_offset<pending_bytes) break;
    }
    sceKernelUnlockLwMutex(&io_lock,1);
}

/* Startup-only reset precedes start() and every writer. */
void log_reset_file(void) {
    if (!mcsm_logging_enabled()) return;
    SceUID fd=sceIoOpen(DATA_PATH "logging/loader.log",SCE_O_WRONLY|SCE_O_CREAT|SCE_O_TRUNC,0644);
    if (fd>=0) sceIoClose(fd);
}

static int log_worker(SceSize args,void *argp) {
    (void)args; (void)argp;
    for (;;) {
        sceKernelDelayThread(250000);
        mcsm_logging_flush();
    }
    return 0;
}
void mcsm_logging_start(void) {
    if (!mcsm_logging_enabled()) return;
    bool expected=false;
    if (!atomic_compare_exchange_strong_explicit(&worker_attempted,&expected,true,
            memory_order_relaxed,memory_order_relaxed)) return;
    SceUID tid=sceKernelCreateThread("mcsm_log_flush",log_worker,0x10000100,0x10000,0,0,NULL);
    if (tid>=0) {
        atomic_store_explicit(&asynchronous,1,memory_order_release);
        if (sceKernelStartThread(tid,0,NULL)>=0) return;
        atomic_store_explicit(&asynchronous,0,memory_order_release);
        sceKernelDeleteThread(tid);
    }
    l_error("LOG: background writer unavailable; using synchronous fallback");
}

void _log_print(int t,const char *fmt,...) {
    if (!mcsm_logging_enabled() || !fmt || (unsigned)t>LT_WAIT) return;
    static const char *const tags[]={"DEBUG","INFO","WARN","ERROR","FATAL","OK","WAIT"};
    char line[LOG_LINE];
    int prefix=sceClibSnprintf(line,sizeof(line),"[%s] ",tags[t]);
    if (prefix<0 || (unsigned)prefix>=sizeof(line)-2) return;
    va_list ap; va_start(ap,fmt);
    /* The return value is the formatted byte count. Use the already-linked
     * C formatter consistently with the performance reporter: some emulator
     * SceClibVsnprintf implementations return success(0) after writing text,
     * which would otherwise discard every message body from the queue. */
    int rc=vsnprintf(line+prefix,sizeof(line)-(unsigned)prefix-1,fmt,ap);
    va_end(ap);
    if (rc<0) return;
    unsigned n=(unsigned)prefix+(unsigned)rc;
    if (n>sizeof(line)-2) n=sizeof(line)-2;
#ifdef __vita__
    /* Milliseconds since the start, so a log shows where a slow load spent its time. */
    if (n<sizeof(line)-16) {
        int at=sceClibSnprintf(line+n,14," @%u",(unsigned)(sceKernelGetProcessTimeWide()/1000u));
        if (at>0 && at<14) n+=(unsigned)at;
    }
#endif
    line[n++]='\n'; line[n]=0;

    sceKernelLockLwMutex(&queue_lock,1,NULL);
    if (dropped && LOG_CAP-queued_bytes>=128u+n) {
        int count=sceClibSnprintf(queued+queued_bytes,LOG_CAP-queued_bytes,
            "[WARN] LOG: %u lines dropped while output queue was full\n",dropped);
        if (count>0 && (unsigned)count<LOG_CAP-queued_bytes) { queued_bytes+=(unsigned)count; dropped=0; }
    }
    /* Keep a slot for a crash message even if routine traffic filled the queue.
     * If IO is failing and repeated errors exhaust it, evict complete oldest
     * queued lines rather than dropping the newest error/fatal tail. */
    const int critical=t==LT_ERROR || t==LT_FATAL;
    if (critical && n>LOG_CAP-queued_bytes) {
        unsigned remove=0;
        while (remove<queued_bytes && n>LOG_CAP-queued_bytes+remove) {
            while (remove<queued_bytes && queued[remove++]!='\n') {}
            if (dropped!=~0u) ++dropped;
        }
        sceClibMemmove(queued,queued+remove,queued_bytes-remove); queued_bytes-=remove;
    }
    const unsigned limit=critical?LOG_CAP:LOG_CAP-LOG_LINE;
    if (queued_bytes<=limit && n<=limit-queued_bytes) { sceClibMemcpy(queued+queued_bytes,line,n); queued_bytes+=n; }
    else if (dropped!=~0u) ++dropped;
    sceKernelUnlockLwMutex(&queue_lock,1);
    if (t==LT_ERROR || t==LT_FATAL) sceClibPrintf("%s",line);
    if (t==LT_ERROR || t==LT_FATAL || !atomic_load_explicit(&asynchronous,memory_order_acquire))
        mcsm_logging_flush();
}
