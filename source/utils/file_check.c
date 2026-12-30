/* Finds game files that were damaged or cut short while being copied. */
#include "utils/file_check.h"
#include "utils/episode_files.h"
#include <libdeflate.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

enum { PART=256*1024, KNOWN=sizeof(episode_files)/sizeof(episode_files[0]) };
static uint32_t le32(const unsigned char *p) {
    return p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);
}
int mcsm_archive_whole(const char *path,uint32_t size) {
    FILE *f=fopen(path,"rb");if(!f)return -1;
    unsigned char h[20],end[8];int whole=0;
    if(size<24)goto done;
    if(fread(h,1,sizeof(h),f)!=sizeof(h)){whole=-1;goto done;}
    if(!memcmp(h,"NCTT",4))whole=!le32(h+8) && le32(h+4)==size-12;
    else if(!memcmp(h,"ZCTT",4)) {
        /* Block size, block count, then count+1 positions; the last is the end. */
        const uint32_t count=le32(h+8);
        const uint64_t data=12+8*((uint64_t)count+1);
        if(count && data<=size && le32(h+12)==data && !le32(h+16)) {
            if(fseek(f,(long)(data-8),SEEK_SET) || fread(end,1,8,f)!=8)whole=-1;
            else whole=le32(end)==size && !le32(end+4);
        }
    } else if(!memcmp(h,"ECTT",4) || !memcmp(h,"PK\3\4",4))whole=1;   /* no plain length to compare */
    /* Space was set aside for the whole file, and the data never came. */
    else whole=le32(h) || le32(h+4) || le32(h+8) || le32(h+12)?2:0;
done:
    fclose(f);return whole;
}
int mcsm_file_crc(const char *path,uint32_t offset,uint32_t size,uint32_t *crc,void (*step)(uint32_t)) {
    unsigned char *part=malloc(PART);if(!part)return 0;
    const int fd=open(path,O_RDONLY);uint32_t sum=0,left=size;
    int ok=fd>=0 && lseek(fd,(off_t)offset,SEEK_SET)==(off_t)offset;
    while(ok && left) {
        const size_t want=left<PART?left:PART;
        const ssize_t got=read(fd,part,want);
        if(got<=0){ok=0;break;}
        sum=libdeflate_crc32(sum,part,(size_t)got);left-=(uint32_t)got;
        if(step)step((uint32_t)got);
    }
    if(fd>=0)close(fd);
    free(part);*crc=sum;return ok;
}
/* First row with this name in any letter case, or KNOWN. */
static unsigned known_first(const char *name) {
    unsigned lo=0,hi=KNOWN;
    while(lo<hi) {
        const unsigned mid=lo+(hi-lo)/2;
        if(strcasecmp(episode_files[mid].name,name)<0)lo=mid+1;else hi=mid;
    }
    return lo<KNOWN && !strcasecmp(episode_files[lo].name,name)?lo:KNOWN;
}
int mcsm_known_at(unsigned i,McsmKnownFile *out) {
    if(i>=KNOWN)return 0;
    *out=(McsmKnownFile){episode_files[i].name,episode_files[i].size,episode_files[i].crc,episode_files[i].episode};
    return 1;
}
int mcsm_known_file(const char *name,uint32_t size,McsmKnownFile *out) {
    for(unsigned i=known_first(name);i<KNOWN && !strcasecmp(episode_files[i].name,name);i++)
        if(episode_files[i].size==size)return mcsm_known_at(i,out);
    return 0;
}
const char *mcsm_known_name(const char *name) {
    const unsigned i=known_first(name);
    return i<KNOWN?episode_files[i].name:NULL;
}
int mcsm_copy_state(const char *path,const char *name,uint32_t size,void (*step)(uint32_t)) {
    McsmKnownFile known;uint32_t crc;
    const char *ext=strrchr(name,'.');
    if(!size)return MCSM_COPY_CUT;
    if(ext && (!strcasecmp(ext,".ttarch2") || !strcasecmp(ext,".obb") || !strcasecmp(ext,".pack"))) {
        const int whole=mcsm_archive_whole(path,size);
        if(whole!=1)return whole<0?MCSM_COPY_UNREAD:whole?MCSM_COPY_ODD:MCSM_COPY_CUT;
    } else if(mcsm_known_name(name) && !mcsm_known_file(name,size,&known))return MCSM_COPY_ODD;
    if(!mcsm_known_file(name,size,&known))return MCSM_COPY_WHOLE;
    if(!mcsm_file_crc(path,0,size,&crc,step))return MCSM_COPY_UNREAD;
    return crc==known.crc?MCSM_COPY_GOOD:MCSM_COPY_ODD;
}
int mcsm_partial_name(const char *name) {
    static const char *const ends[]={".filepart",".part",".partial",".crdownload",".download",".!ut",".tmp"};
    const char *ext=strrchr(name,'.');
    for(unsigned i=0;ext && i<sizeof(ends)/sizeof(ends[0]);i++)if(!strcasecmp(ext,ends[i]))return 1;
    return 0;
}
