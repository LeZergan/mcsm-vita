/* A single uncompressed file replaces the prepared APK tree. Native libraries
 * and APK assets are bounded slices; no decompression or extraction at boot. */
#include "utils/runtime_pack.h"
#include "utils/setup_screen.h"
#include "utils/logger.h"
#include "reimpl/miniz_zlib.h"
#include <psp2/appmgr.h>
#include <stddef.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>

#define PACK_MAGIC 0x5052434du
#define COPY_CHUNK 65536u
typedef struct {
    uint32_t magic, version, count, complete, size;
    McsmRuntimeEntry files[MCSM_RUNTIME_FILES];
    uint32_t crc;
} RuntimePack;
_Static_assert(sizeof(McsmRuntimeEntry)==140,"runtime pack record ABI");
_Static_assert(sizeof(RuntimePack)==4504,"runtime pack header ABI");
static RuntimePack mounted;
static const char *const libraries[]={
    "libfmod.so","libfmodstudio.so","libSDL2.so","libGameEngine.so","libmain.so"
};

static int library_index(const char *name) {
    for(unsigned i=0;i<5;i++)if(!strcmp(name,libraries[i]))return (int)i;
    return -1;
}
static int valid_name(const char *name) {
    if(!memchr(name,0,128))return 0;
    if(library_index(name)>=0)return 1;
    if(strncmp(name,"assets/",7) || !name[7] || strchr(name,':') || strchr(name,'\\'))return 0;
    for(const char *p=name+7;*p;) {
        const char *end=strchr(p,'/');size_t n=end?(size_t)(end-p):strlen(p);
        if(!n || (n==1 && p[0]=='.') || (n==2 && p[0]=='.' && p[1]=='.'))return 0;
        if(!end)return 1;
        p=end+1;if(!*p)return 0;
    }
    return 0;
}
static int file_crc(FILE *f,uint32_t offset,uint32_t size,uint32_t *result,unsigned char *buffer) {
    if(fseek(f,(long)offset,SEEK_SET))return 0;
    mz_ulong crc=mz_crc32(0,NULL,0);
    while(size) {
        size_t n=size<COPY_CHUNK?size:COPY_CHUNK;
        if(fread(buffer,1,n,f)!=n)return 0;
        crc=mz_crc32(crc,buffer,n);size-=n;
    }
    *result=(uint32_t)crc;return 1;
}
static int read_pack(const char *path,RuntimePack *pack,int full) {
    struct stat st;
    if(stat(path,&st)<0 || !S_ISREG(st.st_mode) || st.st_size<(off_t)sizeof(*pack) || st.st_size>INT32_MAX)return 0;
    FILE *f=fopen(path,"rb");if(!f)return 0;
    int ok=0;unsigned char *buffer=NULL;
    if(fread(pack,1,sizeof(*pack),f)!=sizeof(*pack) || pack->magic!=PACK_MAGIC || pack->version!=1 ||
       !pack->count || pack->count>MCSM_RUNTIME_FILES || pack->complete>1 || pack->size!=st.st_size ||
       pack->crc!=(uint32_t)mz_crc32(0,(const unsigned char *)pack,offsetof(RuntimePack,crc)))goto finish;
    uint64_t end=sizeof(*pack);unsigned mask=0;
    for(unsigned i=0;i<pack->count;i++) {
        const McsmRuntimeEntry *e=&pack->files[i];
        if(!valid_name(e->name) || e->offset!=end || e->size>pack->size-end)goto finish;
        for(unsigned j=0;j<i;j++)if(!strcmp(e->name,pack->files[j].name))goto finish;
        int lib=library_index(e->name);
        if(lib>=0){if(!e->size)goto finish;mask|=1u<<lib;}
        else if(!pack->complete)goto finish;
        end+=e->size;
    }
    if(mask!=31 || end!=pack->size || (pack->complete && end-sizeof(*pack)!=MCSM_RUNTIME_BYTES))goto finish;
    if(full) {
        buffer=malloc(COPY_CHUNK);if(!buffer)goto finish;
        for(unsigned i=0;i<pack->count;i++) {
            const McsmRuntimeEntry *e=&pack->files[i];uint32_t crc;
            if(!file_crc(f,e->offset,e->size,&crc,buffer) || crc!=e->crc)goto finish;
        }
    }
    ok=1;
finish:
    free(buffer);if(ferror(f))ok=0;if(fclose(f))ok=0;return ok;
}

int mcsm_runtime_pack_open(int full) {
    memset(&mounted,0,sizeof(mounted));
    struct stat marker;
    full=full || stat(MCSM_RUNTIME_DIR "ready.bin",&marker)==0 || stat(MCSM_RUNTIME_DIR "pack-cleanup.bin",&marker)==0;
    if(read_pack(MCSM_RUNTIME_PACK,&mounted,full))return 1;
    /* A partial .new is never trusted. Recovery checks every payload CRC before
     * replacing an incomplete generation; the candidate remains until rename. */
    const char *const recovery[]={MCSM_RUNTIME_PACK ".new",MCSM_RUNTIME_PACK ".old"};
    for(unsigned i=0;i<2;i++)if(read_pack(recovery[i],&mounted,1)) {
        if(remove(MCSM_RUNTIME_PACK)!=0 && errno!=ENOENT)break;
        if(rename(recovery[i],MCSM_RUNTIME_PACK)==0)return 1;
        break;
    }
    memset(&mounted,0,sizeof(mounted));return 0;
}
int mcsm_runtime_pack_complete(void){return mounted.magic==PACK_MAGIC && mounted.complete;}
const McsmRuntimeEntry *mcsm_runtime_pack_entries(unsigned *count) {
    *count=mounted.magic==PACK_MAGIC?mounted.count:0;return mounted.files;
}

int mcsm_runtime_pack_build_stream(const McsmRuntimeEntry *files,unsigned count,
                                  McsmRuntimeWriter writer,void *context) {
    if(!files || !writer || !count || count>MCSM_RUNTIME_FILES)return 0;
    RuntimePack *pack=calloc(1,sizeof(*pack));FILE *out=NULL;int ok=0,cleanup=0;
    if(!pack)return 0;
    struct stat previous;
    if(stat(MCSM_RUNTIME_PACK,&previous)==0 || stat(MCSM_RUNTIME_PACK ".old",&previous)==0)cleanup=1;
    pack->magic=PACK_MAGIC;pack->version=1;pack->count=count;pack->complete=1;
    uint64_t total=sizeof(*pack);unsigned mask=0;
    for(unsigned i=0;i<count;i++) {
        const McsmRuntimeEntry *src=&files[i];McsmRuntimeEntry *e=&pack->files[i];
        if(!valid_name(src->name) || src->size>INT32_MAX-total)goto finish;
        for(unsigned j=0;j<i;j++)if(!strcmp(src->name,files[j].name))goto finish;
        *e=*src;e->offset=(uint32_t)total;total+=e->size;
        int lib=library_index(e->name);if(lib>=0){if(!e->size)goto finish;mask|=1u<<lib;}
        char path[544];struct stat st;snprintf(path,sizeof(path),MCSM_RUNTIME_DIR "%s",e->name);
        if(stat(path,&st)==0)cleanup=1;
        else if(errno!=ENOENT)goto finish;
    }
    if(mask!=31 || total-sizeof(*pack)!=MCSM_RUNTIME_BYTES)goto finish;
    pack->size=(uint32_t)total;
    uint64_t device_total=0,available=0;struct stat staged;
    if(sceAppMgrGetDevInfo("ux0:",&device_total,&available)>=0) {
        if(stat(MCSM_RUNTIME_PACK ".new",&staged)==0 && S_ISREG(staged.st_mode) && staged.st_size>0)available+=staged.st_size;
        if(available<total+1024*1024)goto finish;
    }
    if(cleanup) {
        const uint8_t marker=1;
        if(!file_save_atomic(MCSM_RUNTIME_DIR "pack-cleanup.bin",&marker,sizeof(marker)))goto finish;
    }
    out=fopen(MCSM_RUNTIME_PACK ".new","wb");if(!out)goto finish;
    if(fwrite(pack,1,sizeof(*pack),out)!=sizeof(*pack))goto finish;
    for(unsigned i=0;i<count;i++) {
        if(!writer(out,&pack->files[i],i,context) || ftell(out)!=(long)((uint64_t)pack->files[i].offset+pack->files[i].size))goto finish;
    }
    pack->crc=(uint32_t)mz_crc32(0,(const unsigned char *)pack,offsetof(RuntimePack,crc));
    if(fseek(out,0,SEEK_SET) || fwrite(pack,1,sizeof(*pack),out)!=sizeof(*pack) || fflush(out) || fsync(fileno(out)))goto finish;
    int closed=fclose(out);out=NULL;if(closed)goto finish;
    if(!read_pack(MCSM_RUNTIME_PACK ".new",pack,1))goto finish;
    if(rename(MCSM_RUNTIME_PACK ".new",MCSM_RUNTIME_PACK)!=0) {
        if(remove(MCSM_RUNTIME_PACK ".old")!=0 && errno!=ENOENT)goto finish;
        if(rename(MCSM_RUNTIME_PACK,MCSM_RUNTIME_PACK ".old")!=0 && errno!=ENOENT)goto finish;
        if(rename(MCSM_RUNTIME_PACK ".new",MCSM_RUNTIME_PACK)!=0)goto finish;
    }
    mounted=*pack;ok=1;
finish:
    if(out)fclose(out);
    free(pack);return ok;
}

int mcsm_runtime_pack_build(const char *const *names,unsigned count,int complete) {
    if(!count || count>MCSM_RUNTIME_FILES)return 0;
    RuntimePack *pack=calloc(1,sizeof(*pack));unsigned char *buffer=malloc(COPY_CHUNK);
    FILE *out=NULL;int ok=0;
    if(!pack || !buffer)goto finish;
    pack->magic=PACK_MAGIC;pack->version=1;pack->count=count;pack->complete=!!complete;
    uint64_t total=sizeof(*pack);
    for(unsigned i=0;i<count;i++) {
        McsmRuntimeEntry *e=&pack->files[i];char path[544];struct stat st;
        if(strlen(names[i])>=sizeof(e->name))goto finish;
        strcpy(e->name,names[i]);if(!valid_name(e->name))goto finish;
        snprintf(path,sizeof(path),MCSM_RUNTIME_DIR "%s",e->name);
        if(stat(path,&st)<0 || !S_ISREG(st.st_mode) || st.st_size<0 || (uint64_t)st.st_size>INT32_MAX-total)goto finish;
        e->offset=(uint32_t)total;e->size=(uint32_t)st.st_size;total+=e->size;
    }
    pack->size=(uint32_t)total;
    uint64_t device_total=0,available=0;struct stat staged;
    /* A previous partial output is reclaimed by fopen below. */
    if(sceAppMgrGetDevInfo("ux0:",&device_total,&available)>=0) {
        if(stat(MCSM_RUNTIME_PACK ".new",&staged)==0 && S_ISREG(staged.st_mode) && staged.st_size>0)available+=staged.st_size;
        if(available<total+1024*1024)goto finish;
    }
    const uint8_t cleanup=1;
    if(!file_save_atomic(MCSM_RUNTIME_DIR "pack-cleanup.bin",&cleanup,sizeof(cleanup)))goto finish;
    out=fopen(MCSM_RUNTIME_PACK ".new","wb");if(!out)goto finish;
    if(fwrite(pack,1,sizeof(*pack),out)!=sizeof(*pack))goto finish;
    uint64_t done=0;
    for(unsigned i=0;i<count;i++) {
        McsmRuntimeEntry *e=&pack->files[i];char path[544];
        snprintf(path,sizeof(path),MCSM_RUNTIME_DIR "%s",e->name);
        FILE *in=fopen(path,"rb");if(!in)goto finish;
        uint32_t left=e->size;mz_ulong crc=mz_crc32(0,NULL,0);int copied=1;
        while(left) {
            size_t n=left<COPY_CHUNK?left:COPY_CHUNK;
            if(fread(buffer,1,n,in)!=n || fwrite(buffer,1,n,out)!=n){copied=0;break;}
            crc=mz_crc32(crc,buffer,n);left-=n;done+=n;
            mcsm_setup_progress("ORGANIZING GAME FILES",done,total-sizeof(*pack));
        }
        if(fgetc(in)!=EOF || ferror(in))copied=0;
        if(fclose(in))copied=0;
        if(!copied)goto finish;
        e->crc=(uint32_t)crc;
    }
    pack->crc=(uint32_t)mz_crc32(0,(const unsigned char *)pack,offsetof(RuntimePack,crc));
    if(fseek(out,0,SEEK_SET) || fwrite(pack,1,sizeof(*pack),out)!=sizeof(*pack) || fflush(out) || fsync(fileno(out)))goto finish;
    int closed=fclose(out);out=NULL;if(closed)goto finish;
    if(!read_pack(MCSM_RUNTIME_PACK ".new",pack,1))goto finish;
    /* The complete verified staging file exists before any generation changes. */
    if(rename(MCSM_RUNTIME_PACK ".new",MCSM_RUNTIME_PACK)!=0) {
        if(remove(MCSM_RUNTIME_PACK ".old")!=0 && errno!=ENOENT)goto finish;
        if(rename(MCSM_RUNTIME_PACK,MCSM_RUNTIME_PACK ".old")!=0 && errno!=ENOENT)goto finish;
        if(rename(MCSM_RUNTIME_PACK ".new",MCSM_RUNTIME_PACK)!=0)goto finish;
    }
    mounted=*pack;ok=1;
finish:
    if(out)fclose(out);
    free(buffer);free(pack);return ok;
}

int mcsm_runtime_pack_cleanup(void) {
    if(mounted.magic!=PACK_MAGIC)return 0;
    struct stat marker;
    if(stat(MCSM_RUNTIME_DIR "ready.bin",&marker)<0 && stat(MCSM_RUNTIME_DIR "pack-cleanup.bin",&marker)<0)return 1;
    /* Recheck the pack after an interrupted cleanup before deleting a source. */
    RuntimePack checked;
    if(!read_pack(MCSM_RUNTIME_PACK,&checked,1) || memcmp(&checked,&mounted,sizeof(checked)))return 0;
    unsigned char *buffer=malloc(COPY_CHUNK);if(!buffer)return 1;
    int done=1;
    for(unsigned i=0;i<mounted.count;i++) {
        const McsmRuntimeEntry *e=&mounted.files[i];char path[544];struct stat st;
        snprintf(path,sizeof(path),MCSM_RUNTIME_DIR "%s",e->name);
        if(stat(path,&st)<0){if(errno!=ENOENT)done=0;continue;}
        /* Preserve unexpected or user-modified files as loose overrides. */
        if(!S_ISREG(st.st_mode) || st.st_size!=e->size)continue;
        FILE *f=fopen(path,"rb");uint32_t crc=0;
        if(!f){done=0;continue;}
        int read_ok=file_crc(f,0,e->size,&crc,buffer);
        if(ferror(f))read_ok=0;
        if(fclose(f))read_ok=0;
        /* An unreadable source needs another cleanup attempt; a successfully
         * read different CRC is an intentional loose override. */
        if(!read_ok){done=0;continue;}
        if(crc==e->crc && remove(path)!=0)done=0;
    }
    free(buffer);
    if(done) {
        (void)remove(MCSM_RUNTIME_DIR "ready.bin");
        (void)remove(MCSM_RUNTIME_DIR "ready.bin.old");
        (void)remove(MCSM_RUNTIME_DIR "pack-cleanup.bin");
        (void)remove(MCSM_RUNTIME_DIR "pack-cleanup.bin.old");
        (void)remove(MCSM_RUNTIME_DIR "verified-0.bin");
        (void)remove(MCSM_RUNTIME_PACK ".old");
        /* rmdir only removes an empty directory; mods/overrides remain intact. */
        (void)rmdir(MCSM_RUNTIME_DIR "assets");
    }
    return 1;
}
