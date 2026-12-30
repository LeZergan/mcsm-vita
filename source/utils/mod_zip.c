/* Installs mods that were dropped in as a .zip, which is how people share them. */
#include "utils/mod_zip.h"
#include "utils/utils.h"
#include "utils/setup_screen.h"
#include "reimpl/miniz_zlib.h"
#include <psp2/appmgr.h>
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* A dotted name keeps a half-unpacked mod out of the catalog. */
#define WORK_DIR DATA_PATH "mods/.unpacking"
enum { CHUNK=64*1024, MAX_ENTRIES=4096, MAX_INDEX=1024*1024 };
static const char bad_zip[]="It is damaged. Copy it again.";
static const char no_space[]="Check free space.";
static const char no_memory[]="Not enough memory.";
static const char on_pc[]="Unpack it on a PC.";

static unsigned u16(const unsigned char *p) { return p[0]|((unsigned)p[1]<<8); }
static uint32_t u32(const unsigned char *p) { return u16(p)|((uint32_t)u16(p+2)<<16); }
static int read_at(FILE *f,void *p,size_t n,uint32_t at) {
    return !fseek(f,(long)at,SEEK_SET) && fread(p,1,n,f)==n;
}

static void remove_tree(const char *path,unsigned depth) {
    DIR *d=depth<12?opendir(path):NULL;
    if(d) {
        struct dirent *e;
        while((e=readdir(d))) {
            char child[512];struct stat st;
            if(!strcmp(e->d_name,".") || !strcmp(e->d_name,"..") ||
               snprintf(child,sizeof(child),"%s/%s",path,e->d_name)>=(int)sizeof(child) || stat(child,&st)<0)continue;
            if(S_ISDIR(st.st_mode))remove_tree(child,depth+1);else (void)remove(child);
        }
        closedir(d);
    }
    (void)rmdir(path);
}
void mcsm_remove_tree(const char *path) { remove_tree(path,0); }
static const char *unzip_label;
void mcsm_mod_unzip_label(const char *label) { unzip_label=label; }
void mcsm_mod_unzip_cleanup(void) {
    struct stat st;
    if(stat(WORK_DIR,&st)==0)remove_tree(WORK_DIR,0);
}

/* Names come from a stranger's file: no absolute paths, no drives, no "..". */
static int safe_name(char *name) {
    if(!*name || *name=='/' || *name=='\\')return 0;
    for(char *p=name;*p;p++) {
        if(*p=='\\')*p='/';
        if((unsigned char)*p<32 || strchr(":*?\"<>|",*p))return 0;
    }
    for(const char *p=name;p;p=strchr(p,'/')) {
        if(*p=='/')p++;
        if(*p=='/' || (p[0]=='.' && p[1]=='.' && (!p[2] || p[2]=='/')))return 0;
    }
    return 1;
}
/* Folder metadata that Windows and macOS add, and folder entries themselves. */
static int skip_name(const char *name) {
    const char *base=strrchr(name,'/');base=base?base+1:name;
    return !*base || *base=='.' || !strncmp(name,"__MACOSX/",9);
}

/* Makes one file of the ZIP. Tried twice, as one refusal by the card proves
 * nothing. If any other name can be made, this name is the problem. */
static FILE *create(const char *path,const char **error) {
    /* A second name can resolve to the same file on a case-insensitive
     * card. Do not overwrite the first member and then consume the ZIP. */
    struct stat existing;
    if(!stat(path,&existing)){*error=on_pc;return NULL;}
    if(errno!=ENOENT && errno!=ENOTDIR){*error=no_space;return NULL;}
    FILE *out=NULL;
    for(unsigned n=0;n<2 && !out;n++)if(file_mkpath(path,0777))out=fopen(path,"wb");
    if(out)return out;
    FILE *probe=fopen(WORK_DIR ".probe","wb");
    const int works=probe && fwrite("1",1,1,probe)==1;
    if(probe && !fclose(probe) && works)*error=on_pc;else *error=no_space;
    (void)remove(WORK_DIR ".probe");
    return NULL;
}
static const char *unpack_entry(FILE *in,uint32_t at,uint32_t packed,uint32_t size,uint32_t crc,
                                unsigned method,const char *path,unsigned char *buffers,
                                uint64_t finished,uint64_t total) {
    unsigned char head[30];
    if(!read_at(in,head,sizeof(head),at) || u32(head)!=0x04034b50)return bad_zip;
    if(fseek(in,(long)(at+30+u16(head+26)+u16(head+28)),SEEK_SET))return bad_zip;
    const char *refused=NULL;FILE *out=create(path,&refused);
    if(!out)return refused;
    unsigned char *src=buffers,*dst=buffers+CHUNK;
    uint32_t left=packed,done=0,sum=(uint32_t)mz_crc32(0,NULL,0);
    const char *error=NULL;
    mz_stream z;memset(&z,0,sizeof(z));
    const int deflated=method==8;
    if(deflated && mz_inflateInit2(&z,-MZ_DEFAULT_WINDOW_BITS)!=MZ_OK){fclose(out);return no_memory;}
    for(int status=MZ_OK;!error && (deflated?status!=MZ_STREAM_END:done<size);) {
        if(!deflated || (!z.avail_in && left)) {
            const size_t want=left<CHUNK?left:CHUNK;
            if(!want || fread(src,1,want,in)!=want){error=bad_zip;break;}
            left-=(uint32_t)want;z.next_in=src;z.avail_in=(mz_uint32)want;
        }
        size_t got;const unsigned char *from;
        if(deflated) {
            z.next_out=dst;z.avail_out=CHUNK;
            status=mz_inflate(&z,MZ_NO_FLUSH);
            if(status!=MZ_OK && status!=MZ_STREAM_END){error=bad_zip;break;}
            got=CHUNK-z.avail_out;from=dst;
            if(!got && status!=MZ_STREAM_END && !z.avail_in && !left){error=bad_zip;break;}
        } else {got=z.avail_in;from=src;}
        if(got>size-done){error=bad_zip;break;}
        sum=(uint32_t)mz_crc32(sum,from,got);
        if(got && fwrite(from,1,got,out)!=got)error=no_space;
        /* A single entry may be the entire main OBB. Feed the existing
         * rate-limited dialog throughout the transfer, even inside a file. */
        const uint32_t previous=done;
        done+=(uint32_t)got;
        if(!error && (previous>>20)!=(done>>20))
            mcsm_setup_task(unzip_label?unzip_label:"INSTALLING MOD",finished+done,total);
    }
    if(deflated)mz_inflateEnd(&z);
    if(fclose(out) && !error)error=no_space;
    if(!error && (done!=size || sum!=crc))error=bad_zip;
    return error;
}

const char *mcsm_mod_unzip(const char *zip,const char *dest,int *unusable) {
    const char *error=bad_zip;unsigned char *index=NULL,*buffers=NULL;
    struct stat whole;
    const char *suffix=strrchr(zip,'.');
    const int xapk=suffix && !strcasecmp(suffix,".xapk");
    mcsm_mod_unzip_cleanup();
    /* A failed cleanup must never merge two unrelated downloads. Keep
     * the input for another start if even one earlier entry is still here. */
    if(stat(WORK_DIR,&whole)==0 || errno!=ENOENT) {
        *unusable=2;
        return "Cleanup failed. Check the card and reopen the game.";
    }
    /* File positions are 32-bit here, so 2 GB and more cannot be read. That ZIP
     * is fine: "damaged, copy it again" would send the player round in circles. */
    if(stat(zip,&whole)==0 && (whole.st_size<0 || (uint64_t)whole.st_size>INT32_MAX)) {
        *unusable=xapk?2:1;return on_pc;
    }
    FILE *f=fopen(zip,"rb");if(!f){*unusable=xapk?2:1;return "It could not be opened.";}
    /* The end record sits in the last 22 bytes plus an optional comment. */
    static unsigned char tail[65557];
    if(fseek(f,0,SEEK_END))goto done;
    const long length=ftell(f);
    if(length<22)goto done;
    const size_t n=(size_t)length<sizeof(tail)?(size_t)length:sizeof(tail);
    if(!read_at(f,tail,n,(uint32_t)(length-(long)n)))goto done;
    long end=(long)n-22;
    while(end>=0 && u32(tail+end)!=0x06054b50)end--;
    if(end<0)goto done;
    const unsigned count=u16(tail+end+10);
    const uint32_t bytes=u32(tail+end+12),start=u32(tail+end+16);
    if(!count || count>MAX_ENTRIES || bytes>MAX_INDEX || (uint64_t)start+bytes>(uint64_t)length)goto done;
    index=malloc(bytes);buffers=malloc(2*CHUNK);
    if(!index || !buffers){error=no_memory;goto done;}
    if(!read_at(f,index,bytes,start))goto done;
    int has_game_apk=0;
    uint64_t total=0,finished=0;
    for(unsigned pass=0;pass<2;pass++) {
        uint32_t at=0;
        for(unsigned i=0;i<count;i++) {
            if(at+46>bytes || u32(index+at)!=0x02014b50)goto done;
            const unsigned char *e=index+at;
            const unsigned flags=u16(e+8),method=u16(e+10),name_size=u16(e+28);
            const uint32_t next=at+46+name_size+u16(e+30)+u16(e+32);
            if(next>bytes || next<at)goto done;
            char name[300],path[512];
            if(name_size>=sizeof(name))goto done;
            memcpy(name,e+46,name_size);name[name_size]=0;at=next;
            if(strlen(name)!=name_size || !safe_name(name))goto done;
            if(skip_name(name))continue;
            if(flags&1){error="It has a password.";goto done;}
            if(method!=0 && method!=8){error=on_pc;goto done;}
            if(u32(e+20)==~0u || u32(e+24)==~0u || u32(e+42)>=(uint32_t)length)goto done;
            if(snprintf(path,sizeof(path),"%s/%s",WORK_DIR,name)>=(int)sizeof(path))goto done;
            if(!pass){
                const char *ext=strrchr(name,'.');
                if(xapk && ext && !strcasecmp(ext,".apk") && u32(e+24)==19835654u)has_game_apk=1;
                total+=u32(e+24);continue;
            }
            mcsm_setup_task(unzip_label?unzip_label:"INSTALLING MOD",finished,total);
            const char *failed=unpack_entry(f,u32(e+42),u32(e+20),u32(e+24),u32(e+16),method,path,buffers,finished,total);
            if(failed){error=failed;goto done;}
            finished+=u32(e+24);
        }
        /* XAPK is a ZIP wrapper. Only expand a candidate for this game.
         * Normal APK and OBB identity checks still apply after extraction. */
        if(!pass && xapk && !has_game_apk){error=on_pc;goto done;}
        if(!pass && !total){error="It is empty.";goto done;}
        /* Ask before filling the card with files that would be removed again. */
        uint64_t card=0,available=0;
        if(!pass && sceAppMgrGetDevInfo("ux0:",&card,&available)>=0 && available<total+8u*1024*1024){error=no_space;goto done;}
    }
    /* A ZIP of one folder installs that folder, not a folder inside a folder. */
    char from[512]=WORK_DIR,only[256]={0};unsigned items=0;
    DIR *d=opendir(WORK_DIR);struct dirent *e;
    while(d && (e=readdir(d)))if(strcmp(e->d_name,".") && strcmp(e->d_name,".."))
        if(!items++)snprintf(only,sizeof(only),"%s",e->d_name);
    if(d)closedir(d);
    struct stat st;
    if(items==1) {
        snprintf(from,sizeof(from),"%s/%s",WORK_DIR,only);
        if(stat(from,&st)<0 || !S_ISDIR(st.st_mode))strcpy(from,WORK_DIR);
    }
    error=rename(from,dest)==0 || rename(from,dest)==0?NULL:no_space;
    if(!error) {
        mcsm_setup_task(unzip_label?unzip_label:"INSTALLING MOD",total,total);
        mcsm_mod_unzip_cleanup();
    }
done:
    fclose(f);free(index);free(buffers);
    if(error)mcsm_mod_unzip_cleanup();
    *unusable=!error || error==no_space?0:(error==no_memory || xapk)?2:1;
    return error;
}
