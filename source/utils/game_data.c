/* Original-file setup for the supported PowerVR release. The OBB payloads are
 * uncompressed NCTT/4ATT containers: expose bounded slices, never extract their
 * ~817 MB payload. Only the APK's small runtime is prepared on the Vita.
 * The mounted index is immutable after boot; reads retain the existing VFD
 * descriptor lifetime, pread concurrency and descriptor-pressure handling. */
#include "utils/game_data.h"
#include "utils/perf_trace.h"
#include "utils/pack_read_cache.h"
#include "utils/load_memory.h"
#include "utils/late_close.h"
#include "utils/lifecycle.h"
#include "utils/setup_screen.h"
#include "utils/ui_text.h"
#include "utils/system_dialog.h"
#include "utils/chapter_import.h"
#include "utils/file_check.h"
#include "utils/mods.h"
#include "utils/mod_zip.h"
#include <dirent.h>
#include "utils/content_layout.h"
#include "utils/obb_verify.h"
#include "utils/ingame_settings.h"
#include "utils/runtime_pack.h"
#include "utils/utils.h"
#include "utils/logger.h"
#include "reimpl/io.h"
#include "reimpl/miniz_zlib.h"
#include <sodium/crypto_hash_sha256.h>
#include <psp2/appmgr.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <strings.h>
#include <unistd.h>
#include <limits.h>
#include <stddef.h>
#include <ctype.h>
#include <stdatomic.h>
#include <psp2/kernel/threadmgr.h>

#define RUNTIME MCSM_RUNTIME_DIR
#define CHAPTERS DATA_PATH "chapters/"
#define LEGACY_CHAPTERS DATA_PATH "assets/chapters/"
#define OBB_MAX 33
/* Episodes copied as single .ttarch2 files. They are read the same way as the
 * OBBs: shared handle, small-read cache, reading ahead. Enough for eight. */
#define LOOSE_PACKS 208
#define PACK_MAX (OBB_MAX+LOOSE_PACKS)
#define LOOSE_OPEN_MAX 24u
#define RUNTIME_SLOT 3
#define CHAPTER_FIRST 4
#define ENTRY_MAX 4096
#define CHUNK 65536u
#define APK_RUNTIME_BYTES MCSM_RUNTIME_BYTES
static int active;
static int packed_runtime;
static int base_runtime_ready;
static const char *libs[]={"libfmod.so","libfmodstudio.so","libSDL2.so","libGameEngine.so","libmain.so"};
static uint32_t input_sizes[PACK_MAX]={19835654u,813669332u,3868418u};
static const char *input_hashes[]={
 "3B8111421CC37E96FF6B222548BD476584AA32A1A68A0B2052BF36CA188EE41B",
 "C4EFFC61744BA051516C79E5B118E5A11E0CD1B1C37F4957594685A9DB0449FD",
 "B041CEBF54D361839EC642D3FC5A80D1757C16185D3E8FBE26ED2D2701398AA5"};
static char inputs[OBB_MAX][512];
static unsigned pack_count=CHAPTER_FIRST;
/* Open before Android workers start. The process owns these handles; only an
 * exclusive recovery can replace one after its last reader exits. Closing an
 * individual virtual archive therefore cannot invalidate another read.
 * Native pread in this SDK uses sceIoPread (verified in the linked binary), not
 * a shared lseek/read cursor. Failure to acquire a handle retains the old path. */
static atomic_int pack_fds[PACK_MAX];
/* Readers remain concurrent. Only a failed descriptor enters the exclusive
 * reopen path; no close can race an in-flight pread or recycle its integer fd. */
#define PACK_REOPEN (1u << 31)
static atomic_uint pack_readers[PACK_MAX];
static atomic_uint pack_read_failures, pack_reopens, pack_reopen_failures;
static struct stat pack_stats[PACK_MAX];
static unsigned char pack_stat_valid[PACK_MAX];
/* Only immutable mounted containers use this cache. Small header/table reads
 * share 64 bounded 4 KiB pages; bulk payloads read straight into the caller.
 * A busy page bypasses the cache instead of queuing a streaming/audio worker. */
#define READ_PAGE_SIZE 4096u
#define READ_PAGE_COUNT 64u
typedef struct {
    atomic_uint locked;
    unsigned pack;
    uint32_t offset, size;
    unsigned char bytes[READ_PAGE_SIZE];
} ReadPage;
static ReadPage read_pages[READ_PAGE_COUNT];
#ifdef DEBUG_SOLOADER
static atomic_uint read_page_hits,read_page_fills,read_page_bypasses;
#endif
typedef struct { char name[128]; uint32_t offset,size; unsigned pack; } DataEntry;
static DataEntry entries[ENTRY_MAX];
static unsigned entry_count;
static uint64_t apk_prepared_bytes;

typedef struct { char name[128]; uint32_t size; int64_t mtime,ctime; } RuntimeFile;
typedef struct { uint32_t magic,version,count; RuntimeFile files[32]; uint32_t crc; } RuntimeReady;
static RuntimeReady runtime_ready;

static uint16_t u16(const unsigned char *p) { return p[0]|((uint16_t)p[1]<<8); }
static uint32_t u32(const unsigned char *p) { return u16(p)|((uint32_t)u16(p+2)<<16); }
static uint64_t u64(const unsigned char *p) { return u32(p)|((uint64_t)u32(p+4)<<32); }
static int read_at(FILE *f,void *p,size_t n,uint32_t off) {
    return fseek(f,(long)off,SEEK_SET)==0 && fread(p,1,n,f)==n;
}
static int regular_size(const char *path,uint32_t *size) {
    struct stat st;
    if(stat(path,&st)<0 || !S_ISREG(st.st_mode) || st.st_size<0 || (uint64_t)st.st_size>INT32_MAX) return 0;
    if(size)*size=(uint32_t)st.st_size;
    return 1;
}
static int safe_relative(const char *name) {
    if(!*name || *name=='/' || strchr(name,':') || strchr(name,'\\'))return 0;
    const char *p=name;
    while(*p) {
        const char *end=strchr(p,'/'); size_t n=end?(size_t)(end-p):strlen(p);
        if(!n || (n==1 && p[0]=='.') || (n==2 && p[0]=='.' && p[1]=='.'))return 0;
        if(!end)break;
        p=end+1; if(!*p)return 0;
    }
    return 1;
}

/* Accept the previous unpacked runtime manifest for one-time migration. Packed
 * installs use runtime_pack.c and do not probe each loose file on later boots. */
static int runtime_is_ready(void) {
    RuntimeReady r;
    FILE *f=fopen(RUNTIME "ready.bin","rb"); if(!f)return 0;
    int ok=fread(&r,1,sizeof(r),f)==sizeof(r) && fgetc(f)==EOF;
    fclose(f);
    if(!ok || r.magic!=0x5253434d || r.version!=1 || !r.count || r.count>32 ||
       r.crc!=(uint32_t)mz_crc32(0,(const unsigned char *)&r,offsetof(RuntimeReady,crc)))return 0;
    uint64_t bytes=0; unsigned lib_mask=0;
    for(unsigned i=0;i<r.count;i++) {
        RuntimeFile *entry=&r.files[i]; char path[544]; struct stat st;
        if(!memchr(entry->name,0,sizeof(entry->name)) || !safe_relative(entry->name))return 0;
        snprintf(path,sizeof(path),RUNTIME "%s",entry->name);
        if(stat(path,&st)<0 || !S_ISREG(st.st_mode) || st.st_size!=entry->size ||
           st.st_mtime!=entry->mtime || st.st_ctime!=entry->ctime)return 0;
        for(unsigned k=0;k<5;k++)if(!strcmp(entry->name,libs[k]))lib_mask|=1u<<k;
        bytes+=entry->size;
    }
    if(lib_mask!=31 || bytes!=APK_RUNTIME_BYTES)return 0;
    runtime_ready=r;return 1;
}

static int remember_runtime_file(const char *relative) {
    if(runtime_ready.count==32 || strlen(relative)>=sizeof(runtime_ready.files[0].name))return 0;
    RuntimeFile *entry=&runtime_ready.files[runtime_ready.count];
    char path[544];struct stat st;snprintf(path,sizeof(path),RUNTIME "%s",relative);
    if(stat(path,&st)<0 || !S_ISREG(st.st_mode) || st.st_size<0)return 0;
    snprintf(entry->name,sizeof(entry->name),"%s",relative);
    entry->size=st.st_size;entry->mtime=st.st_mtime;entry->ctime=st.st_ctime;
    ++runtime_ready.count;return 1;
}

const char *mcsm_data_library_path(const char *name) {
    static char paths[5][128];
    for(unsigned i=0;i<5;i++)if(!strcmp(name,libs[i])) {
        uint32_t size;
        snprintf(paths[i],sizeof(paths[i]),RUNTIME "%s",name);
        if(packed_runtime || (regular_size(paths[i],&size) && size))return paths[i];
        snprintf(paths[i],sizeof(paths[i]),DATA_PATH "%s",name);
        return paths[i];
    }
    return NULL;
}

/* Receipts only skip repeated full-OBB hashing when native size and modification
 * /creation metadata still match. Exact SHA256 is checked the first time and
 * after changes. No filename is required and source archives are never written. */
typedef struct { uint32_t magic,version,size; int64_t mtime,ctime; unsigned char digest[32]; } Receipt;
_Static_assert(sizeof(Receipt)==64,"legacy verification receipt ABI");
static int receipt_matches(const Receipt *a,const Receipt *b) {
    /* Padding is not file identity. Keep r226 receipts usable after upgrading. */
    return a->magic==b->magic && a->version==b->version && a->size==b->size &&
        a->mtime==b->mtime && a->ctime==b->ctime && !memcmp(a->digest,b->digest,32);
}
/* runtime.pack is opened by its header. Read it all once after it appeared or
 * changed, e.g. when a finished setup was copied from another card over FTP. */
static int runtime_pack_seen(int remember) {
    struct stat st;Receipt r,now;memset(&now,0,sizeof(now));
    if(stat(MCSM_RUNTIME_PACK,&st)<0)return 0;
    now.magic=0x3256434d;now.version=2;now.size=(uint32_t)st.st_size;now.mtime=st.st_mtime;now.ctime=st.st_ctime;
    if(remember)return file_save_atomic(RUNTIME "verified-3.bin",(const uint8_t *)&now,sizeof(now));
    FILE *f=fopen(RUNTIME "verified-3.bin","rb");if(!f)return 0;
    const int same=fread(&r,1,sizeof(r),f)==sizeof(r) && fgetc(f)==EOF && !ferror(f) &&
                   !memcmp(&r,&now,sizeof(r));
    if(fclose(f) || !same)return 0;
    /* A copy can change the payload again before the card's timestamp
     * advances. Recheck all CRCs once if the pack and its verification
     * receipt share that window. The next successful boot refreshes the
     * receipt, so later launches can use the normal header-only path.
     * The receipt names the pack's own date, so it was written after it. An
     * earlier date on the receipt only means the clock was set back since
     * (an empty battery does that): without this, every start would read the
     * whole pack until the clock has caught up. */
    struct stat receipt;
    if(stat(RUNTIME "verified-3.bin",&receipt)<0)return 0;
    const int64_t verified=receipt.st_mtime;
    return (verified>now.mtime+1 || verified<now.mtime-1) && (verified>now.ctime+1 || verified<now.ctime-1);
}
/* The whole file against the one checksum known for it: 1 equal, 0 not, -1 the
 * file could not be read. */
static int base_hash(unsigned which,const char *path) {
    unsigned char want[32];
    for(unsigned i=0;i<32;i++) {
        unsigned b=0; if(sscanf(input_hashes[which]+i*2,"%2x",&b)!=1)return -1;
        want[i]=(unsigned char)b;
    }
    const int fast=which==1?mcsm_verify_main_obb(path):-1;
    if(fast>=0)return fast; /* A mismatch never falls through to a weaker check. */
    FILE *f=fopen(path,"rb"); if(!f)return -1;
    unsigned char *buf=malloc(CHUNK); if(!buf){fclose(f);return -1;}
    crypto_hash_sha256_state ctx;
    int ok=crypto_hash_sha256_init(&ctx)==0;
    uint64_t done=0; const char *label=which==0?"CHECKING APK":which==1?"CHECKING MAIN OBB":"CHECKING PATCH OBB";
    mcsm_setup_progress(label,0,input_sizes[which]);
    while(ok && done<input_sizes[which]) {
        size_t want_now=input_sizes[which]-done; if(want_now>CHUNK)want_now=CHUNK;
        size_t got=fread(buf,1,want_now,f);
        if(got!=want_now || crypto_hash_sha256_update(&ctx,buf,got)!=0){ok=0;break;}
        done+=got; mcsm_setup_progress(label,done,input_sizes[which]);
    }
    unsigned char digest[32];
    if(crypto_hash_sha256_final(&ctx,digest)!=0)ok=0;
    if(ok && (fgetc(f)!=EOF || ferror(f)))ok=0;
    free(buf); if(fclose(f)!=0)ok=0;
    return ok?!memcmp(digest,want,32):-1;
}
static int verify_input(unsigned which) {
    struct stat st; if(stat(inputs[which],&st)<0 || st.st_size!=input_sizes[which])return 0;
    char receipt_path[128]; snprintf(receipt_path,sizeof(receipt_path),RUNTIME "verified-%u.bin",which);
    Receipt old,current;memset(&current,0,sizeof(current));
    current.magic=0x3256434d; current.version=1; current.size=input_sizes[which];
    current.mtime=st.st_mtime; current.ctime=st.st_ctime;
    for(unsigned i=0;i<32;i++) {
        unsigned b=0; if(sscanf(input_hashes[which]+i*2,"%2x",&b)!=1)return 0;
        current.digest[i]=(unsigned char)b;
    }
    const char *suffixes[]={"",".new",".old"};
    for(unsigned i=0;i<3;i++) {
        char candidate[144];snprintf(candidate,sizeof(candidate),"%s%s",receipt_path,suffixes[i]);
        FILE *r=fopen(candidate,"rb");if(!r)continue;
        int valid=fread(&old,1,sizeof(old),r)==sizeof(old) && fgetc(r)==EOF && !ferror(r);
        fclose(r);
        if(valid && receipt_matches(&old,&current))return 1;
    }
    if(base_hash(which,inputs[which])!=1)return 0;
    /* Do not attach a receipt to changed source metadata after a long read. */
    if(stat(inputs[which],&st)<0 || st.st_size!=current.size ||
       st.st_mtime!=current.mtime || st.st_ctime!=current.ctime)return 0;
    /* A missing receipt merely causes verification again next launch. */
    (void)file_save_atomic(receipt_path,(const uint8_t *)&current,sizeof(current));
    return 1;
}
static int base_size(const char *name,uint64_t size) {
    const char *ext=strrchr(name,'.');
    if(ext && !strcasecmp(ext,".apk"))return size==input_sizes[0]?0:-1;
    if(!ext || strcasecmp(ext,".obb"))return -1;
    return size==input_sizes[1]?1:size==input_sizes[2]?2:-1;
}
/* For the sorter, when two base files of one name differ. */
static int base_copy_state(const char *path,uint32_t size) {
    const int which=base_size(path,size);
    if(which<0)return MCSM_COPY_WHOLE;
    const int good=base_hash((unsigned)which,path);
    return good<0?MCSM_COPY_UNREAD:good?MCSM_COPY_GOOD:MCSM_COPY_CUT;
}
/* The copy found first may be the damaged one: the good one, copied again under
 * another name, can be next to it. Then that is used, and the bad one goes. */
static int verify_base(unsigned which) {
    if(verify_input(which))return 1;
    static const char *const places[]={CHAPTERS "chapter01/",DATA_PATH,DATA_PATH "assets/",LEGACY_CHAPTERS "chapter01/"};
    char first[512];strcpy(first,inputs[which]);
    for(unsigned i=0;i<sizeof(places)/sizeof(places[0]);i++) {
        DIR *d=mcsm_content_opendir(places[i]);struct dirent *e;int found=0;
        while(d && !found && (e=readdir(d))) {
            char path[512];uint32_t size;
            if(snprintf(path,sizeof(path),"%s%s",places[i],e->d_name)>=(int)sizeof(path) || !regular_size(path,&size) ||
               base_size(path,size)!=(int)which || !strcmp(path,first))continue;
            strcpy(inputs[which],path);found=verify_input(which);
        }
        if(d)closedir(d);
        if(found) {
            l_info("SETUP: %s is damaged; %s is used",first,inputs[which]);
            if(base_hash(which,first)==0)(void)remove(first);
            return 1;
        }
    }
    strcpy(inputs[which],first);return 0;
}

static int entry_cmp(const void *a,const void *b) {
    return strcmp(((const DataEntry *)a)->name,((const DataEntry *)b)->name);
}
static int mount_obb(unsigned which,unsigned expected_count) {
    FILE *f=fopen(inputs[which],"rb"); if(!f)return 0;
    unsigned char h[24],*index=NULL; char *names=NULL; DataEntry *pending=NULL; int ok=0;
    if(!read_at(f,h,sizeof(h),0) || u32(h)!=0x5454434e || u32(h+12)!=0x54544134 ||
       u64(h+4)!=(uint64_t)input_sizes[which]-12 ||
       (expected_count && u32(h+20)!=expected_count))goto finish;
    uint32_t name_bytes=u32(h+16),count=u32(h+20);
    uint64_t names_at=24u+(uint64_t)count*28u, data_at=names_at+name_bytes;
    if(!count || count>ENTRY_MAX-entry_count || !name_bytes || name_bytes>1024*1024 || data_at>input_sizes[which])goto finish;
    pending=calloc(count,sizeof(*pending)); if(!pending)goto finish;
    size_t index_bytes=(size_t)count*28+name_bytes;
    index=malloc(index_bytes);if(!index || !read_at(f,index,index_bytes,24))goto finish;
    names=(char *)index+count*28;
    for(unsigned i=0;i<count;i++) {
        const unsigned char *rec=index+i*28;
        uint32_t name_off=((uint32_t)u16(rec+24)<<16)|u16(rec+26);
        uint64_t offset=data_at+u64(rec+8); uint32_t size=u32(rec+16);
        if(name_off>=name_bytes || !memchr(names+name_off,0,name_bytes-name_off) ||
           offset>input_sizes[which] || size>input_sizes[which]-offset)goto finish;
        const char *name=names+name_off;
        if(!safe_relative(name) || strchr(name,'/') || strlen(name)>=sizeof(entries[0].name))goto finish;
        snprintf(pending[i].name,sizeof(pending[i].name),"%s",name);
        pending[i].pack=which; pending[i].offset=(uint32_t)offset; pending[i].size=size;
    }
    qsort(pending,count,sizeof(*pending),entry_cmp);
    unsigned cores[9]={0};
    for(unsigned i=0;i<count;i++) {
        if(i && !strcmp(pending[i-1].name,pending[i].name))goto finish;
        if(pending[i].size>16)mcsm_chapter_core_add(pending[i].name,cores);
    }
    if(which>=CHAPTER_FIRST && !mcsm_chapter_core_complete(cores))goto finish;
    /* Chapter containers are independent installs, not base-game patch layers.
     * Reject duplicate installed assets before publishing any of this pack. */
    if(which>=CHAPTER_FIRST)for(unsigned i=0;i<count;i++)
        for(unsigned j=0;j<entry_count;j++)
            if(entries[j].pack>=CHAPTER_FIRST && !strcmp(entries[j].name,pending[i].name))
                goto finish;
    /* Do not publish any entry from a truncated/invalid container. */
    for(unsigned i=0;i<count;i++) {
        unsigned slot=0; for(;slot<entry_count;slot++)if(!strcmp(entries[slot].name,pending[i].name))break;
        if(slot==entry_count) { if(entry_count==ENTRY_MAX)goto finish; entry_count++; }
        /* Patch is mounted after main, so its duplicate replaces main's entry. */
        entries[slot]=pending[i];
    }
    ok=1;
finish: free(pending); free(index); fclose(f); return ok;
}

typedef struct { uint32_t local,compressed;uint16_t method; } ApkRecord;
typedef struct {
    FILE *apk;unsigned count;ApkRecord records[MCSM_RUNTIME_FILES];
    unsigned char in[CHUNK],out[CHUNK];
} ApkWriter;

static int write_apk_entry(FILE *pack,const McsmRuntimeEntry *entry,unsigned index,void *context) {
    ApkWriter *w=context;const ApkRecord *record=&w->records[index];
    unsigned char h[30];FILE *apk=w->apk;
    if(!apk || !read_at(apk,h,sizeof(h),record->local) || u32(h)!=0x04034b50 ||
       (u16(h+6)&1) || u16(h+8)!=record->method)return 0;
    uint64_t start=(uint64_t)record->local+30+u16(h+26)+u16(h+28);
    if(start+record->compressed>input_sizes[0] || fseek(apk,(long)start,SEEK_SET))return 0;
    mz_stream z={0};int initialized=0,ok=1,ended=record->method==0;
    if(record->method==8){initialized=mz_inflateInit2(&z,-15)==MZ_OK;if(!initialized)ok=0;}
    uint32_t remaining=record->compressed;uint64_t written=0;mz_ulong crc=mz_crc32(0,NULL,0);
    while(ok && (remaining || z.avail_in || !ended)) {
        if(!z.avail_in && remaining) {
            unsigned n=remaining<CHUNK?remaining:CHUNK;
            if(fread(w->in,1,n,apk)!=n){ok=0;break;}
            remaining-=n;z.next_in=w->in;z.avail_in=n;
        }
        size_t n;
        if(record->method==0){n=z.avail_in;memcpy(w->out,z.next_in,n);z.avail_in=0;}
        else {
            unsigned before=z.avail_in;z.next_out=w->out;z.avail_out=CHUNK;
            int rc=mz_inflate(&z,MZ_NO_FLUSH);n=CHUNK-z.avail_out;
            if(rc==MZ_STREAM_END)ended=1;
            else if(rc!=MZ_OK || (!n && z.avail_in==before)){ok=0;break;}
        }
        if(written+n>entry->size || fwrite(w->out,1,n,pack)!=n){ok=0;break;}
        crc=mz_crc32(crc,w->out,n);written+=n;
        mcsm_setup_progress("INSTALLING GAME RUNTIME",apk_prepared_bytes+written,APK_RUNTIME_BYTES);
        if(ended && record->method==8){if(remaining || z.avail_in)ok=0;break;}
    }
    if(initialized)mz_inflateEnd(&z);
    if(written!=entry->size || !ended || (uint32_t)crc!=entry->crc || ferror(apk))ok=0;
    apk_prepared_bytes+=written;
    /* Confirm the authenticated source closes before publishing its output. */
    if(index+1==w->count){if(fclose(apk))ok=0;w->apk=NULL;}
    return ok;
}
static int prepare_apk(void) {
    apk_prepared_bytes=0;
    ApkWriter *w=calloc(1,sizeof(*w));McsmRuntimeEntry *files=calloc(MCSM_RUNTIME_FILES,sizeof(*files));
    unsigned char *tail=NULL;int ok=0;unsigned lib_mask=0;uint64_t bytes=0;
    if(!w || !files)goto finish;
    w->apk=fopen(inputs[0],"rb");if(!w->apk)goto finish;
    uint32_t tail_size=CHUNK+22,tail_at=input_sizes[0]-tail_size;
    tail=malloc(tail_size);if(!tail || !read_at(w->apk,tail,tail_size,tail_at))goto finish;
    int eocd=-1;
    for(int i=(int)tail_size-22;i>=0;i--)if(u32(tail+i)==0x06054b50 && (uint32_t)i+22+u16(tail+i+20)==tail_size){eocd=i;break;}
    if(eocd<0)goto finish;
    unsigned char *e=tail+eocd;
    if(u16(e+4) || u16(e+6) || u16(e+8)!=u16(e+10) || u16(e+10)==65535)goto finish;
    uint32_t pos=u32(e+16),central_end=pos+u32(e+12);unsigned count=u16(e+10);
    if(central_end<pos || central_end>tail_at+(unsigned)eocd)goto finish;
    for(unsigned i=0;i<count;i++) {
        unsigned char h[46];char name[512];
        if((uint64_t)pos+46>central_end || !read_at(w->apk,h,sizeof(h),pos) || u32(h)!=0x02014b50)goto finish;
        unsigned len=u16(h+28);uint32_t next=pos+46u+len+u16(h+30)+u16(h+32);
        if(next<pos || next>central_end || !len || len>=sizeof(name))goto finish;
        if(!read_at(w->apk,name,len,pos+46) || memchr(name,0,len))goto finish;
        name[len]=0;pos=next;
        const char *relative=NULL;int lib_index=-1;
        for(unsigned k=0;k<5;k++) {
            char wanted[96];snprintf(wanted,sizeof(wanted),"lib/armeabi-v7a/%s",libs[k]);
            if(!strcmp(name,wanted)){relative=libs[k];lib_index=(int)k;break;}
        }
        if(!relative && !strncmp(name,"assets/",7) && name[len-1]!='/')relative=name;
        if(!relative)continue;
        if(!safe_relative(relative) || strlen(relative)>=sizeof(files[0].name) ||
           (u16(h+8)&1) || u16(h+34) || u32(h+24)>32u*1024*1024 ||
           (u16(h+10)!=0 && u16(h+10)!=8) || w->count==MCSM_RUNTIME_FILES)goto finish;
        unsigned slot=w->count++;
        strcpy(files[slot].name,relative);files[slot].size=u32(h+24);files[slot].crc=u32(h+16);
        w->records[slot]=(ApkRecord){u32(h+42),u32(h+20),u16(h+10)};
        bytes+=files[slot].size;if(lib_index>=0)lib_mask|=1u<<lib_index;
    }
    if(lib_mask!=31 || bytes!=APK_RUNTIME_BYTES || pos!=central_end)goto finish;
    free(tail);tail=NULL;
    ok=mcsm_runtime_pack_build_stream(files,w->count,write_apk_entry,w);
finish:
    if(w && w->apk && fclose(w->apk))ok=0;
    free(tail);free(files);free(w);return ok;
}

int mcsm_data_active(void){return active;}
static int base_inputs_complete(void) {
    return inputs[0][0] && inputs[1][0] && inputs[2][0];
}
static void discover_inputs(const char *directory) {
    if(base_inputs_complete())return;
    mcsm_setup_progress("FINDING GAME DATA",0,0);
    DIR *d=opendir(directory); if(!d)return;
    unsigned walked=0;struct dirent *ent;
    while((ent=readdir(d))) {
        if((++walked&63u)==0)mcsm_setup_progress("FINDING GAME DATA",0,0);
        const char *ext=strrchr(ent->d_name,'.');if(!ext)continue;
        int apk=!strcasecmp(ext,".apk");if(!apk && strcasecmp(ext,".obb"))continue;
        /* Chosen base candidates are never replaced by this search. DLC OBBs
         * still receive their independent full discovery/mount pass below. */
        if(apk ? inputs[0][0] : (inputs[1][0] && inputs[2][0]))continue;
        char path[512];uint32_t size;
        if(snprintf(path,sizeof(path),"%s%s",directory,ent->d_name)>=(int)sizeof(path) || !regular_size(path,&size))continue;
        for(unsigned i=0;i<3;i++)if(size==input_sizes[i] && (apk==(i==0)) && !inputs[i][0])
            snprintf(inputs[i],sizeof(inputs[i]),"%s",path);
        if(base_inputs_complete())break;
    }
    closedir(d);
}

static void organize_base_obb(unsigned which) {
    const char *name=strrchr(inputs[which],'/');char dest[512];struct stat st;
    if(!strncmp(inputs[which],CHAPTERS,strlen(CHAPTERS)) ||
       !strncmp(inputs[which],LEGACY_CHAPTERS,strlen(LEGACY_CHAPTERS)))return;
    /* Put base files with chapter 1, keeping user content separately removable
     * from the internal runtime and cache. Existing destinations are untouched. */
    if(snprintf(dest,sizeof(dest),CHAPTERS "chapter01/%s",name?name+1:inputs[which])>=(int)sizeof(dest))return;
    if(stat(dest,&st)==0 || rename(inputs[which],dest)!=0)return;
    snprintf(inputs[which],sizeof(inputs[which]),"%s",dest);
    /* The verified bytes have only moved within ux0. Refresh native metadata in
     * the receipt so a rename never triggers an 814 MB hash at the next boot. */
    char path[128];Receipt r;
    snprintf(path,sizeof(path),RUNTIME "verified-%u.bin",which);
    FILE *f=fopen(path,"rb");int ok=f && fread(&r,1,sizeof(r),f)==sizeof(r);if(f)fclose(f);
    if(ok && stat(dest,&st)==0){r.mtime=st.st_mtime;r.ctime=st.st_ctime;(void)file_save_atomic(path,(const uint8_t *)&r,sizeof(r));}
}

/* Why a download was skipped. Without this the player only sees "copy the
 * APK" after copying it. Shown under the errors that follow, and kept in
 * setup-report.txt (logging is compiled out of the release build). */
static char notes_en[600],notes_local[900],notes_new[900];   /* _new: not in the last report */
static unsigned note_count,zips_noted,new_notes;
static char last_report[8192]="\n";   /* the last start's notes, one per line */
static void read_last_report(void) {
    FILE *f=fopen(DATA_PATH "setup-report.txt","rb");
    const size_t n=f?fread(last_report+1,1,sizeof(last_report)-2,f):0;
    last_report[n+1]=0;if(f)fclose(f);
}
static void note(const char *format,...) __attribute__((format(printf,1,2)));
static void note(const char *format,...) {
    char en[300],local[400];va_list ap,copy;
    va_start(ap,format);va_copy(copy,ap);
    vsnprintf(en,sizeof(en),format,ap);vsnprintf(local,sizeof(local),mcsm_tr(format),copy);
    va_end(copy);va_end(ap);
    l_warn("SETUP: %s",en);
    char line[304];snprintf(line,sizeof(line),"\n%s\n",en);
    if(!strstr(last_report,line) && new_notes++<3) {
        const size_t n=strlen(notes_new);snprintf(notes_new+n,sizeof(notes_new)-n,"\n- %s",local);
    }
    if(note_count++<3) {
        size_t n=strlen(notes_en);snprintf(notes_en+n,sizeof(notes_en)-n,"\n- %s",en);
        n=strlen(notes_local);snprintf(notes_local+n,sizeof(notes_local)-n,"\n- %s",local);
    }
    FILE *f=fopen(DATA_PATH "setup-report.txt",note_count==1?"w":"a");
    if(f){fprintf(f,"%s\n",en);fclose(f);}
}
/* Adds the notes to a dialog text of n bytes, whole lines only, up to budget. */
static void notes_append(char *text,size_t n,size_t budget,const char *notes) {
    const char *title=mcsm_tr("What setup found:");
    if(!*notes || n>=budget)return;
    const unsigned count=notes==notes_new?new_notes:note_count;
    const char *report="\nux0:data/mcsm/setup-report.txt";
    const int more=count>3 || n+2+strlen(title)+strlen(notes)>budget;
    if(more && n+strlen(report)<=budget) {
        budget-=strlen(report);
    } else report="";
    if(n+2+strlen(title)>budget){strcpy(text+n,report);return;}
    n+=(size_t)sprintf(text+n,"\n\n%s",title);
    for(const char *line=notes;*line;) {
        const char *next=strstr(line+1,"\n- ");
        const size_t len=next?(size_t)(next-line):strlen(line);
        if(n+len>budget)break;
        memcpy(text+n,line,len);n+=len;text[n]=0;line+=len;
    }
    strcpy(text+n,report);
}
/* An error that may be caused by a skipped or damaged file: the notes go under
 * it. `number` is for the messages that name an episode. */
static void setup_error_numbered(const char *format,unsigned number) __attribute__((noreturn));
static void setup_error_numbered(const char *format,unsigned number) {
    static char en[1200],local[1024];
    char message[600],translated[600],sentence[600];
    const char *head=mcsm_tr(format);
    snprintf(message,sizeof(message),format,number);
    snprintf(translated,sizeof(translated),head,number);
    if(head==format){mcsm_sysdlg_sentence(message,sentence,sizeof(sentence));head=sentence;}
    else head=translated;
    if(note_count)snprintf(en,sizeof(en),"%.500s\n\nWhat setup found:%s",message,notes_en);
    else snprintf(en,sizeof(en),"%s",message);
    /* The system dialog holds 511 bytes with its closing line: notes are added
     * while they fit, so a long message in Russian or Chinese keeps its end. */
    const size_t budget=511-strlen(mcsm_tr("\n\nThe game will now close."));
    size_t n=(size_t)snprintf(local,sizeof(local),"%.600s",head);
    notes_append(local,n,budget,notes_local);
    mcsm_setup_error_text(en,local);
}
static void setup_error_noted(const char *message) __attribute__((noreturn));
static void setup_error_noted(const char *message) { setup_error_numbered(message,0); }
#define CUT_SHORT "%s was cut short or damaged while copying. Copy it again."
static int name_has(const char *name,const char *word) {
    for(const size_t n=strlen(word);*name;name++)if(!strncasecmp(name,word,n))return 1;
    return 0;
}
/* Chapter content stays in its user-owned folder. This boot-only index exposes
 * the original filenames to the engine without copying archives into assets/. */
typedef struct { char name[128], path[512]; uint32_t size; int64_t mtime; } ChapterFile;
static unsigned files_damaged,episodes_changed;   /* a bit per episode that got files */
static ChapterFile *chapter_files;
static unsigned chapter_file_count;
#define CHAPTER_LOOSE_MAX 2048u
static int chapter_file_cmp(const void *a,const void *b) {
    return strcmp(((const ChapterFile *)a)->name,((const ChapterFile *)b)->name);
}
static const ChapterFile *chapter_file_find(const char *name) {
    unsigned lo=0,hi=chapter_file_count;
    while(lo<hi) {
        unsigned mid=lo+(hi-lo)/2;int c=strcmp(name,chapter_files[mid].name);
        if(!c)return &chapter_files[mid];
        if(c<0)hi=mid;else lo=mid+1;
    }
    return NULL;
}
/* Pack numbers from loose_first on are single chapter files, in name order. */
static unsigned loose_first=PACK_MAX, loose_index[LOOSE_PACKS];
static atomic_uint loose_open, loose_clock, loose_used[LOOSE_PACKS];
static const char *pack_path(unsigned pack) {
    return pack>=loose_first ? chapter_files[loose_index[pack-loose_first]].path : inputs[pack];
}
static void loose_packs_add(void) {
    loose_first=pack_count;
    for(unsigned i=0;i<chapter_file_count && pack_count-loose_first<LOOSE_PACKS;i++) {
        const char *end=strrchr(chapter_files[i].name,'.');
        if(!end || strcmp(end,".ttarch2") || !chapter_files[i].size)continue;
        loose_index[pack_count-loose_first]=i;
        input_sizes[pack_count++]=chapter_files[i].size;
    }
}
static int loose_pack_find(const char *path) {
    const char *name=strrchr(path,'/');
    const ChapterFile *f=name ? chapter_file_find(name+1) : NULL;
    if(f && strcmp(f->path,path))f=NULL;
    /* A file shown under another name (see show_own_episode) */
    for(unsigned i=0;!f && name && i<chapter_file_count;i++)if(!strcmp(chapter_files[i].path,path))f=&chapter_files[i];
    if(!f)return 0;
    const unsigned at=(unsigned)(f-chapter_files);
    unsigned lo=0,hi=pack_count-loose_first;
    while(lo<hi){const unsigned mid=lo+(hi-lo)/2;if(loose_index[mid]<at)lo=mid+1;else hi=mid;}
    return lo<pack_count-loose_first && loose_index[lo]==at ? (int)(loose_first+lo) : 0;
}
static void chapter_folders_create(void) {
    for(unsigned i=1;i<=8;i++) {
        char path[192];snprintf(path,sizeof(path),CHAPTERS "chapter%02u/ready",i);
        if(!file_mkpath(path,0777))mcsm_setup_error("CANNOT CREATE THE CHAPTER FOLDERS IN UX0:DATA/MCSM/CHAPTERS.\nFREE SOME SPACE ON UX0, THEN REOPEN THE GAME.");
    }
    const char *readme=CHAPTERS "AUTO-SORT.txt";
    static const char text[]=
        "Drop extracted chapter downloads in mcsm, chapters, or any chapter01-08 folder.\n"
        "Whole com.telltalegames.minecraft100, files, Net and assets folders are scanned (up to 24 levels).\n"
        "Original episode filenames sort to chapter01-08. Keep the Lua descriptors with their archives.\n"
        "Byte-identical repeats and empty wrappers are cleaned. Different same-named files are never overwritten.\n"
        "Download metadata is preserved under assets/runtime/import-leftovers. Saves, mods and caches stay protected.\n"
        "ZIP downloads may stay zipped; extract RAR and 7z first. Leave APK/OBB files intact. Use complete Android PowerVR data.\n"
        "Close the game before changing files. Delete a chapter folder to remove its data.\n"
        "For episodes 2-8, copy whole folders or ZIPs to ux0:data/mcsm and open the game. No sorting needed.\n"
        "If anything is missing, see ux0:data/mcsm/setup-report.txt. Keep chapter01 and both base OBBs.\n";
    char previous[2048];FILE *f=fopen(readme,"rb");int replace=0;
    if(f) {
        size_t size=fread(previous,1,sizeof(previous),f);int complete=!ferror(f) && fgetc(f)==EOF;
        fclose(f);
        static const char owned[]="Drop extracted chapter downloads in mcsm, chapters, or any chapter01-08 folder.\n";
        replace=complete && (!size || (size>=sizeof(owned)-1 && !memcmp(previous,owned,sizeof(owned)-1))) &&
            (size!=sizeof(text)-1 || memcmp(previous,text,sizeof(text)-1));
    } else {struct stat st;replace=stat(readme,&st)<0 && errno==ENOENT;}
    if(replace && !file_save_atomic(readme,(const uint8_t *)text,sizeof(text)-1))
        mcsm_setup_error("COULD NOT WRITE UX0:DATA/MCSM/CHAPTERS/AUTO-SORT.TXT.\nFREE SOME SPACE ON UX0, THEN REOPEN THE GAME.");
}
static int chapter_name_cmp(const void *a,const void *b){return strcmp((const char *)a,(const char *)b);}
/* Early discovery of base inputs also works inside chapter01's download folder. */
static void discover_chapter_base(const char *dir,unsigned depth) {
    if(base_inputs_complete() || (base_runtime_ready && inputs[1][0] && inputs[2][0]))return;
    discover_inputs(dir);
    if(base_runtime_ready && inputs[1][0] && inputs[2][0])return;
    if(depth>=6 || base_inputs_complete())return;
    DIR *d=mcsm_content_opendir(dir);if(!d)return;unsigned walked=0;struct dirent *ent;
    while(!base_inputs_complete() && (ent=readdir(d))) {
        if(ent->d_name[0]=='.')continue;
        if((++walked&63u)==0)mcsm_setup_progress("FINDING GAME DATA",0,0);
        char path[512];struct stat st;
        if(snprintf(path,sizeof(path),"%s%s/",dir,ent->d_name)>=(int)sizeof(path))continue;
        if(stat(path,&st)==0 && S_ISDIR(st.st_mode))discover_chapter_base(path,depth+1);
    }
    closedir(d);
}
static void scan_chapter_tree(const char *dir,unsigned depth,char (*paths)[512],unsigned *count,unsigned max) {
    mcsm_setup_progress("CHECKING INSTALLED CHAPTERS",0,0);
    DIR *d=mcsm_content_opendir(dir);if(!d) {
        if(errno!=ENOENT) {
            int error=errno;
            
            mcsm_setup_errorf("COULD NOT READ CHAPTER FOLDER:\n%s\nERROR %d\nCHECK THIS PATH ON THE MEMORY CARD.",dir,error);
        }
        return;
    }
    unsigned walked=0;struct dirent *ent;
    while((ent=readdir(d))) {
        if(ent->d_name[0]=='.')continue;
        if((++walked&63u)==0)mcsm_setup_progress("CHECKING INSTALLED CHAPTERS",0,0);
        char path[512];struct stat st;
        if(snprintf(path,sizeof(path),"%s%s",dir,ent->d_name)>=(int)sizeof(path))
            mcsm_setup_error("CHAPTER PATH TOO LONG.\nMOVE CONTENT CLOSER TO ITS CHAPTER FOLDER.");
        if(stat(path,&st)<0) {
            mcsm_setup_errorf("COULD NOT READ A CHAPTER FILE:\n%s\n\nCOPY IT AGAIN OR DELETE IT, THEN REOPEN THE GAME.",path);
        }
        if(S_ISDIR(st.st_mode)) {
            if(depth>=6)mcsm_setup_error("CHAPTER FOLDERS ARE TOO DEEP.\nMOVE CONTENT CLOSER TO CHAPTER01-08.");
            size_t n=strlen(path);if(n+2>sizeof(path))mcsm_setup_error("CHAPTER PATH TOO LONG.\nMOVE CONTENT CLOSER TO ITS CHAPTER FOLDER.");
            path[n]='/';path[n+1]=0;scan_chapter_tree(path,depth+1,paths,count,max);continue;
        }
        if(!S_ISREG(st.st_mode))continue;
        const char *ext=strrchr(ent->d_name,'.');if(!ext)continue;
        if(mcsm_partial_name(ent->d_name)){note("%s is incomplete. Copy it again.",ent->d_name);continue;}
        if(!strcasecmp(ext,".apks") || !strcasecmp(ext,".apkm")){
            note("%s needs the full Android PowerVR 1.37 APK.",ent->d_name);continue;
        }
        if(!strcasecmp(ext,".rar") || !strcasecmp(ext,".7z") || !strcasecmp(ext,".failed")) {
            note("%s could not be unpacked: %s",ent->d_name,mcsm_tr("Unpack it on a PC."));continue;
        }
        if(!strcasecmp(ext,".apk") && inputs[0][0] && strcmp(path,inputs[0]) && !base_size(path,(uint64_t)st.st_size)) {
            note("%s is an extra copy. You can delete it.",ent->d_name);continue;
        }
        if(!strcasecmp(ext,".obb") || !strcasecmp(ext,".pack")) {
            if(!strcmp(path,inputs[1]) || !strcmp(path,inputs[2]))continue;
            if(base_size(path,(uint64_t)st.st_size)>0){note("%s is an extra copy. You can delete it.",ent->d_name);continue;}
            if(*count==max)mcsm_setup_error("TOO MANY CHAPTER CONTAINERS.\nKEEP ONE COPY OF EACH CHAPTER.");
            if(st.st_size>=0 && (uint64_t)st.st_size<=INT32_MAX)strcpy(paths[(*count)++],path);
        } else if(!strcasecmp(ext,".ttarch2") || !strcasecmp(ext,".lua")) {
            /* Same GPU-variant filter as the OBB importer. Downloads sometimes
             * include all Android variants; only PowerVR belongs in this port. */
            char lower[128];size_t len=strlen(ent->d_name);
            if(len>=sizeof(lower)) {
                mcsm_setup_errorf("A CHAPTER FILE NAME IS TOO LONG:\n%.120s...\n\nGIVE IT BACK ITS ORIGINAL NAME, THEN REOPEN THE GAME.",ent->d_name);
            }
            for(size_t k=0;k<=len;k++)lower[k]=(char)tolower((unsigned char)ent->d_name[k]);
            if(strstr(lower,"mali") || strstr(lower,"adreno"))continue;
            if(!st.st_size){note(CUT_SHORT,ent->d_name);files_damaged++;continue;}
            if(st.st_size<0 || st.st_size>INT32_MAX)
            {
                mcsm_setup_errorf("A CHAPTER FILE IS EMPTY OR TOO LARGE:\n%s\n\nCOPY IT AGAIN FROM THE ORIGINAL DOWNLOAD, THEN REOPEN THE GAME.",ent->d_name);
            }
            if(chapter_file_count==CHAPTER_LOOSE_MAX)mcsm_setup_error("TOO MANY LOOSE CHAPTER FILES (OVER 2048).\nREMOVE EXTRA COPIES AND MALI/ADRENO FILES FROM\nMCSM/CHAPTERS, THEN REOPEN THE GAME.");
            ChapterFile *f=&chapter_files[chapter_file_count++];
            /* The game asks for the original spelling; some FTP programs change it. */
            const char *known=mcsm_known_name(ent->d_name);
            strcpy(f->name,known?known:ent->d_name);strcpy(f->path,path);f->size=(uint32_t)st.st_size;f->mtime=st.st_mtime;
        }
    }
    closedir(d);
}
/* The episode of the chapter01..08 folder a file sits directly in, or 0. */
static unsigned folder_episode(const char *path) {
    const char *end=strrchr(path,'/');if(!end || end-path<9)return 0;
    const char *p=end-9;
    if(strncasecmp(p,"chapter0",8) || p[8]<'1' || p[8]>'8' || (p>path && p[-1]!='/'))return 0;
    return (unsigned)(p[8]-'0');
}
/* Episode 7's download carries its own MCSM_android_JesseMale105_dlog (its
 * badlands dialogue, also inside Minecraft107_data), different from Episode
 * 5's, and the engine sees one name per file. Two installed copies of a name
 * stopped the game at start. The one in another episode's folder is shown
 * with that folder's number, as ...JesseMale107_dlog, like Episodes 6 and 8
 * name theirs; Episode 5 keeps its own. */
static void show_own_episode(ChapterFile *f) {
    const unsigned named=mcsm_chapter_name_episode(f->name),folder=folder_episode(f->path);
    if(!named || !folder || folder==named)return;
    char shown[128];snprintf(shown,sizeof(shown),"%s",f->name);
    for(char *p=shown;*p;p++)
        if(p[0]=='1' && p[1]=='0' && p[2]==(char)('0'+named) && (p==shown || !isdigit((unsigned char)p[-1])) && (p[3]=='_' || p[3]=='.'))
            p[2]=(char)('0'+folder);
    _log_print(LT_INFO,"CHAPTERS: %s in chapter%02u is shown as %s",f->name,folder,shown);
    strcpy(f->name,shown);
}
/* Every episode file is checked once, when it arrives: first its stated length,
 * which shows a copy that was cut short, then, for the known release, its CRC.
 * checked-files.bin remembers what was checked by path, size and time. */
#define CHECKED RUNTIME "checked-files.bin"
typedef struct { uint64_t id; int64_t mtime; uint32_t size,good; } CheckedFile;
typedef struct { uint32_t magic,version,count,crc; } CheckedHead;
enum { CHECKED_MAGIC=0x4b48434d, CHECKED_MAX=CHAPTER_LOOSE_MAX+OBB_MAX };
static uint64_t check_total,check_done;
static void check_step(uint32_t bytes) {
    check_done+=bytes;
    mcsm_setup_task("CHECKING EPISODE FILES",check_done<check_total?check_done:check_total,check_total);
}
static uint64_t path_id(const char *path) {
    uint64_t h=0xcbf29ce484222325ull;
    for(;*path;path++)h=(h^(unsigned char)tolower((unsigned char)*path))*0x100000001b3ull;
    return h;
}
static int checked_save(const CheckedFile *list,unsigned count) {
    const size_t bytes=sizeof(CheckedHead)+count*sizeof(*list);
    unsigned char *out=malloc(bytes);if(!out)return 0;
    CheckedHead head={CHECKED_MAGIC,1,count,(uint32_t)mz_crc32(0,(const unsigned char *)list,count*sizeof(*list))};
    memcpy(out,&head,sizeof(head));memcpy(out+sizeof(head),list,count*sizeof(*list));
    const int ok=file_save_atomic(CHECKED,out,bytes);free(out);return ok;
}
static unsigned checked_load(CheckedFile *list) {
    CheckedHead head;FILE *f=fopen(CHECKED,"rb");if(!f)return 0;
    const int ok=fread(&head,1,sizeof(head),f)==sizeof(head) && head.magic==CHECKED_MAGIC && head.version==1 &&
        head.count<=CHECKED_MAX && fread(list,sizeof(*list),head.count,f)==head.count &&
        head.crc==(uint32_t)mz_crc32(0,(const unsigned char *)list,head.count*sizeof(*list));
    fclose(f);return ok?head.count:0;
}
static const char *base_name(const char *path) { const char *n=strrchr(path,'/');return n?n+1:path; }
/* 1 good, 0 differs from the known file, -1 could not be read. */
static int check_content(unsigned at) {
    McsmKnownFile known;uint32_t crc;
    if(at<chapter_file_count) {
        const ChapterFile *c=&chapter_files[at];
        const char *name=base_name(c->path),*ext=strrchr(name,'.');
        /* A script has no length of its own to check: another size is a warning. */
        if(!mcsm_known_file(name,c->size,&known))return !(ext && !strcasecmp(ext,".lua") && mcsm_known_name(name));
        return mcsm_file_crc(c->path,0,c->size,&crc,check_step)?crc==known.crc:-1;
    }
    const unsigned pack=CHAPTER_FIRST+at-chapter_file_count;
    for(unsigned i=0;i<entry_count;i++)if(entries[i].pack==pack && mcsm_known_file(entries[i].name,entries[i].size,&known)) {
        if(!mcsm_file_crc(inputs[pack],entries[i].offset,entries[i].size,&crc,check_step))return -1;
        if(crc!=known.crc)return 0;
    }
    return 1;
}
static void check_chapter_files(void) {
    const unsigned packs=pack_count>CHAPTER_FIRST?pack_count-CHAPTER_FIRST:0,count=chapter_file_count+packs;
    CheckedFile *old=calloc(CHECKED_MAX,sizeof(*old)),*now=calloc(count+1,sizeof(*now));
    unsigned char *fresh=calloc(count+1,1);
    if(!old || !now || !fresh || count>CHECKED_MAX){free(old);free(now);free(fresh);return;}
    struct stat st;
    /* A game that was already playing before this check existed is not read
     * through from end to end at the update; only the lengths are looked at. */
    const int adopted=stat(CHECKED,&st)<0 && errno==ENOENT && mcsm_setup_is_complete();
    const unsigned old_count=checked_load(old);
    unsigned changed=old_count!=count;
    check_total=check_done=0;
    for(unsigned i=0;i<count;i++) {
        const char *path=i<chapter_file_count?chapter_files[i].path:inputs[CHAPTER_FIRST+i-chapter_file_count];
        now[i].id=path_id(path);now[i].good=1;
        if(i<chapter_file_count){now[i].size=chapter_files[i].size;now[i].mtime=chapter_files[i].mtime;}
        else if(stat(path,&st)==0){now[i].size=(uint32_t)st.st_size;now[i].mtime=st.st_mtime;}
        /* Stable sort order on a normal boot. Fall back to the full lookup
         * if an install/removal shifted entries in the saved list. */
        unsigned k=i;
        if(k>=old_count || old[k].id!=now[i].id || old[k].size!=now[i].size || old[k].mtime!=now[i].mtime) {
            k=0;
            while(k<old_count && (old[k].id!=now[i].id || old[k].size!=now[i].size || old[k].mtime!=now[i].mtime))k++;
        }
        if(k<old_count){now[i].good=old[k].good;if(!now[i].good)note(CUT_SHORT,base_name(path));continue;}
        changed=1;
        if(i<chapter_file_count) {
            const unsigned folder=folder_episode(path);
            episodes_changed|=1u<<(folder?folder:mcsm_chapter_name_episode(base_name(path)));
        } else for(unsigned n=0;n<entry_count;n++)
            if(entries[n].pack==CHAPTER_FIRST+i-chapter_file_count)episodes_changed|=1u<<mcsm_chapter_name_episode(entries[n].name);
        const char *ext=strrchr(path,'.');
        /* Containers were checked when they were mounted. */
        const int whole=i<chapter_file_count && ext && !strcasecmp(ext,".ttarch2")?mcsm_archive_whole(path,now[i].size):1;
        if(whole<0){now[i].id=0;continue;}   /* not read: look again at the next start */
        if(whole!=1) {
            /* The game was playing with it before the update: say so, go on. */
            note(CUT_SHORT,base_name(path));now[i].good=0;
            if(!adopted)files_damaged++;
            continue;
        }
        /* A pack made here from a ZIP-form OBB was already read back. */
        fresh[i]=!adopted && !(i>=chapter_file_count && ext && !strcasecmp(ext,".pack"));
        if(fresh[i]){check_total+=now[i].size;now[i].id=0;}   /* not checked yet */
    }
    if(files_damaged)
        setup_error_noted("SOME EPISODE FILES WERE DAMAGED WHILE COPYING.\nCOPY THEM AGAIN. WITH FTP, SET THE TRANSFER TYPE TO BINARY\nAND WAIT FOR IT TO FINISH, OR USE USB.\nTHE FULL LIST IS IN UX0:DATA/MCSM/SETUP-REPORT.TXT.");
    uint64_t saved=0;
    for(unsigned i=0;i<count;i++) {
        if(fresh[i]) {
            const uint64_t before=check_done;
            const int good=check_content(i);
            check_done=before;check_step(now[i].size);
            const char *path=i<chapter_file_count?chapter_files[i].path:inputs[CHAPTER_FIRST+i-chapter_file_count];
            if(!good)note(CUT_SHORT,base_name(path));
            if(good<0)l_warn("SETUP: %s could not be read; checked again at the next start",path);
            else {now[i].id=path_id(path);now[i].good=(uint32_t)good;}
        }
        /* Closing the game halfway does not start the check from the beginning. */
        if(check_done-saved>(200u<<20)){(void)checked_save(now,count);saved=check_done;}
    }
    if(changed)(void)checked_save(now,count);
    free(old);free(now);free(fresh);
}
/* Names the known files an episode lacks. Episodes inside an OBB are complete. */
static unsigned note_missing(unsigned episode) {
    unsigned missing=0;McsmKnownFile known;
    for(unsigned k=0;k<entry_count;k++)if(entries[k].pack>=CHAPTER_FIRST && mcsm_chapter_name_episode(entries[k].name)==episode)return 0;
    /* The dialog has space for only a few names. Put the files the game
     * needs to start the episode before optional scripts and languages. */
    for(unsigned pass=0;pass<2;pass++)for(unsigned i=0;mcsm_known_at(i,&known);i++) {
        if(known.episode!=episode || name_has(known.name,"Amazon") || name_has(known.name,"_version_"))continue;
        unsigned core[9]={0};mcsm_chapter_core_add(known.name,core);
        if((core[episode]!=0)!=(pass==0))continue;
        int found=0;
        for(unsigned k=0;k<chapter_file_count && !found;k++)
            found=!strcasecmp(base_name(chapter_files[k].path),known.name) &&
                (mcsm_chapter_name_episode(known.name)==episode || folder_episode(chapter_files[k].path)==episode);
        if(!found){note("Episode %u: %s is missing.",episode,known.name);missing++;}
    }
    return missing;
}
static void prepare_chapters(void) {
    enum { SCAN_MAX=(OBB_MAX-CHAPTER_FIRST)*2 };
    char (*paths)[512]=calloc(SCAN_MAX,sizeof(*paths));
    chapter_files=calloc(CHAPTER_LOOSE_MAX,sizeof(*chapter_files));
    if(!paths || !chapter_files)mcsm_setup_error("NOT ENOUGH MEMORY TO SCAN THE CHAPTERS.\nREBOOT THE VITA, THEN REOPEN THE GAME.");
    unsigned count=0;
    scan_chapter_tree(CHAPTERS,0,paths,&count,SCAN_MAX);
    scan_chapter_tree(LEGACY_CHAPTERS,0,paths,&count,SCAN_MAX);
    qsort(chapter_files,chapter_file_count,sizeof(*chapter_files),chapter_file_cmp);
    unsigned shown=0;
    for(unsigned i=1;i<chapter_file_count;i++)if(!strcmp(chapter_files[i-1].name,chapter_files[i].name)) {
        ChapterFile *a=&chapter_files[i-1],*b=&chapter_files[i];
        const unsigned named=mcsm_chapter_name_episode(a->name);
        if(named && folder_episode(a->path)==named && folder_episode(b->path) && folder_episode(b->path)!=named){show_own_episode(b);++shown;}
        else if(named && folder_episode(b->path)==named && folder_episode(a->path) && folder_episode(a->path)!=named){show_own_episode(a);++shown;}
    }
    if(shown)qsort(chapter_files,chapter_file_count,sizeof(*chapter_files),chapter_file_cmp);
    for(unsigned i=1;i<chapter_file_count;i++)if(!strcmp(chapter_files[i-1].name,chapter_files[i].name)) {
        mcsm_setup_errorf("DUPLICATE CHAPTER FILE:\n%s\n\nKEEP ONLY ONE COPY IN CHAPTER01-08.",chapter_files[i].name);
    }
    if(!chapter_file_count){free(chapter_files);chapter_files=NULL;}
    else {
        ChapterFile *trimmed=realloc(chapter_files,chapter_file_count*sizeof(*chapter_files));
        if(trimmed)chapter_files=trimmed;
    }
    qsort(paths,count,sizeof(*paths),chapter_name_cmp);
    for(unsigned i=0;i<count;i++) {
        mcsm_setup_progress("PREPARING INSTALLED CHAPTERS",i,count);
        int already_mounted=0;
        for(unsigned j=CHAPTER_FIRST;j<pack_count;j++)if(!strcmp(inputs[j],paths[i]))already_mounted=1;
        if(already_mounted)continue;
        if(pack_count==OBB_MAX){free(paths);mcsm_setup_error("TOO MANY CHAPTER PACKS. KEEP AT MOST 29\nINSTALLED CHAPTER CONTAINERS.");}
        char mounted[512];
        if(!mcsm_chapter_prepare(paths[i],mounted,sizeof(mounted))) {
            
            /* paths[i] is in the message: no free before a call that never returns. */
            uint32_t size;
            if(regular_size(paths[i],&size) && mcsm_archive_whole(paths[i],size)!=1)note(CUT_SHORT,base_name(paths[i]));
            mcsm_setup_errorf("COULD NOT PREPARE CHAPTER:\n%s\n\nUSE A COMPLETE POWERVR CHAPTER OBB.\nCHECK FREE SPACE. THE INPUT WAS KEPT.",strrchr(paths[i],'/')+1);
        }
        int duplicate=0;for(unsigned j=CHAPTER_FIRST;j<pack_count;j++)if(!strcmp(inputs[j],mounted))duplicate=1;
        if(duplicate)continue;
        snprintf(inputs[pack_count],sizeof(inputs[0]),"%s",mounted);
        if(!regular_size(mounted,&input_sizes[pack_count]) || !mount_obb(pack_count,0)) {
            note(CUT_SHORT,base_name(mounted));
            free(paths);setup_error_noted("CHAPTER DATA IS INCOMPLETE OR UNSUPPORTED.\nREPLACE THE CHAPTER OBB IN MCSM/CHAPTERS.\nTHE ORIGINAL INPUT WAS KEPT.");
        }
        pack_count++;
        /* Only ZIP inputs converted into a complete, checked, mounted pack are
         * consumed. Original uncompressed OBBs are still streamed and stay put. */
        if(strcmp(paths[i],mounted)!=0 && remove(paths[i])!=0)
            l_warn("SETUP: chapter prepared; could not remove consumed ZIP %s",paths[i]);
    }
    if(count)mcsm_setup_progress("PREPARING INSTALLED CHAPTERS",count,count);
    check_chapter_files();
    _log_print(LT_INFO,"CHAPTERS: %u containers and %u loose files indexed in place",pack_count-CHAPTER_FIRST,chapter_file_count);
    free(paths);
}

/* ---- downloads inside the game folder --------------------------------------
 * r322: setup reads and changes ux0:data/mcsm only. The player puts the APK, the
 * OBBs, chapters and ZIPs there; nothing else on the card is searched or moved. */
enum { HAS_MODINFO=1, HAS_DESCRIPTION=2, HAS_CHAPTER=4, HAS_SUBMOD=8 };
static unsigned download_signs(const char *dir,unsigned depth) {
    DIR *d=opendir(dir);struct dirent *e;unsigned signs=0;
    while(d && (e=readdir(d))) {
        char path[512];struct stat st;
        if(e->d_name[0]=='.' || snprintf(path,sizeof(path),"%s/%s",dir,e->d_name)>=(int)sizeof(path) || stat(path,&st)<0)continue;
        if(S_ISDIR(st.st_mode)){if(depth<6)signs|=download_signs(path,depth+1);}
        else if(!strncasecmp(e->d_name,"modinfo",7))signs|=depth?HAS_SUBMOD:HAS_MODINFO;
        else {
            const char *ext=strrchr(e->d_name,'.');
            if(mcsm_chapter_name_episode(e->d_name) || (ext && (!strcasecmp(ext,".apk") ||
                !strcasecmp(ext,".obb") || !strcasecmp(ext,".zip") || !strcasecmp(ext,".xapk") ||
                !strcasecmp(ext,".pack"))))signs|=HAS_CHAPTER;
            else if(!strncasecmp(e->d_name,"_resdesc_",9))signs|=HAS_DESCRIPTION;
        }
    }
    if(d)closedir(d);
    return signs;
}
/* A ZIP in the game folder is unpacked and then removed; a player's own backup
 * kept there is not a download. */
static int backup_name(const char *name) {
    return name_has(name,"save") || name_has(name,"backup");
}
static int free_name(const char *base,char *out,size_t cap) {
    struct stat st;
    for(unsigned n=0;n<100;n++) {
        if(n?snprintf(out,cap,"%s (%u)",base,n+1)>=(int)cap:snprintf(out,cap,"%s",base)>=(int)cap)return 0;
        if(stat(out,&st)<0)return errno==ENOENT;
    }
    return 0;
}
/* Folders with the game's own files, the player's progress and mods. */
static int own_folder(const char *name) {
    static const char *const own[]={"mods","runtime","User","Temp","saves","savedata","cache","shadercache","logging","settings","replaced-saves"};
    for(unsigned i=0;i<sizeof(own)/sizeof(own[0]);i++)if(!strcasecmp(name,own[i]))return 1;
    return 0;
}
enum { MAX_ZIPS=16, MAX_ROUNDS=32 };
static char zips[MAX_ZIPS][512];
/* An unsupported XAPK or a ZIP that cannot be renamed stays in place.
 * Remember its exact path only during setup. Otherwise sixteen such files
 * can hide every later chapter, or an undeletable ZIP can install repeatedly. */
static char *deferred[MAX_ZIPS * MAX_ROUNDS];
static unsigned deferred_count;
static void defer_download(const char *path) {
    if (deferred_count >= MAX_ZIPS * MAX_ROUNDS) return;
    char *copy=malloc(strlen(path)+1);
    if (copy) deferred[deferred_count++]=strcpy(copy,path);
}
static void find_zips(const char *dir,unsigned depth,unsigned *count) {
    DIR *d=mcsm_content_opendir(dir);struct dirent *e;
    while(d && *count<MAX_ZIPS && (e=readdir(d))) {
        const char *ext=strrchr(e->d_name,'.');const size_t len=strlen(e->d_name);
        char path[512];struct stat st;
        if(e->d_name[0]=='.' || own_folder(e->d_name) || backup_name(e->d_name))continue;
        /* Game files have an extension of their own: no need to ask about each. */
        if(ext && (!strcasecmp(ext,".ttarch2") || !strcasecmp(ext,".lua") || !strcasecmp(ext,".obb") || !strcasecmp(ext,".pack")))continue;
        if(snprintf(path,sizeof(path),"%s%s",dir,e->d_name)>=(int)sizeof(path)-16 || stat(path,&st)<0)continue;
        if(S_ISDIR(st.st_mode)){if(depth<8){strcat(path,"/");find_zips(path,depth+1,count);}}
        else if(ext && ext!=e->d_name && len<200 && (!strcasecmp(ext,".zip") || !strcasecmp(ext,".xapk"))) {
            unsigned i=0;
            while(i<deferred_count && strcmp(deferred[i],path))i++;
            if(i==deferred_count)strcpy(zips[(*count)++],path);
        }
    }
    if(d)closedir(d);
}
static int same_tree(const char *a,const char *b,unsigned depth) {
    /* Every file of `a` is also in `b`; names starting with a dot are our marks. */
    DIR *d=depth<8?opendir(a):NULL;struct dirent *e;int same=d!=NULL;
    while(same) {
        errno=0;e=readdir(d);
        if(!e){if(errno)same=0;break;}
        char x[512],y[512];struct stat st;
        if(e->d_name[0]=='.')continue;
        same=snprintf(x,sizeof(x),"%s/%s",a,e->d_name)<(int)sizeof(x) && snprintf(y,sizeof(y),"%s/%s",b,e->d_name)<(int)sizeof(y) &&
            stat(x,&st)==0 && (S_ISDIR(st.st_mode)?same_tree(x,y,depth+1):mcsm_content_same_file(x,y));
    }
    if(d)closedir(d);
    return same;
}
/* Puts a folder that is a mod with the mods. An equal one there already, e.g.
 * from a start that was interrupted here, makes this one unnecessary. */
static void put_with_mods(const char *dir,const char *name) {
    char base[300],mod[512];struct stat st;
    if(snprintf(base,sizeof(base),DATA_PATH "mods/%s",name)>=(int)sizeof(base) || !file_mkpath(DATA_PATH "mods/ready",0777))return;
    if(stat(base,&st)==0 && same_tree(dir,base,0)){mcsm_remove_tree(dir);return;}
    if(free_name(base,mod,sizeof(mod)) && rename(dir,mod)==0)l_info("SETUP: %s is a mod; moved it to the mods",name);
}
/* The next folder in `dir` that may be looked into, or 0 at the end. */
static int next_folder(DIR *d,const char *dir,unsigned depth,char path[512]) {
    struct dirent *e;struct stat st;
    while(d && (e=readdir(d))) {
        if(e->d_name[0]=='.' || own_folder(e->d_name) || backup_name(e->d_name) || strlen(e->d_name)>=200 ||
           (!depth && (!strcasecmp(e->d_name,"chapters") || !strcasecmp(e->d_name,"assets"))) ||
           snprintf(path,512,"%s%s",dir,e->d_name)>=511 || stat(path,&st)<0 || !S_ISDIR(st.st_mode))continue;
        return 1;
    }
    return 0;
}
static void move_mod_folders(const char *dir,unsigned depth) {
    char path[512];struct stat st;
    /* One at a time: the folder is not read on while it changes. */
    for(unsigned n=0;n<64;n++) {
        DIR *d=mcsm_content_opendir(dir);int found=0;
        while(!found && next_folder(d,dir,depth,path))found=mcsm_content_has_modinfo(path);
        if(d)closedir(d);
        if(!found)break;
        put_with_mods(path,base_name(path));
        if(stat(path,&st)==0)break;   /* could not be moved; the sorter leaves it alone */
    }
    if(depth>=6)return;
    DIR *d=mcsm_content_opendir(dir);
    while(next_folder(d,dir,depth,path)) {
        if(mcsm_content_has_modinfo(path))continue;
        strcat(path,"/");move_mod_folders(path,depth+1);
    }
    if(d)closedir(d);
}
static void unpack_downloads(void) {
    char dest[512];
    read_last_report();
    (void)remove(DATA_PATH "setup-report.txt");   /* only this start's notes */
    /* Downloaded ZIPs: unpacked next to themselves, then the ZIP goes. A ZIP
     * that holds a mod is put with the mods instead. */
    unsigned count;
    move_mod_folders(DATA_PATH,0);
    /* Each handled ZIP is removed or renamed, so look again: there may be more,
     * or ZIPs inside the ones that were just unpacked. */
    for(unsigned round=0,handled=1;round<MAX_ROUNDS && handled;round++) {
    count=0;handled=0;
    find_zips(DATA_PATH,0,&count);
    if(count==MAX_ZIPS)handled=1;
    for(unsigned i=0;i<count;i++) {
        const char *zip=zips[i],*name=base_name(zip);
        char base[512];
        snprintf(base,sizeof(base),"%.*s",(int)(strrchr(zip,'.')-zip),zip);
        for(size_t n=strlen(base);n>(size_t)(name-zip)+1 && (base[n-1]=='.' || base[n-1]==' ');)base[--n]=0;
        /* A download called Temp.zip or User.zip must not create a save folder. */
        if(own_folder(base_name(base)))strcat(base," (download)");
        if(!free_name(base,dest,sizeof(dest))){
            note("%s could not be unpacked: %s",name,mcsm_tr("Unpack it on a PC."));
            defer_download(zip);continue;
        }
        int unusable=0;
        mcsm_mod_unzip_label("UNPACKING DOWNLOAD");
        const char *error=mcsm_mod_unzip(zip,dest,&unusable);
        mcsm_mod_unzip_label(NULL);
        if(error) {
            if(!unusable) {
                mcsm_setup_errorf("NOT ENOUGH FREE SPACE TO UNPACK\n%s\n\nFREE SOME SPACE ON UX0, OR UNPACK IT ON A PC.",name);
            }
            char failed[540];struct stat st;
            int renamed=0;
            for(unsigned n=1;n<100 && unusable==1;n++) {
                if(n==1)snprintf(failed,sizeof(failed),"%.511s.failed",zip);
                else snprintf(failed,sizeof(failed),"%.511s (%u).failed",zip,n);
                if(stat(failed,&st)==0)continue;
                if(errno==ENOENT && rename(zip,failed)==0)renamed=1;
                break;
            }
            if(!renamed)defer_download(zip);
            note("%s could not be unpacked: %s",name,mcsm_tr(error));zips_noted++;
            continue;
        }
        const unsigned signs=download_signs(dest,0);
        if((signs&HAS_MODINFO) || signs==HAS_DESCRIPTION) {
            put_with_mods(dest,base_name(base));
        } else if(signs&HAS_SUBMOD) {
            /* A single ZIP may contain mods beside episodes, the base APK
             * and more ZIPs. Move only explicit mod folders on this start. */
            char folder[512];snprintf(folder,sizeof(folder),"%.510s/",dest);
            move_mod_folders(folder,1);
        }
        /* Every file was checked against its CRC before the folder appeared. */
        if(remove(zip)!=0){defer_download(zip);l_warn("SETUP: unpacked %s, could not remove the ZIP",name);}
        else l_info("SETUP: unpacked %s",name);
        handled++; /* nested downloads also matter if the outer ZIP stayed */
    }
    }
    while(deferred_count)free(deferred[--deferred_count]);
}

/* ---- what is still needed -------------------------------------------------
 * Checked once, before anything is installed, so a first start names every
 * missing file instead of stopping at one of them per start. */
static const char *const base_names[3]={"APK (20 MB)","Main OBB (814 MB)","Patch OBB (4 MB)"};
static const char put_here[]=DATA_PATH "PUT GAME FILES HERE.txt";
/* Why a file that looks like a base file is not one of them. */
static void note_wrong_files(const char *dir,unsigned depth,int ready) {
    DIR *d=mcsm_content_opendir(dir);struct dirent *e;
    while(d && (e=readdir(d))) {
        char path[512];struct stat st;
        if(e->d_name[0]=='.' || snprintf(path,sizeof(path),"%s%s",dir,e->d_name)>=(int)sizeof(path)-1 || stat(path,&st)<0)continue;
        if(S_ISDIR(st.st_mode)) {
            /* Once the game is ready, chapters/ has been checked file by file. */
            if(depth<6 && !own_folder(e->d_name) && !backup_name(e->d_name) && !(ready && !depth && (!strcasecmp(e->d_name,"chapters") || !strcasecmp(e->d_name,"assets")))) {
                strcat(path,"/");note_wrong_files(path,depth+1,ready);
            }
            continue;
        }
        const char *ext=strrchr(e->d_name,'.');if(!ext)continue;
        const int apk=!strcasecmp(ext,".apk"),obb=!strcasecmp(ext,".obb");
        /* ".failed" is a ZIP an earlier start could not unpack. */
        if(mcsm_partial_name(e->d_name))note("%s is incomplete. Copy it again.",e->d_name);
        else if(!strcasecmp(ext,".apks") || !strcasecmp(ext,".apkm"))note("%s needs the full Android PowerVR 1.37 APK.",e->d_name);
        else if(!strcasecmp(ext,".rar") || !strcasecmp(ext,".7z") || (!ready && !zips_noted && !strcasecmp(ext,".failed")))note("%s could not be unpacked: %s",e->d_name,mcsm_tr("Unpack it on a PC."));
        else if(ready) {
            if(obb && !mcsm_chapter_container_episode(path))note("%s is incomplete, or not a PowerVR chapter.",e->d_name);
        }
        else if(apk?(uint64_t)st.st_size!=input_sizes[0]:obb && (uint64_t)st.st_size!=input_sizes[1] && (uint64_t)st.st_size!=input_sizes[2] &&
                !mcsm_chapter_container_episode(path)) {
            /* The original names carry the version: right name, wrong size = cut copy. */
            if(obb && (name_has(e->d_name,"main.40129") || name_has(e->d_name,"patch.40135")))note("%s is incomplete. Copy it again.",e->d_name);
            else note("%s is not one of these files.",e->d_name);
        }
    }
    if(d)closedir(d);
}
/* The game can start, but a chapter OBB that was cut short, an archive setup
 * cannot open or a ZIP that failed was left out. Say so once, and again only when
 * there is something new to say. */
static void notice_unused_files(void) {
    note_wrong_files(DATA_PATH,0,1);
    if(!new_notes)return;
    char text[600];
    const size_t n=(size_t)snprintf(text,sizeof(text),"%s",mcsm_tr("The game is ready, but some files in ux0:data/mcsm could not be used."));
    notes_append(text,n,511,notes_new);
    mcsm_setup_notice(text);
}
/* A full card is the one way a save can fail while the game goes on: a checkpoint is
 * a new file of 100-200 KB, and the backup of the next start needs the same again. */
static void notice_full_card(void) {
    uint64_t total=0,free_bytes=0;
    if(sceAppMgrGetDevInfo("ux0:",&total,&free_bytes)<0 || free_bytes>=8u*1024*1024)return;
    l_warn("SETUP: only %u KB free on ux0; saves may fail",(unsigned)(free_bytes/1024));
    mcsm_setup_notice(mcsm_tr("The memory card is almost full. Saving may fail. Free some space on it."));
}
static void guide_missing_files(const int missing[3]) __attribute__((noreturn));
static void guide_missing_files(const int missing[3]) {
    static const char readme[]=
        "Copy these files into this folder (ux0:data/mcsm), from your own Android copy\r\n"
        "of Minecraft: Story Mode, PowerVR version 1.37:\r\n\r\n"
        "- the APK: 19,835,654 bytes\r\n"
        "- main.40129.com.telltalegames.minecraft100.obb: 813,669,332 bytes\r\n"
        "- patch.40135.com.telltalegames.minecraft100.obb: 3,868,418 bytes\r\n\r\n"
        "You can also copy a ZIP or XAPK containing these files. Leave APK and OBB files intact.\r\n"
        "Episodes 2 to 8 are optional. Drop whole folders, OBBs or ZIPs here, now or later.\r\n"
        "Open the game to install everything. No sorting or renaming needed.\r\n"
        "If setup stops, see ux0:data/mcsm/setup-report.txt and replace the files it names.\r\n"
        "Use the full APK. Extract RAR, 7z and ZIPs of 2 GB or more on your PC.\r\n\r\n"
        "Copying over FTP: set the transfer type to Binary and wait until every file is\r\n"
        "finished. If setup says a file is damaged, copy it again, or use USB.\r\n\r\n"
        "Keep the OBBs after setup. The game plays straight from them.\r\n";
    uint32_t written;
    if(!regular_size(put_here,&written) || written!=sizeof(readme)-1)(void)file_save_atomic(put_here,(const uint8_t *)readme,sizeof(readme)-1);
    note_wrong_files(DATA_PATH,0,0);
    const int first=missing[0] && missing[1] && missing[2] && !mcsm_setup_is_complete();
    const char *head=first?"Welcome to Minecraft: Story Mode!\n\nCopy these files from your own Android copy (PowerVR, version 1.37):"
                          :"Some game files are missing from ux0:data/mcsm (PowerVR, version 1.37):";
    static char en[1400],local[1024];
    size_t a=(size_t)snprintf(en,sizeof(en),"%s",head),b=(size_t)snprintf(local,sizeof(local),"%s",mcsm_tr(head));
    for(unsigned i=0;i<3;i++) {
        const char *state=missing[i]?"missing":"found";
        a+=(size_t)snprintf(en+a,sizeof(en)-a,"\n- %s: %s",base_names[i],state);
        b+=(size_t)snprintf(local+b,sizeof(local)-b,"\n- %s: %s",mcsm_tr(base_names[i]),mcsm_tr(state));
    }
    if(note_count)snprintf(en+a,sizeof(en)-a,"\n\nWhat setup found:%s",notes_en);
    notes_append(local,b,511,notes_local);
    mcsm_setup_guide(en,local,
        "Use VitaShell (SELECT, USB or binary FTP) to copy everything to ux0:data/mcsm. Keep APK and OBB files intact. Optional episodes 2-8 can stay in folders or ZIPs. Reopen the game.");
}

void mcsm_data_prepare(void) {
    for(unsigned i=0;i<PACK_MAX;i++)pack_fds[i]=-1;
#ifdef DEBUG_SOLOADER
    /* Diagnostics only: tune/dialogtest shows the setup dialogs without
     * touching any file. */
    {
        struct stat t;
        if(stat(DATA_PATH "tune/dialogtest",&t)==0) {
            for(unsigned i=0;i<=100;i+=2){mcsm_setup_task("CHECKING MAIN OBB",i,100);sceKernelDelayThread(60000);}
            mcsm_setup_error("THIS IS A TEST MESSAGE FROM TUNE/DIALOGTEST.\nREMOVE THAT FOLDER TO PLAY.");
        }
    }
#endif
    /* The game folder is made first: on a first start it is what the player needs. */
    if(!file_mkpath(DATA_PATH "assets/ready",0777))
        mcsm_setup_error("CANNOT WRITE TO UX0:DATA/MCSM.\nCHECK THE MEMORY CARD AND FREE SPACE.");
    unpack_downloads();
    mcsm_content_migrate(DATA_PATH "assets/chapters",DATA_PATH "chapters");
    if(!file_mkpath(CHAPTERS "ready",0777))
        mcsm_setup_error("CANNOT WRITE TO UX0:DATA/MCSM.\nCHECK THE MEMORY CARD AND FREE SPACE.");
    struct stat st;
    /* Preferences may already have created the destination. Still carry an
     * older prepared runtime forward; preserve every conflicting file. */
    mcsm_content_migrate(DATA_PATH "runtime",DATA_PATH "assets/runtime");
    if(!file_mkpath(RUNTIME "ready",0777))mcsm_setup_error("CANNOT CREATE ASSETS/RUNTIME.\nCHECK FREE SPACE ON UX0.");
    packed_runtime=mcsm_runtime_pack_open(!runtime_pack_seen(0));
    base_runtime_ready=packed_runtime && mcsm_runtime_pack_complete();
    chapter_folders_create();
    char chapter_error[720];
    mcsm_content_base_check(base_copy_state);
    if(!mcsm_content_sort_chapters(DATA_PATH,chapter_error,sizeof(chapter_error))) {
        /* "REASON\nPATH\nNO EXISTING FILE WAS OVERWRITTEN." Translate the two
         * fixed lines, keep the path. */
        char reason[160]={0},localized[1024];
        const char *path=strchr(chapter_error,'\n');
        const char *tail=path?strchr(path+1,'\n'):NULL;
        if(path && tail && (size_t)(path-chapter_error)<sizeof(reason)) {
            memcpy(reason,chapter_error,(size_t)(path-chapter_error));
            snprintf(localized,sizeof(localized),"%s\n%.*s\n%s",mcsm_tr(reason),(int)(tail-path-1),path+1,mcsm_tr(tail+1));
            mcsm_setup_error_text(chapter_error,localized);
        }
        mcsm_setup_error(chapter_error);
    }
    discover_inputs(DATA_PATH "assets/");discover_inputs(DATA_PATH);
    /* Folder names do not select an episode; the actual archive names do.
     * This also accepts chapter1, Episode 1, and nested minecraft100 exports. */
    discover_chapter_base(CHAPTERS,0);
    discover_chapter_base(LEGACY_CHAPTERS,0);
    if(packed_runtime && inputs[0][0])packed_runtime=mcsm_runtime_pack_open(1);
    int apk_verified=0;
    int prepared=packed_runtime?mcsm_runtime_pack_complete():runtime_is_ready();
    int legacy=1;
    if(!packed_runtime && !prepared)for(unsigned i=0;i<5;i++) {
        const char *path=mcsm_data_library_path(libs[i]);uint32_t size;
        if(!path || !regular_size(path,&size) || !size)legacy=0;
    }
    /* Base OBBs, or episode 1 copied as loose files (sorted into chapter01). */
    uint32_t loose_size=0;
    const int loose_base=!inputs[1][0] && !inputs[2][0] &&
        ((regular_size(CHAPTERS "chapter01/MCSM_android_Minecraft101_data.ttarch2",&loose_size) && loose_size>16) ||
         (regular_size(DATA_PATH "assets/MCSM_android_Minecraft101_data.ttarch2",&loose_size) && loose_size>16));
    const int missing[3]={
        !inputs[0][0] && !packed_runtime && !prepared && (!legacy || stat(RUNTIME "ready.bin",&st)==0),
        !inputs[1][0] && !loose_base,!inputs[2][0] && !loose_base};
    if(missing[0] || missing[1] || missing[2])guide_missing_files(missing);
    /* Check every available base input before expanding the runtime.
     * Report a damaged batch together so one transfer can repair it. */
    unsigned bad_base=0;
    for(unsigned i=prepared?1:0;i<3;i++) {
        if(!inputs[i][0] || verify_base(i))continue;
        bad_base|=1u<<i;
        note(CUT_SHORT,base_name(inputs[i]));
    }
    if(bad_base&1u)setup_error_noted("THE APK IS NOT THE ANDROID POWERVR 1.37 VERSION,\nOR IT WAS DAMAGED WHILE COPYING.\nREPLACE IT IN UX0:DATA/MCSM, THEN REOPEN THE GAME.\nYOUR SAVES AND INPUT FILES WERE KEPT.");
    if(bad_base)setup_error_noted("A BASE OBB IS INCOMPLETE OR UNSUPPORTED.\nREPLACE IT WITH THE POWERVR MAIN/PATCH OBB.\nYOUR SAVES AND ORIGINAL FILES WERE KEPT.");
    if(!prepared && inputs[0][0]) {
        apk_verified=1;packed_runtime=0;
        uint64_t total=0,free_bytes=0;
        if(sceAppMgrGetDevInfo("ux0:",&total,&free_bytes)>=0 && free_bytes<24u*1024*1024)
            mcsm_setup_error("FREE AT LEAST 24 MB ON UX0 FOR SETUP.\nTHE BASE OBBS ARE STREAMED, NOT UNPACKED.");
        mcsm_setup_progress("INSTALLING GAME RUNTIME",0,APK_RUNTIME_BYTES);
        if(!prepare_apk())mcsm_setup_error("SETUP COULD NOT FINISH.\nFREE AT LEAST 24 MB ON UX0 AND REOPEN TO RETRY.\nIF IT FAILS AGAIN, COPY THE APK AGAIN: IT MAY BE DAMAGED.\nCOMPLETED FILES AND YOUR SAVES WERE KEPT.");
        prepared=1;packed_runtime=1;
    }
    if(inputs[1][0] || inputs[2][0]) {
        for(unsigned i=1;i<=2;i++)organize_base_obb(i);
        if(!mount_obb(1,111) || !mount_obb(2,34) || entry_count!=144)
            mcsm_setup_error("THE BASE OBBS COULD NOT BE READ.\nCOPY THE POWERVR MAIN AND PATCH OBBS AGAIN,\nTHEN REOPEN THE GAME.");
    }
    /* Older unpacked installs use the same clean library location, with a
     * per-file fallback if a rename is interrupted or refused. */
    if(!packed_runtime && !prepared)for(unsigned i=0;i<5;i++) {
        char src[128],dest[128];snprintf(src,sizeof(src),DATA_PATH "%s",libs[i]);snprintf(dest,sizeof(dest),RUNTIME "%s",libs[i]);
        if(stat(dest,&st)<0)(void)rename(src,dest);
    }
    if(!packed_runtime) {
        if(!prepared) {
            memset(&runtime_ready,0,sizeof(runtime_ready));
            for(unsigned i=0;i<5;i++)if(!remember_runtime_file(libs[i]))
                mcsm_setup_error("COULD NOT ORGANIZE RUNTIME LIBRARIES.\nCHECK FREE SPACE AND REOPEN THE GAME.");
        }
        const char *names[MCSM_RUNTIME_FILES];
        for(unsigned i=0;i<runtime_ready.count;i++)names[i]=runtime_ready.files[i].name;
        if(!mcsm_runtime_pack_build(names,runtime_ready.count,prepared))
            mcsm_setup_error("COULD NOT FINISH THE RUNTIME PACK.\nFREE AT LEAST 24 MB AND REOPEN TO RETRY.\nTHE ORIGINAL FILES AND SAVES WERE KEPT.");
        packed_runtime=1;
    }
    unsigned runtime_count=0;
    const McsmRuntimeEntry *runtime_files=mcsm_runtime_pack_entries(&runtime_count);
    snprintf(inputs[RUNTIME_SLOT],sizeof(inputs[0]),"%s",MCSM_RUNTIME_PACK);
    if(!regular_size(MCSM_RUNTIME_PACK,&input_sizes[RUNTIME_SLOT]))mcsm_setup_error("THE RUNTIME PACK COULD NOT BE READ.\nDELETE UX0:DATA/MCSM/ASSETS/RUNTIME/RUNTIME.PACK,\nCOPY THE POWERVR 1.37 APK INTO UX0:DATA/MCSM\nAND REOPEN THE GAME. YOUR SAVES ARE KEPT.");
    for(unsigned i=0;i<runtime_count;i++) {
        const McsmRuntimeEntry *r=&runtime_files[i];char name[128];
        int length;
        if(!strncmp(r->name,"assets/",7))length=snprintf(name,sizeof(name),"%s",r->name+7);
        else length=snprintf(name,sizeof(name),"runtime/%s",r->name);
        if(length<0 || (size_t)length>=sizeof(name))
            mcsm_setup_error("THE RUNTIME PACK IS DAMAGED.\nDELETE UX0:DATA/MCSM/ASSETS/RUNTIME/RUNTIME.PACK,\nCOPY THE POWERVR 1.37 APK INTO UX0:DATA/MCSM\nAND REOPEN THE GAME. YOUR SAVES ARE KEPT.");
        unsigned slot=0;for(;slot<entry_count;slot++)if(!strcmp(entries[slot].name,name))break;
        /* Base/patch archives retain their established precedence over APK assets. */
        if(slot<entry_count)continue;
        if(entry_count==ENTRY_MAX)mcsm_setup_error("TOO MANY GAME FILES WERE FOUND.\nREMOVE EXTRA COPIES AND MALI/ADRENO FILES FROM\nMCSM/ASSETS, THEN REOPEN THE GAME.");
        DataEntry *e=&entries[entry_count++];
        snprintf(e->name,sizeof(e->name),"%s",name);e->offset=r->offset;e->size=r->size;e->pack=RUNTIME_SLOT;
    }
    prepare_chapters();
    /* Loose minecraft100 exports need the same availability validation as
     * OBBs. Previously a lone data archive advertised an installed chapter,
     * then failed much later when its voice/mesh/animation files were needed. */
    unsigned chapter_cores[9]={0};
    for(unsigned i=0;i<entry_count;i++)if(entries[i].size>16)
        mcsm_chapter_core_add(entries[i].name,chapter_cores);
    for(unsigned i=0;i<chapter_file_count;i++) {
        const ChapterFile *loose=&chapter_files[i];
        if(loose->size>16)mcsm_chapter_core_add(loose->name,chapter_cores);
        for(unsigned j=0;j<entry_count;j++)if(entries[j].pack>=CHAPTER_FIRST &&
                !strcmp(entries[j].name,loose->name)) {
            mcsm_setup_errorf("DUPLICATE CHAPTER ASSET:\n%s\n\nKEEP ITS LOOSE COPY OR ITS CHAPTER OBB,\nTHEN REOPEN THE GAME.",loose->name);
        }
    }
    unsigned incomplete=0;
    for(unsigned episode=2;episode<=8;episode++)if(chapter_cores[episode] && chapter_cores[episode]!=31) {
        if(!incomplete)incomplete=episode;
        (void)note_missing(episode);
    }
    /* List every affected episode before stopping, so one transfer can fix them all. */
    if(incomplete)
        setup_error_numbered("CHAPTER %u IS INCOMPLETE.\nCOPY THE MISSING POWERVR FILES OR THE WHOLE EPISODE FOLDER TO UX0:DATA/MCSM.\nREOPEN THE GAME.",incomplete);
    /* Its descriptor arrived, none of its five archives did: not offered by the
     * menu (patch.c), so say why here. */
    for(unsigned episode=2;episode<=8;episode++)if(!chapter_cores[episode]) {
        char name[64];snprintf(name,sizeof(name),"_resdesc_50_Minecraft10%u_android-pvr.lua",episode);
        if(chapter_file_find(name))(void)note_missing(episode);
    }
    /* Playable, but something of it did not arrive. */
    for(unsigned episode=2;episode<=8;episode++)if((episodes_changed>>episode&1) && chapter_cores[episode]==31)(void)note_missing(episode);
    if(!inputs[1][0] && !inputs[2][0]) {
        const char *name="MCSM_android_Minecraft101_data.ttarch2";
        const ChapterFile *chapter=chapter_file_find(name);
        uint32_t n=0;char path[256];snprintf(path,sizeof(path),DATA_PATH "assets/%s",name);
        if((!regular_size(path,&n) || n<17) && (!chapter || chapter->size<17))
            mcsm_setup_error("BASE GAME DATA IS MISSING.\nCOPY THE MAIN AND PATCH OBBS INTO CHAPTER01\nOR MCSM/ASSETS.");
    }
    mcsm_ingame_settings_prepare();
    mcsm_prepare_mods();
    qsort(entries,entry_count,sizeof(entries[0]),entry_cmp);
    for(unsigned i=1;i<pack_count;i++)if(inputs[i][0]) {
        pack_fds[i]=open(inputs[i],O_RDONLY);
        pack_stat_valid[i]=stat(inputs[i],&pack_stats[i])==0;
    }
    const unsigned containers=pack_count-1;
    loose_packs_add();
    static unsigned pack_sizes[PACK_MAX];
    for(unsigned i=0;i<pack_count;i++)pack_sizes[i]=input_sizes[i];
    mcsm_load_memory_start(pack_sizes,pack_count);
    active=1;
    mcsm_android_files_cleanup();
    if(!mcsm_runtime_pack_cleanup())mcsm_setup_error("THE RUNTIME PACK COULD NOT BE VERIFIED.\nREOPEN TO RETRY, OR COPY THE ORIGINAL APK\nBACK TO MCSM. PREPARED FILES WERE KEPT.");
    if(prepared && inputs[0][0] && mcsm_runtime_pack_complete()) {
        /* APK bytes are no longer used after all required files were CRC-checked
         * and the durable manifest committed. OBB payloads remain in assets. */
        /* Discovery matches sizes, so authenticate even a later re-added APK
         * before consuming it. A same-size unrelated file must remain intact. */
        if(apk_verified || verify_input(0)) {
            if(remove(inputs[0])!=0)l_warn("SETUP: runtime ready; could not remove consumed APK %s",inputs[0]);
            else (void)remove(RUNTIME "verified-0.bin");
        } else note("%s is an extra copy. You can delete it.",base_name(inputs[0]));
    }
    if(!runtime_pack_seen(0))(void)runtime_pack_seen(1);
    (void)remove(put_here);
    notice_unused_files();
    notice_full_card();
    l_info("SETUP: %u virtual assets, %u data containers; loose mods take priority",entry_count,containers);
    mcsm_setup_complete();
    mcsm_setup_screen_close();
}

static const char *asset_relative(const char *path) {
    if(!path || strncmp(path,DATA_PATH,strlen(DATA_PATH)))return NULL;
    const char *p=path+strlen(DATA_PATH);
    while(*p=='/')p++;
    if(!strncmp(p,"assets/",7))p+=7;
    if(!safe_relative(p))return NULL;
    return p;
}

int mcsm_data_shared_pack(const char *physical_path) {
    if(!active || !physical_path)return 0;
    for(unsigned i=1;i<loose_first && i<pack_count;i++)
        if(pack_fds[i]>=0 && !strcmp(physical_path,inputs[i]))return (int)i;
    return loose_pack_find(physical_path);
}

/* Whoever holds PACK_REOPEN always lets go again; the card may keep it waiting for
 * seconds. Giving up after a tenth of one failed a read that only had to wait. */
#define PACK_PATIENCE_MS 30000u

static int pack_reader_enter(unsigned pack) {
    unsigned waits=0;
    for (;;) {
        unsigned state=atomic_load_explicit(&pack_readers[pack],memory_order_relaxed);
        if (!(state&PACK_REOPEN) && atomic_compare_exchange_weak_explicit(
                &pack_readers[pack],&state,state+1,memory_order_acquire,memory_order_relaxed)) return 1;
        if (state&PACK_REOPEN) {
            if (++waits>=PACK_PATIENCE_MS) return 0;
            sceKernelDelayThread(1000);
        }
    }
}

/* Keeps the number of open chapter files small: closes those unused longest.
 * Files being read are left alone; the next open tries again. */
static void loose_trim(unsigned keep,unsigned limit,int at_once) {
    while(atomic_load_explicit(&loose_open,memory_order_relaxed)>limit) {
        const unsigned now=atomic_load_explicit(&loose_clock,memory_order_relaxed);
        unsigned oldest=0,age=0;
        for(unsigned i=loose_first;i<pack_count;i++) {
            if(i==keep || atomic_load_explicit(&pack_fds[i],memory_order_relaxed)<0 ||
               atomic_load_explicit(&pack_readers[i],memory_order_relaxed))continue;
            const unsigned a=now-atomic_load_explicit(&loose_used[i-loose_first],memory_order_relaxed)+1u;
            if(a>age){age=a;oldest=i;}
        }
        unsigned idle=0;
        if(!oldest || !atomic_compare_exchange_strong_explicit(&pack_readers[oldest],&idle,PACK_REOPEN,
                memory_order_acquire,memory_order_relaxed))return;
        const int fd=atomic_exchange_explicit(&pack_fds[oldest],-1,memory_order_relaxed);
        if(fd>=0){(void)(at_once ? close(fd) : mcsm_close_later(fd));atomic_fetch_sub_explicit(&loose_open,1,memory_order_relaxed);}
        atomic_fetch_and_explicit(&pack_readers[oldest],~PACK_REOPEN,memory_order_release);
    }
}

/* OBBs stay open and share the console's limit of about 60 open files with these. */
static unsigned loose_limit(void) {
    const unsigned obbs=loose_first>CHAPTER_FIRST ? loose_first-CHAPTER_FIRST : 0;
    return obbs+8u<LOOSE_OPEN_MAX ? LOOSE_OPEN_MAX-obbs : 8u;
}
/* Files have run out (io.c): chapter files nobody is reading give theirs back. Their
 * next read opens them again. */
void mcsm_data_release_files(unsigned limit) {
    loose_trim(0,limit,1);
}

/* 0: failed. 1: there is a new descriptor, or another reader is getting one.
 * 2: a loose file was opened, and the caller already counts as its reader, so that
 * nobody can close it again before it was used. */
static int pack_reopen(unsigned pack,int failed_fd) {
    unsigned state=atomic_load_explicit(&pack_readers[pack],memory_order_relaxed);
    /* Another reader is already recovering this container. The retry below
     * acquires a reader only after that owner publishes the result. */
    for (;;) {
        if (state&PACK_REOPEN) return 1;
        if (atomic_compare_exchange_weak_explicit(&pack_readers[pack],&state,
                state|PACK_REOPEN,memory_order_acquire,memory_order_relaxed)) break;
    }
    /* Only the holder of PACK_REOPEN changes the descriptor: if it is no longer the
     * one that failed, another reader has already done this, and is reading. */
    if (atomic_load_explicit(&pack_fds[pack],memory_order_relaxed)!=failed_fd) {
        atomic_fetch_and_explicit(&pack_readers[pack],~PACK_REOPEN,memory_order_release);
        return 1;
    }
    unsigned waits=0;
    while (atomic_load_explicit(&pack_readers[pack],memory_order_acquire)!=PACK_REOPEN && waits++<PACK_PATIENCE_MS)
        sceKernelDelayThread(1000);
    int ok=0;
    if (atomic_load_explicit(&pack_readers[pack],memory_order_acquire)==PACK_REOPEN) {
        int fresh=asset_fd_open(pack_path(pack));
        struct stat st;
        if (fresh>=0 && fstat(fresh,&st)==0 && S_ISREG(st.st_mode) &&
            st.st_size==(off_t)input_sizes[pack] &&
            (!pack_stat_valid[pack] || st.st_mtime==pack_stats[pack].st_mtime)) {
            atomic_store_explicit(&pack_fds[pack],fresh,memory_order_relaxed);
            if(failed_fd>=0) {
                close(failed_fd); /* all old readers finished; new readers still gated */
                atomic_fetch_add_explicit(&pack_reopens,1,memory_order_relaxed);
            } else if(pack>=loose_first) atomic_fetch_add_explicit(&loose_open,1,memory_order_relaxed);
            ok=1;
        } else if (fresh>=0) close(fresh);
    }
    if (!ok) atomic_fetch_add_explicit(&pack_reopen_failures,1,memory_order_relaxed);
    else if (failed_fd<0 && pack>=loose_first) {
        atomic_fetch_sub_explicit(&pack_readers[pack],PACK_REOPEN-1u,memory_order_release);
        return 2;
    }
    atomic_fetch_and_explicit(&pack_readers[pack],~PACK_REOPEN,memory_order_release);
    return ok;
}

ssize_t mcsm_data_pread_physical(unsigned pack,void *buffer,size_t count,off_t offset) {
    if (pack<1 || pack>=pack_count) { errno=EBADF;return -1; }
    mcsm_lifecycle_wait_foreground();
    int first_error=0;
    for (unsigned attempt=0;attempt<2;++attempt) {
        if (!pack_reader_enter(pack)) { errno=first_error ? first_error : EIO;return -1; }
        int fd=atomic_load_explicit(&pack_fds[pack],memory_order_relaxed);
        if (pack>=loose_first) {
            /* Opened by its first reader, closed again when others need the handle. */
            for (unsigned opens=0;fd<0;++opens) {
                /* Just asked for: not the one another open should close to make room. */
                atomic_store_explicit(&loose_used[pack-loose_first],
                    atomic_fetch_add_explicit(&loose_clock,1,memory_order_relaxed),memory_order_relaxed);
                atomic_fetch_sub_explicit(&pack_readers[pack],1,memory_order_release);
                const int opened=opens<64 ? pack_reopen(pack,-1) : 0;
                if (!opened) { errno=EIO;return -1; }
                loose_trim(pack,loose_limit(),0);
                if (opened!=2 && !pack_reader_enter(pack)) { errno=EIO;return -1; }
                fd=atomic_load_explicit(&pack_fds[pack],memory_order_relaxed);
            }
            atomic_store_explicit(&loose_used[pack-loose_first],
                atomic_fetch_add_explicit(&loose_clock,1,memory_order_relaxed),memory_order_relaxed);
        }
        ssize_t result=pread(fd,buffer,count,offset);
        int error=errno;
        atomic_fetch_sub_explicit(&pack_readers[pack],1,memory_order_release);
        if (result>=0) return result;
        atomic_fetch_add_explicit(&pack_read_failures,1,memory_order_relaxed);
        if (attempt || (error!=EBADF && error!=ENODEV && error!=EIO)) { errno=error;return -1; }
        first_error=error;
        mcsm_lifecycle_wait_foreground();
        if (!pack_reopen(pack,fd)) { errno=error;return -1; }
    }
    errno=first_error;return -1;
}

void mcsm_data_recovery_snapshot(unsigned values[3]) {
    values[0]=atomic_load_explicit(&pack_read_failures,memory_order_relaxed);
    values[1]=atomic_load_explicit(&pack_reopens,memory_order_relaxed);
    values[2]=atomic_load_explicit(&pack_reopen_failures,memory_order_relaxed);
}

ssize_t mcsm_data_pread_pack(int pack,void *buffer,size_t count,off_t offset) {
    if(pack<1 || (unsigned)pack>=pack_count || ((unsigned)pack<loose_first && pack_fds[pack]<0)){errno=EBADF;return -1;}
    if(offset<0){errno=EINVAL;return -1;}
    if(!count)return 0;
    if(!buffer){errno=EFAULT;return -1;}
    if((uint64_t)offset>=input_sizes[pack])return 0;
    size_t remaining=input_sizes[pack]-(uint64_t)offset;
    if(count>remaining)count=remaining;
    uint32_t page_at=(uint32_t)offset&~(READ_PAGE_SIZE-1);
    unsigned within=(uint32_t)offset-page_at;
    if(count<=1024 && count<=READ_PAGE_SIZE-within) {
        unsigned slot=((page_at/READ_PAGE_SIZE)*0x9e3779b1u+(unsigned)pack*17u)&(READ_PAGE_COUNT-1);
        ReadPage *page=&read_pages[slot];unsigned unlocked=0;
        if(atomic_compare_exchange_strong_explicit(&page->locked,&unlocked,1,memory_order_acquire,memory_order_relaxed)) {
            if(page->pack!=(unsigned)pack || page->offset!=page_at || page->size<within+count) {
                if(mcsm_pack_read_try_cached((unsigned)pack,buffer,(unsigned)count,(unsigned)offset)) {
                    atomic_store_explicit(&page->locked,0,memory_order_release);
                    return (ssize_t)count;
                }
                size_t want=input_sizes[pack]-page_at;if(want>READ_PAGE_SIZE)want=READ_PAGE_SIZE;
                ssize_t got=mcsm_load_memory_read((unsigned)pack,page->bytes,(unsigned)want,page_at)
                    ? (ssize_t)want : mcsm_data_pread_physical((unsigned)pack,page->bytes,want,page_at);
                page->size=0;
                if(got>0){page->pack=(unsigned)pack;page->offset=page_at;page->size=(uint32_t)got;}
#ifdef DEBUG_SOLOADER
                atomic_fetch_add_explicit(&read_page_fills,1,memory_order_relaxed);
#endif
            } else {
#ifdef DEBUG_SOLOADER
                atomic_fetch_add_explicit(&read_page_hits,1,memory_order_relaxed);
#endif
            }
            int ready=page->size>=within+count;
            if(ready)memcpy(buffer,page->bytes+within,count);
            atomic_store_explicit(&page->locked,0,memory_order_release);
            if(ready)return (ssize_t)count;
            /* A short speculative fill is never reported as the requested read.
             * Retry its exact range through the native path and preserve errno. */
        }
    }
#ifdef DEBUG_SOLOADER
    atomic_fetch_add_explicit(&read_page_bypasses,1,memory_order_relaxed);
#endif
    return mcsm_pack_read_cached(pack_fds[pack],(unsigned)pack,input_sizes[pack],buffer,count,offset);
}
void mcsm_data_report_io(void) {
#ifdef DEBUG_SOLOADER
    l_info("LOADIO: pack small-read cache hit=%u fill=%u direct=%u (256 KiB, immutable containers only)",
        atomic_load_explicit(&read_page_hits,memory_order_relaxed),
        atomic_load_explicit(&read_page_fills,memory_order_relaxed),
        atomic_load_explicit(&read_page_bypasses,memory_order_relaxed));
#endif
}
static int lookup_missing(const char *path,char *physical,size_t cap,off_t *base,off_t *length) {
    if(!active)return 0;
    const char *name=asset_relative(path); if(!name)return 0;
    const char *source=NULL; uint32_t offset=0,size=0;
    unsigned lo=0,hi=entry_count;
    while(lo<hi) { unsigned mid=lo+(hi-lo)/2; int c=strcmp(name,entries[mid].name);
        if(!c){source=inputs[entries[mid].pack];offset=entries[mid].offset;size=entries[mid].size;break;}
        if(c<0)hi=mid;else lo=mid+1;
    }
    const ChapterFile *chapter=chapter_file_find(name);
    if(chapter){source=chapter->path;offset=0;size=chapter->size;}
    char runtime_path[544];
    if(source==inputs[RUNTIME_SLOT] && !strncmp(path,DATA_PATH "assets/",strlen(DATA_PATH "assets/")) &&
       strncmp(name,"runtime/",8)!=0 &&
       snprintf(runtime_path,sizeof(runtime_path),RUNTIME "assets/%s",name)<(int)sizeof(runtime_path) && regular_size(runtime_path,&size)) {
        source=runtime_path;offset=0;
    }
    if(!source) {
        if(!strcmp(name,"main.40129.com.telltalegames.minecraft100.obb")){source=inputs[1];size=input_sizes[1];}
        else if(!strcmp(name,"patch.40135.com.telltalegames.minecraft100.obb")){source=inputs[2];size=input_sizes[2];}
        else if(!strchr(name,'/') && snprintf(runtime_path,sizeof(runtime_path),RUNTIME "assets/%s",name)<(int)sizeof(runtime_path) && regular_size(runtime_path,&size))source=runtime_path;
    }
    if(!source || !source[0])return 0;
    if(strlen(source)>=cap){errno=ENAMETOOLONG;return 0;}
    memcpy(physical,source,strlen(source)+1); *base=(off_t)offset; *length=(off_t)size;return 1;
}
/* ★ EVERY PACKED-ASSET ACCESS PAYS ONE DOOMED CARD SYSCALL FIRST.
 * The loose-file probe below has to run before the in-memory index, because a
 * loose file (a mod, an imported chapter) must be able to override a packed one.
 * For an install with no loose overrides at all — the normal case — the probe
 * can therefore never succeed, and it is a memory-card stat or open per asset.
 * The 2026-11-01 device log put 29% of a 275s session under 11fps with single
 * simulation steps of 10-17s, of which asset_read explained only a third, and
 * these probes are invisible to asset_read because they read nothing.
 * Counted here (calls and time, nothing else changed) so the next log says
 * whether eliminating them is worth the risk of touching asset resolution. */
int mcsm_asset_resolve(const char *path,char *physical,size_t cap,off_t *base,off_t *length) {
    struct stat st;
    int present=stat(path,&st)==0;
    int error=errno;
    mcsm_perf_asset_probe(present);
    if(present) {
        if(!S_ISREG(st.st_mode)){errno=EISDIR;return -1;}
        if(st.st_size<0 || (uint64_t)st.st_size>INT32_MAX){errno=EOVERFLOW;return -1;}
        *base=0; *length=st.st_size;
        return 0;
    }
    errno=error;
    if(error!=ENOENT && error!=ENOTDIR)return -1;
    return lookup_missing(path,physical,cap,base,length) ? 1 : -1;
}

int mcsm_data_lookup(const char *path,char *physical,size_t cap,off_t *base,off_t *length) {
    if(!active || !path)return 0;
    struct stat st;
    const int present=stat(path,&st)==0;
    const int hard=!present && errno!=ENOENT && errno!=ENOTDIR;
    mcsm_perf_asset_probe(present);
    if(present || hard)return 0;
    return lookup_missing(path,physical,cap,base,length);
}
int mcsm_data_stat(const char *path,struct stat *st) {
    const int present=stat(path,st)==0;
    const int probe_errno=errno;
    mcsm_perf_asset_probe(present);
    if(present)return 0;
    return mcsm_data_stat_missing(path,st,probe_errno);
}
int mcsm_data_stat_missing(const char *path,struct stat *st,int native_error) {
    if(native_error!=ENOENT && native_error!=ENOTDIR){errno=native_error;return -1;}
    if(!path || !st){errno=EFAULT;return -1;}
    errno=native_error;
    char physical[544]; off_t base,length;
    if(!lookup_missing(path,physical,sizeof(physical),&base,&length))return -1;
    /* Mounted containers cannot change during a run. Reuse their boot metadata;
     * loose overrides above still get a current native stat on every query. */
    for(unsigned i=1;i<loose_first && i<pack_count;i++)if(pack_stat_valid[i] && !strcmp(physical,inputs[i])) {
        *st=pack_stats[i];st->st_size=length;st->st_blocks=((uint64_t)length+511u)/512u;return 0;
    }
    if(stat(physical,st)<0)return -1;
    st->st_size=length; st->st_blocks=((uint64_t)length+511u)/512u; return 0;
}
static int stream_read(void *cookie,char *buf,int size) {
    return (int)asset_vfd_read((int)(intptr_t)cookie,buf,(size_t)size);
}
static fpos_t stream_seek(void *cookie,fpos_t offset,int whence) {
    return (fpos_t)asset_vfd_lseek((int)(intptr_t)cookie,(off_t)offset,whence);
}
static int stream_close(void *cookie){return asset_vfd_close((int)(intptr_t)cookie);}
FILE *mcsm_data_fdopen(int fd) { return funopen((void *)(intptr_t)fd,stream_read,NULL,stream_seek,stream_close); }
FILE *mcsm_data_fopen(const char *path) {
    FILE *f=fopen(path,"rb");
    const int native_error=errno;
    mcsm_perf_asset_probe(f!=NULL);
    if(f || !active)return f;
    if(native_error!=ENOENT && native_error!=ENOTDIR)return NULL;
    char physical[544];off_t base,length;
    if(!lookup_missing(path,physical,sizeof(physical),&base,&length))return NULL;
    int fd=asset_vfd_open_resolved(physical,base,length); if(fd<0)return NULL;
    f=mcsm_data_fdopen(fd); if(!f)asset_vfd_close(fd);
    return f;
}

/* Each directory owns its snapshot and return entry. No global mutable cursor,
 * no change to the source archives, and no fake zero-byte placeholder files. */
struct McsmDataDirectory { DIR *native; struct dirent *items; size_t count,pos,capacity; };
static int dir_push(McsmDataDirectory *d,const char *name,unsigned char type) {
    for(size_t i=0;i<d->count;i++)if(!strcmp(d->items[i].d_name,name))return 1;
    if(strlen(name)>=sizeof(d->items[0].d_name)){errno=ENAMETOOLONG;return 0;}
    if(d->count==d->capacity) {
        if(d->capacity>SIZE_MAX/2/sizeof(*d->items)){errno=ENOMEM;return 0;}
        size_t capacity=d->capacity?d->capacity*2:32;
        struct dirent *grown=realloc(d->items,capacity*sizeof(*grown));if(!grown)return 0;
        d->items=grown;d->capacity=capacity;
    }
    struct dirent *e=&d->items[d->count++];memset(e,0,sizeof(*e));
    e->d_stat.st_mode=type==DT_DIR?(SCE_S_IFDIR|0777):(SCE_S_IFREG|0444);
    snprintf(e->d_name,sizeof(e->d_name),"%s",name);return 1;
}
static int dir_native(McsmDataDirectory *d,const char *path) {
    DIR *native=opendir(path);
    if(!native)return errno==ENOENT || errno==ENOTDIR?0:-1;
    int error=0;
    for(;;) {
        errno=0;struct dirent *e=readdir(native);
        if(!e){error=errno;break;}
        if(!dir_push(d,e->d_name,SCE_S_ISDIR(e->d_stat.st_mode)?DT_DIR:DT_REG)) {
            error=errno?errno:ENOMEM;break;
        }
    }
    if(closedir(native)<0 && !error)error=errno?errno:EIO;
    if(error){errno=error;return -1;}
    return 1;
}
static int dir_cmp(const void *a,const void *b){return strcmp(((const struct dirent *)a)->d_name,((const struct dirent *)b)->d_name);}
McsmDataDirectory *mcsm_data_opendir(const char *path) {
    if(!path){errno=EFAULT;return NULL;}
    McsmDataDirectory *d=calloc(1,sizeof(*d));if(!d)return NULL;
    size_t n=strlen(path);while(n && path[n-1]=='/')n--;
    static const char assets[]=DATA_PATH "assets";
    int virtual_assets=active && n==sizeof(assets)-1 && !memcmp(path,assets,n);
    if(!virtual_assets) {
        /* Keep normal save/chapter/legacy enumeration streaming and unchanged. */
        d->native=opendir(path);
        if(!d->native)goto fail;
        return d;
    }
    if(dir_native(d,path)<0 || dir_native(d,RUNTIME "assets")<0)goto fail;
    for(unsigned i=0;i<entry_count;i++)if(!strchr(entries[i].name,'/') && !dir_push(d,entries[i].name,DT_REG))goto fail;
    for(unsigned i=0;i<chapter_file_count;i++)if(!dir_push(d,chapter_files[i].name,DT_REG))goto fail;
    if(d->count>1)qsort(d->items,d->count,sizeof(d->items[0]),dir_cmp);
    return d;
fail: {const int error=errno;mcsm_data_closedir(d);errno=error;return NULL;}
}
struct dirent *mcsm_data_readdir(McsmDataDirectory *d) {
    if(d && d->native)return readdir(d->native);
    return d && d->pos<d->count?&d->items[d->pos++]:NULL;
}
int mcsm_data_closedir(McsmDataDirectory *d) {
    if(!d){errno=EBADF;return -1;}
    int rc=d->native?closedir(d->native):0;free(d->items);free(d);return rc;
}
