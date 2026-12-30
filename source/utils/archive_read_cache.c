/* Loose archives need the same small-read coalescing as mounted OBB slices.
 * Bounded, read-only VFDs own fd lifetime through completion. Cache identity
 * uses slot AND generation, never the recyclable native fd. Pages are clipped
 * to the archive slice. Contention, large reads, short fills and errors retain
 * exact demand pread semantics. No worker, heap allocation or cursor change. */
#include "archive_read_cache.h"
#include "logger.h"
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

#define PAGE_BYTES 4096u
#define PAGE_COUNT 64u
typedef struct {
    atomic_uint locked;
    unsigned slot, generation, offset, size;
    unsigned char bytes[PAGE_BYTES] __attribute__((aligned(16)));
} ArchivePage;
static ArchivePage pages[PAGE_COUNT];
static atomic_uint hits, fills, avoided_bytes, bypass;
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "archive pages must not allocate locks");

static void event(atomic_uint *counter, unsigned value) {
#ifdef DEBUG_SOLOADER
    if (mcsm_logging_enabled()) atomic_fetch_add_explicit(counter,value,memory_order_relaxed);
#else
    (void)counter; (void)value;
#endif
}
ssize_t mcsm_archive_pread(int fd, unsigned slot, unsigned generation,
                          off_t base, off_t length, void *buffer,
                          size_t count, off_t offset) {
    if (!count) return 0;
    if (!buffer) { errno=EFAULT; return -1; }
    if (offset<base || base<0 || length<0 ||
        (uint64_t)(offset-base)>(uint64_t)length) { errno=EINVAL; return -1; }
    uint64_t remaining=(uint64_t)length-(uint64_t)(offset-base);
    if (count>remaining) count=(size_t)remaining;
    if (!count) return 0;
    unsigned at=(unsigned)offset & ~(PAGE_BYTES-1u);
    if ((uint64_t)at<(uint64_t)base) at=(unsigned)base;
    unsigned within=(unsigned)offset-at;
    if (count<=1024u && count<=PAGE_BYTES-within) {
        unsigned index=((at/PAGE_BYTES)*0x9e3779b1u ^ slot*17u ^ generation*31u)&(PAGE_COUNT-1u);
        ArchivePage *p=&pages[index]; unsigned idle=0;
        if (atomic_compare_exchange_strong_explicit(&p->locked,&idle,1,
                memory_order_acquire,memory_order_relaxed)) {
            int ready=p->size && p->slot==slot && p->generation==generation &&
                p->offset==at && within<=p->size && count<=p->size-within;
            if (ready) event(&hits,1);
            else if (fd >= 0) {
                size_t want=(uint64_t)base+(uint64_t)length-at;
                if (want>PAGE_BYTES) want=PAGE_BYTES;
                p->size=0;
                ssize_t got=pread(fd,p->bytes,want,(off_t)at);
                event(&fills,1);
                if (got>0 && (size_t)got<=want) {
                    p->slot=slot; p->generation=generation; p->offset=at; p->size=(unsigned)got;
                    ready=within<=p->size && count<=p->size-within;
                }
            }
            if (ready) memcpy(buffer,p->bytes+within,count);
            atomic_store_explicit(&p->locked,0,memory_order_release);
            if (ready) { event(&avoided_bytes,(unsigned)count); return (ssize_t)count; }
        }
    }
    /* A trimmed archive fd may still have resident bytes. Cold readers probe
     * with fd=-1 before reopening it; a miss does no IO and evicts no page. */
    if (fd < 0) { errno=EAGAIN; return -1; }
    event(&bypass,1);
    return pread(fd,buffer,count,offset);
}
void mcsm_archive_read_snapshot(unsigned values[4]) {
    atomic_uint *fields[]={&hits,&fills,&avoided_bytes,&bypass};
    for (unsigned i=0;i<4;++i) values[i]=atomic_load_explicit(fields[i],memory_order_relaxed);
}
