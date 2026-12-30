#include "reimpl/fmod_file_io.h"
#include "utils/logger.h"
#include <kubridge/kubridge.h>
#include <stdint.h>
#include <stdatomic.h>

_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "audio I/O counters must not use hidden locks");
static atomic_uint g_installed, g_short_reads, g_recovered_full;
static atomic_uint g_cursor_corrections, g_eof_callbacks, g_error_callbacks;

typedef int (*McsmFmodReadCallback)(void *, void *, unsigned int,
                                   unsigned int *, void *);
static McsmFmodReadCallback g_native_read;

void mcsm_fmod_file_io_snapshot(unsigned values[6]) {
    values[0] = atomic_load_explicit(&g_installed, memory_order_relaxed);
    values[1] = atomic_load_explicit(&g_short_reads, memory_order_relaxed);
    values[2] = atomic_load_explicit(&g_recovered_full, memory_order_relaxed);
    values[3] = atomic_load_explicit(&g_cursor_corrections, memory_order_relaxed);
    values[4] = atomic_load_explicit(&g_eof_callbacks, memory_order_relaxed);
    values[5] = atomic_load_explicit(&g_error_callbacks, memory_order_relaxed);
}

enum {
    MCSM_FMOD_OK = 0,
    MCSM_FMOD_ERR_FILE_BAD = 13,
    MCSM_FMOD_ERR_FILE_EOF = 16
};

/* The checked native callback owns TLS attachment, the DataStream cache and
 * resource/decompression reads. Its handle is {DataStream *, uint32_t cursor}.
 * It advances that cursor by the requested count before reading, and reports
 * any successful short read as EOF. Complete positive short reads, and retain
 * the actual cursor on EOF/error, without changing the global pread contract. */
static int mcsm_fmod_read_complete(void *handle, void *buffer, unsigned int size,
                                   unsigned int *bytes_read, void *userdata) {
    if(!bytes_read)return MCSM_FMOD_ERR_FILE_BAD;
    *bytes_read=0;
    if(!handle || (!buffer && size) || !g_native_read)return MCSM_FMOD_ERR_FILE_BAD;
    uint32_t *cursor = (uint32_t *)((unsigned char *)handle + 4);
    const uint32_t start = *cursor;
    /* Native advances the cursor by its requested size BEFORE reading. Reject
     * a wrapping request before native code can use the overflowed position. */
    if(size>UINT32_MAX-start)return MCSM_FMOD_ERR_FILE_BAD;
    unsigned int done = 0;
    int result;
    do {
        unsigned int got = 0;
        const unsigned int remaining = size - done;
        void *destination = done ? (unsigned char *)buffer + done : buffer;
        result = g_native_read(handle, destination, remaining, &got, userdata);
        if (got > remaining || got > UINT32_MAX - start - done) {
            /* Do not let an invalid native result overflow the retry cursor. */
            *cursor = start + done;
            *bytes_read = done;
            atomic_fetch_add_explicit(&g_cursor_corrections, 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&g_error_callbacks, 1, memory_order_relaxed);
            return MCSM_FMOD_ERR_FILE_BAD;
        }
        /* A full native read does not touch any counters. Count only the
         * exceptional attempts where its requested cursor needed correction. */
        if (got < remaining) {
            atomic_fetch_add_explicit(&g_cursor_corrections, 1, memory_order_relaxed);
            if (got && (result == MCSM_FMOD_OK || result == MCSM_FMOD_ERR_FILE_EOF))
                atomic_fetch_add_explicit(&g_short_reads, 1, memory_order_relaxed);
        }
        done += got;
        *cursor = start + done;
        if (result != MCSM_FMOD_OK && result != MCSM_FMOD_ERR_FILE_EOF) {
            atomic_fetch_add_explicit(&g_error_callbacks, 1, memory_order_relaxed);
            break;
        }
        if (done == size) {
            if (done != got)
                atomic_fetch_add_explicit(&g_recovered_full, 1, memory_order_relaxed);
            result = MCSM_FMOD_OK;
            break;
        }
        if (!got) {
            atomic_fetch_add_explicit(&g_eof_callbacks, 1, memory_order_relaxed);
            result = MCSM_FMOD_ERR_FILE_EOF;
            break;
        }
    } while (done < size);
    *bytes_read = done;
    return result;
}

void mcsm_fmod_file_io_patch(so_module *engine) {
    if (g_native_read || !engine) return;
    const char *name = "_ZN19SoundSystemInternal12SoundFileIO210InitializeEPN4FMOD6SystemE";
    const uintptr_t init = so_symbol(engine, name);
    if (!init || (init & 3u) || !so_text_range_valid(engine,init,0x8cu) ||
        so_symbol_size(engine, name) < 0x8cu) return;

    /* Pinned engine: Initialize at 0x92e474 loads its read callback literal
     * from +0x88, then adds the ARM PC at +0x70. Original target is +0x2e4
     * (0x92e758). Patch only that literal, leaving the callback itself intact
     * and callable concurrently; no temporary unhook/re-hook trampoline. */
    const uint32_t *code = (const uint32_t *)init;
    const uintptr_t native = init + 0x2e4u;
    if (init < engine->text_base || native < init ||
        native - engine->text_base > engine->text_size ||
        engine->text_size - (native - engine->text_base) < 0xc0u) return;
    const uint32_t *read_code = (const uint32_t *)native;
    if (code[0] != 0xe92d4010u ||
        code[0x54 / 4] != 0xe59f302cu ||
        code[0x68 / 4] != 0xe08f3003u ||
        code[0x6c / 4] != 0xebf023aau ||
        code[0x88 / 4] != 0x00000274u ||
        read_code[0] != 0xe92d41f0u ||
        read_code[1] != 0xe24dd030u ||
        read_code[0x2c / 4] != 0xe5952004u ||
        read_code[0x3c / 4] != 0xe084c002u ||
        read_code[0x54 / 4] != 0xe585c004u ||
        read_code[0x84 / 4] != 0xe12fff33u ||
        read_code[0xa4 / 4] != 0xe59d3010u ||
        read_code[0xb0 / 4] != 0x83a00010u ||
        read_code[0xb4 / 4] != 0x93a00000u) {
        l_warn("AUDIOIO: native read ABI differs; keeping original callback");
        return;
    }

    g_native_read = (McsmFmodReadCallback)native;
    const uint32_t target = (uint32_t)(uintptr_t)mcsm_fmod_read_complete;
    const uint32_t relative = target - (uint32_t)(init + 0x70u);
    kuKernelCpuUnrestrictedMemcpy((void *)(init + 0x88u), &relative, sizeof(relative));
    kuKernelFlushCaches((void *)(init + 0x88u), sizeof(relative));
    atomic_store_explicit(&g_installed, 1, memory_order_relaxed);
    l_info("AUDIOIO: native FMOD reads complete short transfers and retain actual cursor");
}
