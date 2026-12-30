/*
 * Copyright (C) 2021      Andy Nguyen
 * Copyright (C) 2022      Rinnegatamante
 * Copyright (C) 2022-2023 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "reimpl/mem.h"
#include "reimpl/io.h"
#include "reimpl/sys.h"
#include "utils/logger.h"
#include "utils/small_blocks.h"
#include "utils/perf_trace.h"

#include <string.h>
#include <malloc.h>
#include <errno.h>
#include <stdint.h>
#include <stdatomic.h>
#include <unistd.h>
#include <psp2/kernel/clib.h>

extern void __real_free(void *ptr);
#define MMAP_MAX_BYTES (24 * 1024 * 1024)
typedef struct { void *base; size_t length; } Mapping;
static Mapping mappings[128];
static atomic_flag mapping_lock=ATOMIC_FLAG_INIT;
static void map_lock(void) {
    while (atomic_flag_test_and_set_explicit(&mapping_lock,memory_order_acquire)) {}
}
static void map_unlock(void) { atomic_flag_clear_explicit(&mapping_lock,memory_order_release); }

/* Allocation accounting was permanently disabled. Keep libc semantics and
 * failure-only staging recovery without a dead million-entry tracing table. */
void *malloc_soloader(size_t size) {
    void *ptr=mcsm_small_alloc(size);
    if (ptr) return ptr;
    ptr=malloc(size);
    if (!ptr && size && mcsm_reclaim_idle_staging()) {
        ptr=malloc(size);
        if (ptr) mcsm_perf_buffer_event(PERF_VB_HEAP_RECOVERED);
    }
    return ptr;
}
void *calloc_soloader(size_t count, size_t size) {
    if (size && count>SIZE_MAX/size) {errno=ENOMEM;return NULL;}
    void *ptr=mcsm_small_alloc(count*size);
    if (ptr) return memset(ptr,0,count*size);
    ptr=calloc(count,size);
    if (!ptr && count && size && mcsm_reclaim_idle_staging()) {
        ptr=calloc(count,size);
        if (ptr) mcsm_perf_buffer_event(PERF_VB_HEAP_RECOVERED);
    }
    return ptr;
}
void *realloc_soloader(void *ptr, size_t size) {
    if (!ptr) return malloc_soloader(size);
    const size_t room=mcsm_small_size(ptr);
    if (room) {
        if (!size) { (void)mcsm_small_free(ptr); return NULL; }
        if (size<=room && (size>room/2u || room<=64u)) return ptr;
        void *moved=malloc_soloader(size);
        if (!moved) return NULL;
        memcpy(moved,ptr,size<room?size:room);
        (void)mcsm_small_free(ptr);
        return moved;
    }
    void *result=realloc(ptr,size);
    /* realloc(ptr,0) may free ptr and return NULL: never retry that pointer. */
    if (!result && size && mcsm_reclaim_idle_staging()) {
        result=realloc(ptr,size);
        if (result) mcsm_perf_buffer_event(PERF_VB_HEAP_RECOVERED);
    }
    return result;
}
void *valloc_soloader(size_t size) {
    void *ptr=valloc(size);
    if (!ptr && size && mcsm_reclaim_idle_staging()) {
        ptr=valloc(size);
        if (ptr) mcsm_perf_buffer_event(PERF_VB_HEAP_RECOVERED);
    }
    return ptr;
}
void free_soloader(void *ptr) { if (!mcsm_small_free(ptr)) __real_free(ptr); }
/* Loader and library code may be handed a block the game allocated. */
void __wrap_free(void *ptr) { free_soloader(ptr); }

void *memalign_soloader(size_t alignment, size_t size) {
    if (alignment <= 16 && alignment >= sizeof(void *) && !(alignment & (alignment - 1u))) {
        void *small = size ? mcsm_small_alloc(size) : NULL;
        if (small) return small;
    }
    void *ptr = memalign(alignment, size);
    /* AndroidHeap::AllocAligned (including native operator new[]) retries a
     * failed allocation, then returns NULL to callers that may dereference it.
     * Give unused loader staging back before accepting that failure. Successful
     * allocations never enter the cache or inspect its metadata. Invalid/zero
     * requests keep libc's behavior, and a recovery makes only one retry. */
    if (!ptr && size && alignment >= sizeof(void *) &&
        !(alignment & (alignment - 1u))) {
        const int failure_errno = errno;
        if (mcsm_reclaim_idle_staging()) {
            ptr = memalign(alignment, size);
            if (ptr) mcsm_perf_buffer_event(PERF_VB_HEAP_RECOVERED);
        } else {
            errno = failure_errno;
        }
    }
    return ptr;
}

void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offs) {
    l_warn("mmap(%p, %i, %i, %i, %i, %li)", addr, length, prot, flags, fd, offs);

    if (length == 0) {
        errno = EINVAL;
        return MAP_FAILED;
    }

    // Prevent giant upfront allocations that can starve nativeInit.
    if (length > MMAP_MAX_BYTES) {
        l_warn("mmap denied: requested %u bytes (limit %u).", (unsigned)length, (unsigned)MMAP_MAX_BYTES);
        errno = ENOMEM;
        return MAP_FAILED;
    }

    /* Bionic MAP_ANONYMOUS is 0x20. Its fd is ignored, including valid fds.
     * File-backed mappings must not silently become zero-filled allocations. */
    if (!(flags & 0x20) && fd < 0) { errno=EBADF; return MAP_FAILED; }
    if (!(flags & 0x20) && (offs < 0 || ((uint64_t)offs & 4095u))) {
        errno=EINVAL; return MAP_FAILED;
    }
    /* Return Android page alignment, rather than an arbitrary malloc address. */
    void *ret = memalign_soloader(4096, length);
    if (!ret) {
        errno = ENOMEM;
        return MAP_FAILED;
    }

    if (!(flags & 0x20)) {
        const uint64_t offset_max = sizeof(off_t) == sizeof(int64_t) ?
            (uint64_t)INT64_MAX : (uint64_t)INT32_MAX;
        if (offs < 0 || (uint64_t)offs > offset_max - (length - 1)) {
            free_soloader(ret);
            errno = EINVAL;
            return MAP_FAILED;
        }
        /* Mapping must leave the shared descriptor position alone. Positioned
         * reads also avoid three seeks and their locks for each mapped asset.
         * A short read is not EOF: finish the range before zeroing an EOF tail. */
        size_t done = 0;
        while (done < length) {
            const ssize_t r = pread_soloader(fd, (uint8_t *)ret + done,
                                            length - done, offs + (off_t)done);
            if (r < 0) {
                if (errno == EINTR) continue;
                const int saved_errno = errno;
                free_soloader(ret);
                errno = saved_errno;
                return MAP_FAILED;
            }
            if (r == 0) break;
            if ((size_t)r>length-done) {
                free_soloader(ret);errno=EIO;return MAP_FAILED;
            }
            done += (size_t)r;
        }
        if (done < length) {
            memset((uint8_t *)ret + done, 0, length - done);
        }
    } else {
        memset(ret, 0, length);
    }

    /* munmap must not free arbitrary pointers or an entire live mapping when
     * the caller requests a partial range. Metadata allocation is bounded. */
    map_lock();
    unsigned slot=0;
    while (slot<128 && mappings[slot].base) ++slot;
    if (slot<128) mappings[slot]=(Mapping){ret,length};
    map_unlock();
    if (slot==128) { free_soloader(ret); errno=ENOMEM; return MAP_FAILED; }
    return ret;
}

void *mmap2_soloader(void *addr,size_t length,int prot,int flags,int fd,unsigned pages) {
    /* __mmap2's final argument uses 4096-byte pages, not mmap's byte offsets.
     * Check before converting to the SDK's signed off_t. */
    const uint64_t bytes=(uint64_t)pages*4096u;
    const uint64_t limit=sizeof(off_t)==8?(uint64_t)INT64_MAX:(uint64_t)INT32_MAX;
    if (!(flags & 0x20) && bytes>limit) { errno=EOVERFLOW; return MAP_FAILED; }
    return mmap(addr,length,prot,flags,fd,(flags & 0x20)?0:(off_t)bytes);
}

int munmap(void *addr, size_t length) {
    if (!addr || addr==MAP_FAILED || !length || ((uintptr_t)addr & 4095u)) {
        errno=EINVAL; return -1;
    }
    map_lock();
    unsigned slot=0;
    while (slot<128 && mappings[slot].base!=addr) ++slot;
    if (slot==128 || length>MMAP_MAX_BYTES ||
        (length+4095u)/4096u>(mappings[slot].length+4095u)/4096u) { map_unlock(); errno=EINVAL; return -1; }
    /* Heap-backed mappings cannot release a partial page range. Retain all
     * storage and report this explicitly instead of freeing surviving pages. */
    if (length<mappings[slot].length &&
        (length+4095u)/4096u < (mappings[slot].length+4095u)/4096u) {
        map_unlock(); errno=ENOTSUP; return -1;
    }
    mappings[slot]=(Mapping){0};
    map_unlock();
    free_soloader(addr);
    return 0;
}

void mem_stats_snapshot(char *out, size_t out_size) {
    if (out && out_size) sceClibSnprintf(out,out_size,"allocation_tracking=off");
}
