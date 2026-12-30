/* Boot-only chapter ZIP conversion. No decompression or installer runs in the
 * gameplay read path. Preserve the input until a complete CRC-checked pack has
 * been committed and successfully mounted by game_data.c. */
#include "utils/chapter_import.h"
#include "utils/setup_screen.h"
#include "utils/utils.h"
#include "reimpl/miniz_zlib.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <sys/stat.h>
#include <unistd.h>
#include <limits.h>
#include <errno.h>
#include <fcntl.h>
#include <psp2/appmgr.h>

#define CHUNK 65536u
#define MAX_FILES 512u
/* Match the game's availability check, including the PowerVR mesh archive. */
void mcsm_chapter_core_add(const char *name,unsigned masks[9]) {
    static const char plain[]="MCSM_android_Minecraft10",pvr[]="MCSM_android-pvr_Minecraft10";
    static const char *suffixes[]={"_data.ttarch2","_txmesh.ttarch2","_anichore.ttarch2","_ms.ttarch2","_voice.ttarch2"};
    int mesh=!strncmp(name,pvr,sizeof(pvr)-1);
    if(!mesh && strncmp(name,plain,sizeof(plain)-1))return;
    const char *episode=name+(mesh?sizeof(pvr)-1:sizeof(plain)-1);
    if(*episode<'2' || *episode>'8')return;
    for(unsigned k=0;k<5;k++)if((mesh==(k==1)) && !strcmp(episode+1,suffixes[k])) {
        masks[*episode-'0']|=1u<<k;return;
    }
}
int mcsm_chapter_core_complete(const unsigned masks[9]) {
    unsigned found=0;
    for(unsigned episode=2;episode<=8;episode++) {
        if(masks[episode] && masks[episode]!=31)return 0;
        if(masks[episode]==31)found++;
    }
    return found!=0;
}
typedef struct {
    char name[128];
    uint32_t local,compressed,size,crc,offset;
    uint16_t method;
} ZipEntry;
static uint16_t u16(const unsigned char *p){return p[0]|((uint16_t)p[1]<<8);}
static uint32_t u32(const unsigned char *p){return u16(p)|((uint32_t)u16(p+2)<<16);}
static void put32(unsigned char *p,uint32_t v){for(unsigned i=0;i<4;i++)p[i]=v>>(i*8);}
static void put64(unsigned char *p,uint64_t v){put32(p,(uint32_t)v);put32(p+4,v>>32);}
static int read_at(FILE *f,void *p,size_t n,uint32_t off){return !fseek(f,off,SEEK_SET)&&fread(p,1,n,f)==n;}
static int is_asset(const char *name) {
    const char *ext=strrchr(name,'.');
    if(!ext || (strcasecmp(ext,".ttarch2") && strcasecmp(ext,".lua")))return 0;
    char lower[128];size_t n=strlen(name);if(!n || n>=sizeof(lower))return 0;
    for(size_t i=0;i<=n;i++)lower[i]=(char)tolower((unsigned char)name[i]);
    return !strstr(lower,"mali") && !strstr(lower,"adreno");
}
static int valid_path(const char *path) {
    if(!*path || *path=='/' || strchr(path,':') || strchr(path,'\\'))return 0;
    for(const char *p=path;*p;) {
        const char *end=strchr(p,'/');size_t n=end?(size_t)(end-p):strlen(p);
        if(!n || (n==1 && *p=='.') || (n==2 && p[0]=='.'&&p[1]=='.'))return 0;
        if(!end)break;
        p=end+1;
    }
    return 1;
}

unsigned mcsm_chapter_name_episode(const char *name) {
    /* Only game archive/resource-descriptor families; an arbitrary user file
     * with "102" in its name is not chapter data. Keep original names intact. */
    const char *ext=strrchr(name,'.');
    if(!ext || (strcasecmp(ext,".ttarch2") && strcasecmp(ext,".lua")))return 0;
    if(strncasecmp(name,"MCSM_android_",13) && strncasecmp(name,"MCSM_android-pvr_",17) &&
       strncasecmp(name,"_resdesc_",9) && strncasecmp(name,"_rescdesc_",10))return 0;
    if(!is_asset(name))return 0;
    unsigned found=0;
    for(const char *p=name;*p;p++) {
        if(p[0]!='1' || p[1]!='0' || p[2]<'1' || p[2]>'8')continue;
        if((p>name && isdigit((unsigned char)p[-1])) || (p[3]!='_' && p[3]!='.'))continue;
        unsigned episode=p[2]-'0';
        if(found && found!=episode)return 0;
        found=episode;
    }
    return found;
}

static unsigned single_core_episode(const unsigned cores[9]) {
    if(cores[1])return 0; /* Base/mixed bundles are not an individual DLC. */
    unsigned found=0;
    for(unsigned i=2;i<=8;i++)if(cores[i]) {
        if(found || cores[i]!=31)return 0;
        found=i;
    }
    return found;
}

static void sort_core_add(const char *name,unsigned cores[9]) {
    mcsm_chapter_core_add(name,cores);
    if(!strncmp(name,"MCSM_android_Minecraft101_",sizeof("MCSM_android_Minecraft101_")-1) ||
       !strncmp(name,"MCSM_android-pvr_Minecraft101_",sizeof("MCSM_android-pvr_Minecraft101_")-1))cores[1]=1;
}

unsigned mcsm_chapter_container_episode(const char *path) {
    /* Read only the directory, not hundreds of MB of archive data. Opaque or
     * multi-chapter containers stay where the user put them. The normal mount
     * path still checks all offsets and the importer still checks payload CRCs. */
    struct stat st;
    if(stat(path,&st)<0 || !S_ISREG(st.st_mode) || st.st_size<24 || st.st_size>INT32_MAX)return 0;
    FILE *f=fopen(path,"rb");if(!f)return 0;
    unsigned char h[46],*index=NULL;unsigned cores[9]={0},result=0;
    uint32_t size=(uint32_t)st.st_size;
    if(!read_at(f,h,24,0))goto done;
    if(!memcmp(h,"NCTT",4)) {
        uint32_t names=u32(h+16),count=u32(h+20);
        uint64_t declared=u32(h+4)|((uint64_t)u32(h+8)<<32);
        uint64_t bytes=(uint64_t)count*28+names,data_at=24+bytes;
        if(memcmp(h+12,"4ATT",4) || declared!=size-12 || !count || count>4096 ||
           !names || names>1024*1024 || data_at>size)goto done;
        index=malloc((size_t)bytes);
        if(!index || !read_at(f,index,(size_t)bytes,24))goto done;
        const char *table=(char *)index+count*28;
        for(unsigned i=0;i<count;i++) {
            const unsigned char *r=index+i*28;
            uint32_t at=((uint32_t)u16(r+24)<<16)|u16(r+26);
            uint64_t offset=u32(r+8)|((uint64_t)u32(r+12)<<32);
            if(at>=names || !memchr(table+at,0,names-at) || offset>size-data_at ||
               u32(r+16)>size-data_at-offset)goto done;
            const char *name=table+at;
            if(!valid_path(name) || strchr(name,'/') || strlen(name)>=128)goto done;
            if(u32(r+16)>16)sort_core_add(name,cores);
        }
    } else if(!memcmp(h,"PK\3\4",4)) {
        uint32_t tail=size<CHUNK+22?size:CHUNK+22;
        index=malloc(tail);if(!index || !read_at(f,index,tail,size-tail))goto done;
        int at=-1;
        for(int i=(int)tail-22;i>=0;i--)if(u32(index+i)==0x06054b50 &&
           (uint32_t)i+22+u16(index+i+20)==tail){at=i;break;}
        if(at<0)goto done;
        const unsigned char *e=index+at;
        unsigned count=u16(e+10);uint32_t pos=u32(e+16);
        uint64_t end=(uint64_t)pos+u32(e+12);
        if(u16(e+4) || u16(e+6) || u16(e+8)!=count || !count || count>4096 ||
           end>size-tail+(unsigned)at)goto done;
        for(unsigned i=0;i<count;i++) {
            char name[512];
            if((uint64_t)pos+46>end || !read_at(f,h,46,pos) || u32(h)!=0x02014b50)goto done;
            unsigned len=u16(h+28);uint64_t next=(uint64_t)pos+46+len+u16(h+30)+u16(h+32);
            if(!len || len>=sizeof(name) || next>end || !read_at(f,name,len,pos+46))goto done;
            name[len]=0;pos=(uint32_t)next;
            if(memchr(name,0,len) || !valid_path(name))goto done;
            const char *base=strrchr(name,'/');base=base?base+1:name;
            if(!is_asset(base))continue;
            if((u16(h+8)&1) || u16(h+34) || (u16(h+10)!=0 && u16(h+10)!=8) ||
               (uint64_t)u32(h+42)+30+u32(h+20)>size)goto done;
            if(u32(h+24)>16)sort_core_add(base,cores);
        }
        if(pos!=end)goto done;
    } else goto done;
    result=single_core_episode(cores);
done:
    free(index);fclose(f);return result;
}
static int write_entry(FILE *zip,FILE *out,const ZipEntry *e,uint32_t zip_size,
                       unsigned char *in,unsigned char *buf,uint64_t before,uint64_t total) {
    unsigned char h[30];
    if(!read_at(zip,h,sizeof(h),e->local) || u32(h)!=0x04034b50 || (u16(h+6)&1) || u16(h+8)!=e->method)return 0;
    uint64_t start=(uint64_t)e->local+30+u16(h+26)+u16(h+28);
    if(start+e->compressed>zip_size || fseek(zip,(long)start,SEEK_SET))return 0;
    mz_stream z={0};int ok=1,ended=0,initialized=0;
    if(e->method==8){initialized=mz_inflateInit2(&z,-15)==MZ_OK;if(!initialized)return 0;}
    uint32_t remaining=e->compressed,written=0;uint32_t crc=(uint32_t)mz_crc32(0,NULL,0);
    while(ok && !ended) {
        if(!z.avail_in && remaining) {
            unsigned n=remaining<CHUNK?remaining:CHUNK;
            if(fread(in,1,n,zip)!=n){ok=0;break;}remaining-=n;z.next_in=in;z.avail_in=n;
        }
        unsigned n;
        if(!e->method){n=z.avail_in;memcpy(buf,z.next_in,n);z.avail_in=0;ended=!remaining;}
        else {
            unsigned avail=z.avail_in;z.next_out=buf;z.avail_out=CHUNK;
            int rc=mz_inflate(&z,MZ_NO_FLUSH);n=CHUNK-z.avail_out;
            if(rc==MZ_STREAM_END)ended=1;
            else if(rc!=MZ_OK || (!n && avail==z.avail_in)){ok=0;break;}
        }
        if(n>e->size-written || fwrite(buf,1,n,out)!=n){ok=0;break;}
        written+=n;crc=(uint32_t)mz_crc32(crc,buf,n);
        mcsm_setup_progress("INSTALLING CHAPTER",before+written,total);
    }
    if(initialized)mz_inflateEnd(&z);
    return ok && ended && !remaining && !z.avail_in && written==e->size && crc==e->crc;
}

enum { CHAPTER_PACK_IO=-1, CHAPTER_PACK_ABSENT=0, CHAPTER_PACK_MATCH=1, CHAPTER_PACK_STALE=2 };
static void chapter_pack_header(unsigned char h[24],uint64_t total,uint32_t names,unsigned count) {
    memset(h,0,24);memcpy(h,"NCTT",4);put64(h+4,total-12);
    memcpy(h+12,"4ATT",4);put32(h+16,names);put32(h+20,count);
}
static void chapter_pack_record(unsigned char rec[28],const ZipEntry *entry,uint32_t name_at) {
    memset(rec,0,28);put64(rec+8,entry->offset);put32(rec+16,entry->size);
    rec[24]=name_at>>16;rec[25]=name_at>>24;rec[26]=name_at;rec[27]=name_at>>8;
}
static int chapter_read_exact(FILE *f,void *buffer,size_t size) {
    size_t got=fread(buffer,1,size,f);
    if(ferror(f))return CHAPTER_PACK_IO;
    return got==size?CHAPTER_PACK_MATCH:CHAPTER_PACK_STALE;
}
/* Match the source ZIP's exact generated directory and every payload CRC. This
 * is one readback pass for an existing pack, and the same pass before a newly
 * written stage may replace any generation or let the caller consume its ZIP. */
static int chapter_pack_readback(const char *path,const ZipEntry *entries,unsigned count,
                                 uint32_t names,uint64_t total,uint64_t bytes,unsigned char *buf,int sync_stage) {
    struct stat st;
    if(stat(path,&st)<0)return errno==ENOENT?CHAPTER_PACK_ABSENT:CHAPTER_PACK_IO;
    if(!S_ISREG(st.st_mode))return CHAPTER_PACK_IO;
    if(st.st_size<0 || (uint64_t)st.st_size!=total)return CHAPTER_PACK_STALE;
    FILE *f=fopen(path,sync_stage?"rb+":"rb");if(!f)return CHAPTER_PACK_IO;
    int result;unsigned char expected[28];uint32_t name_at=0;
    chapter_pack_header(expected,total,names,count);
    result=chapter_read_exact(f,buf,24);
    if(result!=CHAPTER_PACK_MATCH)goto finish;
    if(memcmp(buf,expected,24)){result=CHAPTER_PACK_STALE;goto finish;}
    for(unsigned i=0;i<count;i++) {
        chapter_pack_record(expected,&entries[i],name_at);
        name_at+=(uint32_t)strlen(entries[i].name)+1;
        result=chapter_read_exact(f,buf,28);
        if(result!=CHAPTER_PACK_MATCH)goto finish;
        if(memcmp(buf,expected,28)){result=CHAPTER_PACK_STALE;goto finish;}
    }
    for(unsigned i=0;i<count;i++) {
        size_t size=strlen(entries[i].name)+1;
        result=chapter_read_exact(f,buf,size);
        if(result!=CHAPTER_PACK_MATCH)goto finish;
        if(memcmp(buf,entries[i].name,size)){result=CHAPTER_PACK_STALE;goto finish;}
    }
    for(unsigned i=0;i<count;i++) {
        uint32_t left=entries[i].size,crc=(uint32_t)mz_crc32(0,NULL,0);
        while(left) {
            unsigned size=left<CHUNK?left:CHUNK;
            result=chapter_read_exact(f,buf,size);
            if(result!=CHAPTER_PACK_MATCH)goto finish;
            crc=(uint32_t)mz_crc32(crc,buf,size);left-=size;
            mcsm_setup_progress("RECOVERING CHAPTER",entries[i].offset+entries[i].size-left,bytes);
        }
        if(crc!=entries[i].crc){result=CHAPTER_PACK_STALE;goto finish;}
    }
    result=CHAPTER_PACK_MATCH;
    /* A recovered .new may come from a failed flush/sync. Complete its durable
     * write before publishing; normal live-pack readback stays read-only. */
    if(sync_stage && fsync(fileno(f))!=0)result=CHAPTER_PACK_IO;
finish:
    if(fclose(f)!=0)result=CHAPTER_PACK_IO;
    return result;
}
/* Sidecars from an interrupted/older import are not assumed disposable. Keep
 * them under an unused bounded name; a directory or metadata/rename error stops
 * this import without truncating or unlinking any candidate. Boot is the only
 * writer of this namespace, before native workers start. */
static int chapter_hold_file(const char *path,char *held,size_t cap) {
    struct stat st;
    for(unsigned i=1;i<=32;i++) {
        int size=snprintf(held,cap,"%s.held-%u",path,i);
        if(size<0 || (size_t)size>=cap)return 0;
        if(stat(held,&st)==0)continue;
        if(errno!=ENOENT)return 0;
        return rename(path,held)==0;
    }
    return 0;
}
/* An unfinished .new of this very chapter: power was cut, or the card was full,
 * while it was written. Only its own header, or part of it, is accepted. */
static int chapter_own_partial(const char *path,uint64_t total,uint32_t names,unsigned count) {
    unsigned char want[24],have[24];struct stat st;
    if(stat(path,&st)<0 || !S_ISREG(st.st_mode) || st.st_size<0 || (uint64_t)st.st_size>total)return 0;
    const size_t n=st.st_size<24?(size_t)st.st_size:24u;
    FILE *f=fopen(path,"rb");if(!f)return 0;
    const int read=fread(have,1,n,f)==n;fclose(f);
    chapter_pack_header(want,total,names,count);
    return read && !memcmp(have,want,n);
}
static int chapter_publish_pack(const char *candidate,const char *dest,const char *old,int dest_state) {
    if(dest_state==CHAPTER_PACK_ABSENT)return rename(candidate,dest)==0;
    char preserved[576];struct stat st;
    if(strcmp(candidate,old) && stat(old,&st)<0 && errno==ENOENT) {
        int size=snprintf(preserved,sizeof(preserved),"%s",old);
        if(size<0 || (size_t)size>=sizeof(preserved) || rename(dest,old)!=0)return 0;
    } else if(!chapter_hold_file(dest,preserved,sizeof(preserved)))return 0;
    if(rename(candidate,dest)==0)return 1;
    /* A failed publication keeps the verified candidate and prior generation.
     * Restore the old destination only into a still-absent name. */
    if(stat(dest,&st)<0 && errno==ENOENT)(void)rename(preserved,dest);
    return 0;
}
static int chapter_close_source(FILE **source) {
    FILE *f=*source;*source=NULL;
    int ok=!ferror(f);if(fclose(f)!=0)ok=0;return ok;
}

int mcsm_chapter_prepare(const char *source,char *mounted,size_t cap) {
    if(strlen(source)>=cap)return 0;
    struct stat st;if(stat(source,&st)<0 || !S_ISREG(st.st_mode) || st.st_size<24 || st.st_size>INT32_MAX)return 0;
    uint32_t size=st.st_size;FILE *f=fopen(source,"rb");if(!f)return 0;
    unsigned char magic[4];if(fread(magic,1,4,f)!=4){fclose(f);return 0;}
    if(!memcmp(magic,"NCTT",4)){int ok=chapter_close_source(&f);if(ok)strcpy(mounted,source);return ok;}
    if(memcmp(magic,"PK\3\4",4)){fclose(f);return 0;}
    char dest[544],tmp[552],old[552];
    if(snprintf(dest,sizeof(dest),"%s.pack",source)>=(int)sizeof(dest) || strlen(dest)>=cap){fclose(f);return 0;}
    snprintf(tmp,sizeof(tmp),"%s.new",dest);
    snprintf(old,sizeof(old),"%s.old",dest);
    ZipEntry *entries=calloc(MAX_FILES,sizeof(*entries));
    unsigned char *in=malloc(CHUNK+22),*buf=malloc(CHUNK);FILE *out=NULL;
    unsigned count=0,cores[9]={0};uint64_t bytes=0;uint32_t names=0;int ok=0;
    if(!entries || !in || !buf)goto finish;
    uint32_t tail=size<CHUNK+22?size:CHUNK+22,tail_at=size-tail;
    if(!read_at(f,in,tail,tail_at))goto finish;
    int eocd=-1;
    for(int i=(int)tail-22;i>=0;i--)if(u32(in+i)==0x06054b50 && (uint32_t)i+22+u16(in+i+20)==tail){eocd=i;break;}
    if(eocd<0)goto finish;
    unsigned char *e=in+eocd;
    if(u16(e+4)||u16(e+6)||u16(e+8)!=u16(e+10)||u16(e+10)==65535)goto finish;
    uint32_t pos=u32(e+16);uint64_t end=(uint64_t)pos+u32(e+12);unsigned records=u16(e+10);
    if(end>tail_at+(unsigned)eocd)goto finish;
    for(unsigned i=0;i<records;i++) {
        unsigned char h[46];char path[512];
        if((uint64_t)pos+46>end || !read_at(f,h,46,pos)||u32(h)!=0x02014b50)goto finish;
        unsigned len=u16(h+28);uint64_t next=(uint64_t)pos+46+len+u16(h+30)+u16(h+32);
        if(!len || len>=sizeof(path) || next>end || !read_at(f,path,len,pos+46))goto finish;
        path[len]=0;pos=(uint32_t)next;
        if(memchr(path,0,len) || !valid_path(path))goto finish;
        const char *name=strrchr(path,'/');name=name?name+1:path;
        if(!is_asset(name))continue;
        if(count==MAX_FILES || (u16(h+8)&1) || u16(h+34) || (u16(h+10)!=0 && u16(h+10)!=8) || !u32(h+24))goto finish;
        for(unsigned j=0;j<count;j++)if(!strcmp(entries[j].name,name))goto finish;
        ZipEntry *entry=&entries[count++];strcpy(entry->name,name);
        entry->local=u32(h+42);entry->compressed=u32(h+20);entry->size=u32(h+24);entry->crc=u32(h+16);entry->method=u16(h+10);
        if(entry->size>16)mcsm_chapter_core_add(name,cores);
        entry->offset=(uint32_t)bytes;bytes+=entry->size;names+=(uint32_t)strlen(name)+1;
        if(bytes>INT32_MAX)goto finish;
    }
    if(!count || pos!=end || !mcsm_chapter_core_complete(cores))goto finish;
    uint64_t data_at=24+(uint64_t)count*28+names,total=data_at+bytes;
    if(total>INT32_MAX)goto finish;
    int dest_state=chapter_pack_readback(dest,entries,count,names,total,bytes,buf,0);
    if(dest_state==CHAPTER_PACK_IO)goto finish;
    if(dest_state==CHAPTER_PACK_MATCH) {
        if(!chapter_close_source(&f))goto finish;
        strcpy(mounted,dest);ok=1;goto finish;
    }
    int staged=chapter_pack_readback(tmp,entries,count,names,total,bytes,buf,1);
    if(staged==CHAPTER_PACK_IO)goto finish;
    const char *candidate=NULL;
    if(staged==CHAPTER_PACK_MATCH)candidate=tmp;
    else {
        int previous=chapter_pack_readback(old,entries,count,names,total,bytes,buf,0);
        if(previous==CHAPTER_PACK_IO)goto finish;
        if(previous==CHAPTER_PACK_MATCH)candidate=old;
    }
    if(candidate) {
        if(!chapter_close_source(&f) || !chapter_publish_pack(candidate,dest,old,dest_state))goto finish;
        strcpy(mounted,dest);ok=1;goto finish;
    }
    /* Before the question about space: it may be what fills the card. */
    if(staged==CHAPTER_PACK_STALE && chapter_own_partial(tmp,total,names,count) && remove(tmp)==0)staged=CHAPTER_PACK_ABSENT;
    uint64_t capacity=0,free_bytes=0;
    if(sceAppMgrGetDevInfo("ux0:",&capacity,&free_bytes)>=0 && free_bytes<total+1024*1024)goto finish;
    if(staged==CHAPTER_PACK_STALE) {
        char held[576];if(!chapter_hold_file(tmp,held,sizeof(held)))goto finish;
    }
    int fd=open(tmp,O_WRONLY|O_CREAT|O_EXCL,0666);if(fd<0)goto finish;
    out=fdopen(fd,"wb");if(!out){close(fd);goto finish;}
    unsigned char h[24];chapter_pack_header(h,total,names,count);
    if(fwrite(h,1,24,out)!=24)goto finish;
    uint32_t name_at=0;
    for(unsigned i=0;i<count;i++) {
        unsigned char rec[28];chapter_pack_record(rec,&entries[i],name_at);
        name_at+=(uint32_t)strlen(entries[i].name)+1;
        if(fwrite(rec,1,28,out)!=28)goto finish;
    }
    for(unsigned i=0;i<count;i++){
        size_t n=strlen(entries[i].name)+1;
        if(fwrite(entries[i].name,1,n,out)!=n)goto finish;
    }
    mcsm_setup_progress("INSTALLING CHAPTER",0,bytes);
    for(unsigned i=0;i<count;i++)if(!write_entry(f,out,&entries[i],size,in,buf,entries[i].offset,bytes))goto finish;
    if(fflush(out) || fsync(fileno(out)))goto finish;
    {int rc=fclose(out);out=NULL;if(rc)goto finish;}
    if(chapter_pack_readback(tmp,entries,count,names,total,bytes,buf,0)!=CHAPTER_PACK_MATCH ||
       !chapter_close_source(&f) || !chapter_publish_pack(tmp,dest,old,dest_state))goto finish;
    strcpy(mounted,dest);ok=1;
finish:
    if(out && fclose(out)!=0)ok=0;
    free(entries);free(in);free(buf);
    if(f && fclose(f)!=0)ok=0;
    return ok;
}
