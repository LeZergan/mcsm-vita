#include "utils/perf_trace.h"
/* r172: one append-only program cache under mcsm/cache. Existing loose caches
 * remain read fallbacks; no bulk move or deletion, and shader bytes/keys match. */
#include "utils/program_cache.h"
#include "utils/program_writer.h"
#include "utils/logger.h"
#include "utils/lifecycle.h"
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

#define CACHE_MAGIC 0x3143504Du /* MPC1, little endian */
#define RECORD_MAGIC 0x3152434Du /* MCR1 */
#define RECORD_END 0x454E4F44u /* DONE */
#define CACHE_SLOTS 8192u
#define MAX_BINARY (1024u * 1024u)
#define MAX_CACHE (256u * 1024u * 1024u)
#define RESIDENT_LIMIT (4u * 1024u * 1024u)
#define RESIDENT_GROWTH (256u * 1024u)

/* Retain payload metadata for RAM hits and direct disk fallback. */
typedef struct { uint64_t key; uint32_t offset,format,size,checksum; } CacheEntry;
static CacheEntry *entries;
static SceUID cache_fd = -1;
static uint32_t cache_end;
static int initialized;
static int writable;
static int created_cache;
typedef struct { uint64_t key; uint32_t offset; } StarterEntry;
static unsigned char *starter_blob;
static StarterEntry *starter_index;
static unsigned starter_count;
static atomic_uint starter_hits, starter_published;
static const char *loose_directory;
/* A bounded prefix in ordinary CPU RAM, never CDRAM. The supplied 710 KiB
 * cache fits completely. Larger caches retain the same disk fallback. */
static unsigned char *resident;
static uint32_t resident_size, resident_capacity, indexed_records;
static int last_io_error;
/* Index/RAM publication remains GL-owner-only. Startup/fallback appends use
 * this fd/epoch; the normal async writer appends through its private descriptor.
 * Background sync never modifies the index or resident bytes. */
static atomic_int flush_fd = ATOMIC_VAR_INIT(-1);
static atomic_uint dirty_epoch, flushed_epoch, append_count, duplicate_count;
static atomic_uint flush_count, flush_failed, flush_error, repaired_tails;
/* Only cache IO failure enters this gate. Ordinary render reads/appends stay
 * lock-free; cache worker and descriptor replacement must not share a stale fd. */
static atomic_uint fd_gate, reopened, reopen_failed;
static int cache_ready;
static uint32_t committed_tail;
/* Private writer descriptor/append cursor. Only the IO consumer touches these
 * after startup; GL reads/reopens never close its descriptor. */
static SceUID writer_fd=-1;
static uint32_t writer_end,writer_tail;
static int writer_error,writer_broken,writer_dirty;
static int writer_failed; /* GL-owner-only: stop copying into a failed cache. */
typedef struct { uint64_t key; uint32_t when; } LegacyMiss;
static LegacyMiss legacy_misses[256];
static int legacy_absent;

static unsigned legacy_miss_slot(uint64_t key) {
    uint32_t h=(uint32_t)key^(uint32_t)(key>>32);h^=h>>16;return h&255u;
}
static int legacy_missed(uint64_t key) {
    LegacyMiss *m=&legacy_misses[legacy_miss_slot(key)];
    return m->key==key && (uint32_t)((uint32_t)sceKernelGetSystemTimeWide()-m->when)<250000u;
}
static void legacy_miss_forget(uint64_t key) {
    LegacyMiss *m=&legacy_misses[legacy_miss_slot(key)];if(m->key==key)m->key=0;
}

void mcsm_program_cache_flush(void) {
    unsigned epoch = atomic_load_explicit(&dirty_epoch, memory_order_acquire);
    if (epoch == atomic_load_explicit(&flushed_epoch, memory_order_relaxed)) return;
    unsigned unlocked=0;
    if (!atomic_compare_exchange_strong_explicit(&fd_gate,&unlocked,1,memory_order_acquire,memory_order_relaxed)) return;
    int fd = atomic_load_explicit(&flush_fd, memory_order_acquire);
    if (fd<0) { atomic_store_explicit(&fd_gate,0,memory_order_release);return; }
    int rc = sceIoSyncByFd(fd, 0);
    if (rc < 0) {
        atomic_store_explicit(&flush_error, (unsigned)rc, memory_order_relaxed);
        atomic_fetch_add_explicit(&flush_failed, 1, memory_order_relaxed);
        atomic_store_explicit(&fd_gate,0,memory_order_release);
        return; /* keep the epoch dirty; retry on the next background tick */
    }
    /* If a new append raced the sync, its NEW epoch stays pending. */
    atomic_store_explicit(&flushed_epoch, epoch, memory_order_release);
    atomic_store_explicit(&flush_error, 0, memory_order_relaxed);
    atomic_fetch_add_explicit(&flush_count, 1, memory_order_relaxed);
    atomic_store_explicit(&fd_gate,0,memory_order_release);
}
void mcsm_program_cache_recovery_snapshot(unsigned values[2]) {
    values[0]=atomic_load_explicit(&reopened,memory_order_relaxed);
    values[1]=atomic_load_explicit(&reopen_failed,memory_order_relaxed);
}
void mcsm_program_cache_write_snapshot(unsigned values[7]) {
    atomic_uint *fields[] = {&append_count,&duplicate_count,&flush_count,&flush_failed,&flush_error,&repaired_tails};
    for (unsigned i=0;i<6;++i) values[i]=atomic_load_explicit(fields[i],memory_order_relaxed);
    values[6]=atomic_load_explicit(&dirty_epoch,memory_order_acquire)!=
              atomic_load_explicit(&flushed_epoch,memory_order_acquire);
}

static int read_at_error(SceUID fd, void *dst, uint32_t n, uint32_t offset,int *error) {
    unsigned char *p = dst;
    while (n) {
        int r = sceIoPread(fd, p, n, offset);
        if (r <= 0 || (uint32_t)r>n) { *error = r<0 ? r : -1; return 0; }
        p += r; offset += (uint32_t)r; n -= (uint32_t)r;
    }
    return 1;
}
static int write_at_error(SceUID fd, const void *src, uint32_t n, uint32_t offset,int *error) {
    const unsigned char *p = src;
    while (n) {
        int r = sceIoPwrite(fd, p, n, offset);
        if (r <= 0 || (uint32_t)r>n) { *error = r<0 ? r : -1; return 0; }
        p += r; offset += (uint32_t)r; n -= (uint32_t)r;
    }
    return 1;
}
static int read_at(SceUID fd,void *dst,uint32_t n,uint32_t offset) {
    return read_at_error(fd,dst,n,offset,&last_io_error);
}
static int write_at(SceUID fd,const void *src,uint32_t n,uint32_t offset) {
    return write_at_error(fd,src,n,offset,&last_io_error);
}
static int cache_reopen(void) {
    const unsigned error=(unsigned)last_io_error;
    if (!cache_ready || (error!=0x80010009u && error!=0x80010013u && error!=0x80010005u)) return 0;
    unsigned unlocked=0;
    if (!atomic_compare_exchange_strong_explicit(&fd_gate,&unlocked,2,memory_order_acquire,memory_order_relaxed)) return 0;
    int ok=0;
    SceUID fresh=sceIoOpen(MCSM_PROGRAM_CACHE_PATH,writable?SCE_O_RDWR:SCE_O_RDONLY,0);
    if (fresh>=0) {
        uint32_t header[4],tail=0;
        SceOff size=sceIoLseek(fresh,0,SCE_SEEK_END);
        if (size>=cache_end && size<=MAX_CACHE && read_at(fresh,header,sizeof(header),0) &&
            header[0]==CACHE_MAGIC && header[1]==1 && !header[2] && !header[3] &&
            (cache_end==16 || (read_at(fresh,&tail,4,cache_end-4) && tail==committed_tail))) {
            SceUID old=cache_fd;cache_fd=fresh;
            atomic_store_explicit(&flush_fd,writable?fresh:-1,memory_order_release);
            sceIoClose(old); /* cache worker excluded; render owner is the only reader */
            atomic_fetch_add_explicit(&reopened,1,memory_order_relaxed);
            last_io_error=0;ok=1;
        } else sceIoClose(fresh);
    }
    if (!ok) { last_io_error=(int)error;atomic_fetch_add_explicit(&reopen_failed,1,memory_order_relaxed); }
    atomic_store_explicit(&fd_gate,0,memory_order_release);
    return ok;
}
static int cache_write(const void *src,uint32_t n,uint32_t offset) {
    if (write_at(cache_fd,src,n,offset)) return 1;
    /* A partial append is retried at its original offset, before committing
     * metadata. No truncation, duplicate record or append past a torn tail. */
    return cache_reopen() && write_at(cache_fd,src,n,offset);
}
static int cache_read(void *dst,uint32_t n,uint32_t offset) {
    if (read_at(cache_fd,dst,n,offset)) return 1;
    return cache_reopen() && read_at(cache_fd,dst,n,offset);
}
static int cached_read(void *dst, uint32_t n, uint32_t offset) {
    if (resident && offset <= resident_size && n <= resident_size - offset) {
        memcpy(dst, resident + offset, n);
        return 1;
    }
    return read_at(cache_fd, dst, n, offset);
}
static void report_state(void) {
    mcsm_perf_cache_state(indexed_records, cache_end, resident_size, writable, last_io_error);
}
static uint32_t checksum(const void *data, uint32_t n) {
    const unsigned char *p = data;
    uint32_t h = 2166136261u;
    while (n--) { h ^= *p++; h *= 16777619u; }
    return h;
}
static int writer_open(void) {
    if(writer_fd>=0)return 1;
    writer_fd=sceIoOpen(MCSM_PROGRAM_CACHE_PATH,SCE_O_RDWR,0);
    if(writer_fd<0){writer_error=writer_fd;return 0;}
    uint32_t header[4],tail=0;
    SceOff size=sceIoLseek(writer_fd,0,SCE_SEEK_END);
    if(size<writer_end || size>MAX_CACHE ||
        !read_at_error(writer_fd,header,16,0,&writer_error) ||
        header[0]!=CACHE_MAGIC || header[1]!=1 || header[2] || header[3] ||
        (writer_end!=16 && (!read_at_error(writer_fd,&tail,4,writer_end-4,&writer_error) || tail!=writer_tail))) {
        sceIoClose(writer_fd);writer_fd=-1;writer_error=-1;return 0;
    }
    return 1;
}
static int writer_append(const uint32_t *header,const McsmProgramWrite *r,uint32_t tail) {
    return write_at_error(writer_fd,header,32,writer_end,&writer_error) &&
        write_at_error(writer_fd,r->data,r->size,writer_end+32,&writer_error) &&
        write_at_error(writer_fd,&tail,4,writer_end+32+r->size,&writer_error);
}
static void writer_store(McsmProgramWrite *r) {
    r->error=0;r->packed=0;
    if(writer_broken || (uint64_t)writer_end+36+r->size>MAX_CACHE || !writer_open()) {
        r->error=writer_error?writer_error:-1;return;
    }
    uint32_t hash=checksum(r->data,r->size),tail=RECORD_END^hash;
    uint32_t header[8]={RECORD_MAGIC,(uint32_t)r->key,(uint32_t)(r->key>>32),r->format,r->size,hash,~r->size,0};
    int ok=writer_append(header,r,tail);
    if(!ok) {
        /* Retry a complete append at the same offset after a recognized lost-fd
         * failure. Completed index entries are never changed on a partial write. */
        unsigned error=(unsigned)writer_error;
        if(error==0x80010009u || error==0x80010013u || error==0x80010005u) {
            sceIoClose(writer_fd);writer_fd=-1;
            if(writer_open())ok=writer_append(header,r,tail);
        }
    }
    if(!ok) { writer_broken=1;r->error=writer_error?writer_error:-1;return; }
    r->offset=writer_end;r->checksum=hash;r->tail=tail;r->packed=1;
    writer_end+=36+r->size;writer_tail=tail;writer_dirty=1;
}
static void writer_flush(void) {
    if(writer_dirty && writer_fd>=0 && sceIoSyncByFd(writer_fd,0)>=0)writer_dirty=0;
    mcsm_program_cache_flush(); /* retains boot/synchronous-fallback durability */
}
static CacheEntry *entry_for(uint64_t key) {
    if (!entries) return NULL;
    uint32_t h = (uint32_t)key ^ (uint32_t)(key >> 32);
    h ^= h >> 16; h *= 0x7feb352du; h ^= h >> 15;
    for (unsigned i = 0; i < CACHE_SLOTS; ++i) {
        CacheEntry *e = &entries[(h + i) & (CACHE_SLOTS - 1)];
        if (!e->key || e->key == key) return e;
    }
    return NULL;
}
static void writer_publish(const McsmProgramWrite *r) {
    if(!r->packed) {
        writer_failed=1;
        last_io_error=r->error;
        l_warn("CACHE: background record failed key=%08X%08X io=0x%08X; previous records retained",
               (unsigned)(r->key>>32),(unsigned)r->key,(unsigned)r->error);
        return;
    }
    CacheEntry *e=entry_for(r->key);
    if(e) {*e=(CacheEntry){r->key,r->offset,r->format,r->size,r->checksum};}
    /* Reap strictly in submission order. RAM growth is GL-owner-only, bounded,
     * allocation-free and published after the disk record completes. */
    if(resident && resident_size==r->offset &&
        36+r->size<=resident_capacity-resident_size) {
        uint32_t header[8]={RECORD_MAGIC,(uint32_t)r->key,(uint32_t)(r->key>>32),r->format,r->size,r->checksum,~r->size,0};
        memcpy(resident+resident_size,header,32);memcpy(resident+resident_size+32,r->data,r->size);
        memcpy(resident+resident_size+32+r->size,&r->tail,4);resident_size+=36+r->size;
    }
    cache_end=r->offset+36+r->size;committed_tail=r->tail;++indexed_records;
    atomic_fetch_add_explicit(&append_count,1,memory_order_relaxed);
    atomic_fetch_add_explicit(&dirty_epoch,1,memory_order_release);
    report_state();
}
void mcsm_program_cache_prepare(void) {
    if (loose_directory) return;
    /* Preserve existing loose caches. Fresh installs never create a sibling
     * mcsm_progcache folder. New entries normally go into programs.bin. */
    SceIoStat st;
    loose_directory = MCSM_LEGACY_CACHE_DIR;
    if (sceIoGetstat("ux0:data/mcsm_progcache", &st) >= 0 && SCE_S_ISDIR(st.st_mode))
        loose_directory = "ux0:data/mcsm_progcache";
}
const char *mcsm_program_cache_directory(void) {
    mcsm_program_cache_prepare();
    return loose_directory;
}
static void cache_init(void) {
    if (initialized) return;
    initialized = 1;
    const uint64_t started = sceKernelGetSystemTimeWide();
    mcsm_program_cache_prepare();
    sceIoMkdir(MCSM_CACHE_DIR,0777);
    /* Only a genuinely absent cache receives the bundled starter. An existing
     * community replacement (even an intentionally empty file) is authoritative.
     * Exclusive creation avoids a stat/open race overwriting that decision. */
    cache_fd = sceIoOpen(MCSM_PROGRAM_CACHE_PATH, SCE_O_RDWR | SCE_O_CREAT | SCE_O_EXCL, 0666);
    created_cache = cache_fd >= 0;
    if (cache_fd < 0) cache_fd = sceIoOpen(MCSM_PROGRAM_CACHE_PATH, SCE_O_RDWR, 0);
    writable=cache_fd>=0;
    if(cache_fd<0)cache_fd=sceIoOpen(MCSM_PROGRAM_CACHE_PATH,SCE_O_RDONLY,0);
    if (cache_fd < 0) {
        last_io_error=cache_fd;report_state();
        l_error("CACHE: cannot open %s (0x%08X); using loose cache/compile",
                MCSM_PROGRAM_CACHE_PATH,(unsigned)cache_fd);
        return;
    }
    SceOff size = sceIoLseek(cache_fd, 0, SCE_SEEK_END);
    int boot_dirty = 0;
    uint32_t header[4];
    if(size==0 && writable) {
        const uint32_t fresh[4]={CACHE_MAGIC,1,0,0};
        if(!write_at(cache_fd,fresh,sizeof(fresh),0)){
            sceIoClose(cache_fd);cache_fd=-1;writable=0;report_state();
            l_error("CACHE: cannot write packed-cache header (0x%08X)",(unsigned)last_io_error);return;
        }
        size=16;
        boot_dirty=1;
    }
    if (size < 16 || size > MAX_CACHE || !read_at(cache_fd, header, sizeof(header), 0) ||
        header[0] != CACHE_MAGIC || header[1] != 1 || header[2] || header[3]) {
        /* Unknown format: preserve it, use legacy cache/compile for this launch. */
        sceIoClose(cache_fd); cache_fd = -1; writable=0;report_state();
        l_error("CACHE: unsupported/incomplete %s (%lld bytes); preserved, using loose cache/compile",
                MCSM_PROGRAM_CACHE_PATH,(long long)size);return;
    }
    entries = calloc(CACHE_SLOTS, sizeof(*entries));
    if (!entries) {
        sceIoClose(cache_fd); cache_fd = -1;writable=0;report_state();
        l_error("CACHE: index allocation failed; using loose cache/compile");return;
    }
    resident_size=(uint32_t)size<RESIDENT_LIMIT?(uint32_t)size:RESIDENT_LIMIT;
    resident_capacity=(resident_size+RESIDENT_GROWTH+65535u)&~65535u;
    if(resident_capacity>RESIDENT_LIMIT)resident_capacity=RESIDENT_LIMIT;
    resident=malloc(resident_capacity);
    if(!resident || !read_at(cache_fd,resident,resident_size,0)) {
        free(resident);resident=NULL;resident_size=resident_capacity=0;
    }
    cache_end = 16;
    unsigned count = 0, corrupt = 0;
    int scan_io_failed=0;
    while ((uint64_t)cache_end + 36 <= (uint64_t)size) {
        uint32_t r[8], end = 0;
        if (!cached_read(r, sizeof(r), cache_end)) {scan_io_failed=1;break;}
        uint64_t key = ((uint64_t)r[2] << 32) | r[1];
        if (r[0] != RECORD_MAGIC || !key || !r[4] || r[4] > MAX_BINARY ||
            r[6] != ~r[4] || r[7] != 0 ||
            (uint64_t)cache_end + 36 + r[4] > (uint64_t)size) break;
        if(!cached_read(&end,4,cache_end+32+r[4])){scan_io_failed=1;break;}
        if(end != (RECORD_END ^ r[5]))break;
        CacheEntry *e = entry_for(key);
        /* Validate resident payloads once at boot. Never feed a corrupt binary
         * to the driver; keep earlier valid duplicates and later records. */
        int in_ram=resident && cache_end+32+r[4]<=resident_size;
        if(in_ram && checksum(resident+cache_end+32,r[4])!=r[5])++corrupt;
        else if(e) { e->key=key;e->offset=cache_end;e->format=r[3];e->size=r[4];e->checksum=r[5]; }
        cache_end += 36 + r[4]; committed_tail=end; ++count;
    }
    /* An IO failure is not evidence of a torn tail. Preserve the entire file
     * and disable appends for this launch instead of truncating valid records. */
    if(scan_io_failed)writable=0;
    if(cache_end!=(uint64_t)size && writable) {
        /* Recover only incomplete cache records. Complete preceding programs and
         * every loose file remain intact. This path cannot address a save file. */
        SceIoStat st;memset(&st,0,sizeof(st));st.st_size=cache_end;
        int rc=sceIoChstat(MCSM_PROGRAM_CACHE_PATH,&st,SCE_CST_SIZE);
        if(rc<0){writable=0;last_io_error=rc;}
        else {
            boot_dirty=1;
            atomic_fetch_add_explicit(&repaired_tails,1,memory_order_relaxed);
        }
    }
    if(resident_size>cache_end)resident_size=cache_end;
    indexed_records=count-corrupt;report_state();
    /* Replacement, if needed after an IO failure, excludes the cache worker
     * before closing this fd. The worker never touches RAM/index metadata. */
    if (writable) {
        atomic_store_explicit(&flush_fd,cache_fd,memory_order_release);
        if (boot_dirty) atomic_fetch_add_explicit(&dirty_epoch,1,memory_order_release);
    }
    cache_ready=1;
    _log_print(LT_INFO,"CACHE: path=%s records=%u bytes=%u ram_bytes=%u ram_capacity=%u writable=%d rejected=%u init_us=%llu io=0x%08X",
               MCSM_PROGRAM_CACHE_PATH,indexed_records,cache_end,resident_size,resident_capacity,
               writable,corrupt,(unsigned long long)(sceKernelGetSystemTimeWide()-started),(unsigned)last_io_error);
}
static int cache_maintenance(SceSize args,void *argp) {
    (void)args;(void)argp;
    for(;;) {
        sceKernelDelayThread(5000000);
        mcsm_lifecycle_wait_foreground();
        mcsm_program_cache_flush();
    }
    return 0;
}
static int mcsm_program_cache_store_measured_body(uint64_t key, uint32_t format, const void *data, uint32_t size);

static int starter_compare(const void *left, const void *right) {
    const StarterEntry *a=left,*b=right;
    return (a->key>b->key)-(a->key<b->key);
}
void mcsm_program_cache_starter_snapshot(unsigned values[2]) {
    values[0]=atomic_load_explicit(&starter_published,memory_order_relaxed);
    values[1]=atomic_load_explicit(&starter_hits,memory_order_relaxed);
}
/* Only new user files are seeded. Existing files are never merged/replaced.
 * Retain the checked built-in programs as immutable fallback for missing keys:
 * community entries and legacy user entries take precedence, and this path
 * never appends to the user's file. All preparation is before engine workers. */
static void import_starter_cache(void) {
    SceUID fd = sceIoOpen("app0:shadercache/programs.bin", SCE_O_RDONLY, 0);
    if (fd < 0) return;
    SceOff length = sceIoLseek(fd, 0, SCE_SEEK_END);
    unsigned char *seed = length >= 16 && length <= RESIDENT_LIMIT ? malloc((size_t)length) : NULL;
    int ok = seed && read_at(fd, seed, (uint32_t)length, 0);
    sceIoClose(fd);
    if (!ok) { free(seed); return; }
    const uint32_t *header = (const uint32_t *)seed;
    ok = header[0] == CACHE_MAGIC && header[1] == 1 && !header[2] && !header[3];
    uint32_t at = 16, missing_bytes = 0, count = 0;
    /* Validate the whole seed before appending anything. Record starts need
     * not be aligned, so decode headers with memcpy rather than uint32 loads. */
    while (ok && at < (uint32_t)length) {
        uint32_t r[8], end;
        if ((uint32_t)length - at < 36) { ok = 0; break; }
        memcpy(r, seed + at, 32);
        uint64_t key = (uint64_t)r[1] | ((uint64_t)r[2] << 32);
        if (r[0] != RECORD_MAGIC || !key || !r[4] || r[4] > MAX_BINARY ||
            r[6] != ~r[4] || r[7] || r[4] > (uint32_t)length - at - 36) { ok = 0; break; }
        memcpy(&end, seed + at + 32 + r[4], 4);
        if (end != (RECORD_END ^ r[5]) || checksum(seed + at + 32, r[4]) != r[5]) { ok = 0; break; }
        if (++count > 4096u) { ok = 0; break; }
        CacheEntry *e = entry_for(key);
        if (e && !e->key) missing_bytes += 36 + r[4];
        at += 36 + r[4];
    }
    if (!ok) { l_warn("CACHE: invalid starter cache ignored"); free(seed); return; }
    StarterEntry *index = count ? malloc(count*sizeof(*index)) : NULL;
    if (!index) { free(seed); return; }
    unsigned n=0;
    for (at=16;at<(uint32_t)length;) {
        uint32_t r[8];memcpy(r,seed+at,32);
        index[n++]=(StarterEntry){(uint64_t)r[1]|((uint64_t)r[2]<<32),at};
        at+=36+r[4];
    }
    qsort(index,count,sizeof(*index),starter_compare);
    for (unsigned i=1;i<count;++i) {
        if (index[i-1].key==index[i].key) { free(index);free(seed);return; }
    }
    starter_blob=seed;starter_index=index;starter_count=count;
    atomic_store_explicit(&starter_published,count,memory_order_relaxed);
    if (!created_cache || !writable || cache_fd < 0 || !entries) return;
    if (missing_bytes && resident && resident_size == cache_end) {
        uint64_t wanted = (uint64_t)cache_end + missing_bytes + RESIDENT_GROWTH;
        uint32_t capacity = wanted > RESIDENT_LIMIT ? RESIDENT_LIMIT : (uint32_t)wanted;
        if (capacity > resident_capacity) {
            void *grown = realloc(resident, capacity); /* startup only */
            if (grown) { resident = grown; resident_capacity = capacity; }
        }
    }
    unsigned imported = 0;
    for (at = 16; at < (uint32_t)length && writable;) {
        uint32_t r[8]; memcpy(r, seed + at, 32);
        uint64_t key = (uint64_t)r[1] | ((uint64_t)r[2] << 32);
        CacheEntry *e = entry_for(key);
        if (e && !e->key) {
            if (!mcsm_program_cache_store_measured_body(key, r[3], seed + at + 32, r[4])) break;
            ++imported;
        }
        at += 36 + r[4];
    }
    l_info("CACHE: initialized new writable cache with %u starter programs", imported);
}
static int load_starter(uint64_t key, uint32_t *format, void **data, uint32_t *size) {
    unsigned low=0,high=starter_count;
    while (low<high) {
        unsigned mid=low+(high-low)/2;
        if (starter_index[mid].key<key) low=mid+1;
        else high=mid;
    }
    if (low==starter_count || starter_index[low].key!=key) return 0;
    const unsigned char *record=starter_blob+starter_index[low].offset;
    uint32_t r[8];memcpy(r,record,32);
    void *copy=malloc(r[4]);
    if (!copy) return 0;
    memcpy(copy,record+32,r[4]);
    *format=r[3];*size=r[4];*data=copy;
    atomic_fetch_add_explicit(&starter_hits,1,memory_order_relaxed);
    return 1;
}
void mcsm_program_cache_start(void) {
    static int attempted; if (attempted) return; attempted = 1;
    cache_init();
    import_starter_cache();
    /* Read-only, rejected or unavailable containers can never publish an
     * append epoch. Their starter/loose fallbacks need no 64 KiB flush worker. */
    if (cache_fd < 0 || !writable) return;
    writer_end=cache_end;writer_tail=committed_tail;
    if(mcsm_program_writer_start(writer_store,writer_flush))return;
    /* Cache durability is functional work, independent of optional diagnostics.
     * The worker touches only published fd/epochs; clean caches issue no IO. */
    SceUID thread=sceKernelCreateThread("mcsm_cache_sync",cache_maintenance,0x10000100,0x10000,0,0,NULL);
    if(thread<0){l_error("CACHE: could not create background flush worker");return;}
    if(sceKernelStartThread(thread,0,NULL)<0) {
        sceKernelDeleteThread(thread);l_error("CACHE: could not start background flush worker");
    }
}
static int mcsm_program_cache_store_measured_body(uint64_t key, uint32_t format, const void *data, uint32_t size) {
    if (!key || !data || !size || size > MAX_BINARY) return 0;
    cache_init();
    mcsm_program_writer_reap(writer_publish);
    legacy_miss_forget(key);
    if(mcsm_program_writer_active() && writer_failed)return 0;
    if(mcsm_program_writer_active() && mcsm_program_writer_pending(key))
        return mcsm_program_writer_enqueue(key,format,data,size);
    CacheEntry *e=entry_for(key);
    if (e && e->key==key && e->format==format && e->size==size && resident &&
        e->offset+32+size<=resident_size && !memcmp(resident+e->offset+32,data,size)) {
        atomic_fetch_add_explicit(&duplicate_count,1,memory_order_relaxed);
        return 1;
    }
    if(mcsm_program_writer_active())return e?mcsm_program_writer_enqueue(key,format,data,size):0;
    if(cache_fd>=0 && writable && e && cache_end>=16 && (uint64_t)cache_end+36+size<=MAX_CACHE) {
        uint32_t hash=checksum(data,size);
        uint32_t r[8]={RECORD_MAGIC,(uint32_t)key,(uint32_t)(key>>32),format,size,hash,~size,0};
        uint32_t end=RECORD_END^hash;
        uint32_t record_size=36+size;
        /* Stage a complete record and issue one write. The resident tail is
         * unpublished until the disk write succeeds. No RAM reallocation on
         * the rendering thread; exhausted headroom falls back to disk. */
        int in_ram=resident && resident_size==cache_end && record_size<=resident_capacity-cache_end;
        unsigned char *record=in_ram?resident+cache_end:malloc(record_size);
        int ok;
        if(record) {
            memcpy(record,r,32);memcpy(record+32,data,size);memcpy(record+32+size,&end,4);
            ok=cache_write(record,record_size,cache_end);
            if(!in_ram)free(record);
        } else {
            ok=cache_write(r,sizeof(r),cache_end) && cache_write(data,size,cache_end+32) &&
               cache_write(&end,4,cache_end+32+size);
        }
        if(ok) {
            e->key=key;e->offset=cache_end;e->format=format;e->size=size;e->checksum=hash;
            cache_end+=record_size;committed_tail=end;if(in_ram)resident_size=cache_end;
            atomic_fetch_add_explicit(&append_count,1,memory_order_relaxed);
            atomic_fetch_add_explicit(&dirty_epoch,1,memory_order_release);
            ++indexed_records;report_state();return 1;
        }
        writable=0; /* don't append after a torn record */
        report_state();
    }
    const char *dir = mcsm_program_cache_directory();
    sceIoMkdir(dir, 0777);
    char path[192], temporary[200];
    snprintf(path, sizeof(path), "%s/%08X%08X.bin", dir, (unsigned)(key >> 32), (unsigned)key);
    snprintf(temporary, sizeof(temporary), "%s.tmp", path);
    SceUID fd = sceIoOpen(temporary, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) {last_io_error=fd;return 0;}
    const uint32_t header[4] = {0x4D435034u, 1, format, size};
    int ok = write_at(fd, header, sizeof(header), 0) && write_at(fd, data, size, 16);
    int closed = sceIoClose(fd);
    /* Keep an existing complete cache entry if committing the replacement fails. */
    if(!ok)return 0;
    if(closed<0){last_io_error=closed;return 0;}
    int renamed=sceIoRename(temporary,path);
    if(renamed<0)last_io_error=renamed;
    return renamed>=0;
}

int mcsm_program_cache_store(uint64_t key, uint32_t format, const void *data, uint32_t size) {
    const uint64_t start=mcsm_perf_begin(PERF_CACHE_STORE);
    int ret=mcsm_program_cache_store_measured_body(key,format,data,size);
    mcsm_perf_end(PERF_CACHE_STORE,start,ret?size:0);
    mcsm_perf_cache_event(ret?PERF_CACHE_SAVED:PERF_CACHE_SAVE_FAILED);
    if(!ret){report_state();}
    return ret;
}

static int load_legacy(const char *dir, uint64_t key, uint32_t *format, void **data, uint32_t *size) {
    char path[192];
    snprintf(path, sizeof(path), "%s/%08X%08X.bin", dir, (unsigned)(key >> 32), (unsigned)key);
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) {
        if((unsigned)fd!=0x80010002u && (unsigned)fd!=0x80010014u)legacy_absent=0;
        return 0;
    }
    legacy_absent=0; /* existent but corrupt/OOM/IO failures must retry normally */
    uint32_t h[4];
    int valid = read_at(fd, h, sizeof(h), 0) &&
        (h[0] == 0x4D435034u || h[0] == 0x4D435035u) && h[1] == 1 &&
        h[3] > 0 && h[3] <= MAX_BINARY;
    if (!valid) { sceIoClose(fd); return 0; }
    void *buf = malloc(h[3]);
    valid = buf && read_at(fd, buf, h[3], 16);
    sceIoClose(fd);
    if (!valid) { free(buf); return 0; }
    *format = h[2]; *size = h[3]; *data = buf;
    return 1;
}
static int mcsm_program_cache_load_measured_body(uint64_t key, uint32_t *format, void **data, uint32_t *size) {
    if (!key) return 0;
    cache_init();
    mcsm_program_writer_reap(writer_publish);
    int queued=mcsm_program_writer_lookup(key,format,data,size);
    if(queued)return queued>0;
    CacheEntry *e = entry_for(key);
    if (cache_fd >= 0 && e && e->key == key) {
        void *buf=malloc(e->size);
        if(buf && resident && e->offset+32+e->size<=resident_size) {
            /* Already validated at boot or produced by this session. Preserve
             * the caller-owned, aligned allocation expected by the GL path. */
            memcpy(buf,resident+e->offset+32,e->size);
            *format=e->format;*size=e->size;*data=buf;
            mcsm_perf_cache_event(PERF_CACHE_RAM_HIT);return 1;
        }
        if(buf && cache_read(buf,e->size,e->offset+32) && checksum(buf,e->size)==e->checksum) {
            *format=e->format;*size=e->size;*data=buf;
            mcsm_perf_cache_event(PERF_CACHE_DISK_HIT);return 1;
        }
        mcsm_perf_cache_event(PERF_CACHE_READ_FAILED);
        free(buf);
    }
    int legacy=0;
    if(!legacy_missed(key)) {
        legacy_absent=1;
        legacy=load_legacy(mcsm_program_cache_directory(), key, format, data, size) ||
           load_legacy(DATA_PATH "progcache", key, format, data, size) ||
           load_legacy(DATA_PATH, key, format, data, size) ||
           (strcmp(loose_directory, MCSM_LEGACY_CACHE_DIR) &&
            load_legacy(MCSM_LEGACY_CACHE_DIR, key, format, data, size));
        if(!legacy && legacy_absent) {
            LegacyMiss *m=&legacy_misses[legacy_miss_slot(key)];
            *m=(LegacyMiss){key,(uint32_t)sceKernelGetSystemTimeWide()};
        }
    }
    if(legacy) {
        mcsm_perf_cache_event(PERF_CACHE_LEGACY_HIT);
        /* Import just the program that was actually used. Future boots can use
         * the packed/RAM path; every original loose file is retained. */
        if(cache_fd>=0 && writable)mcsm_program_cache_store(key,*format,*data,*size);
    }
    return legacy || load_starter(key,format,data,size);
}

int mcsm_program_cache_load(uint64_t key, uint32_t *format, void **data, uint32_t *size) {
    const uint64_t start=mcsm_perf_begin(PERF_CACHE_LOAD);
    int ret=mcsm_program_cache_load_measured_body(key,format,data,size);
    mcsm_perf_end(PERF_CACHE_LOAD,start,ret?*size:0);
    mcsm_perf_cache_result(ret);
    return ret;
}

