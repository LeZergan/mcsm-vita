/* ☠ THE ARCHIVE NEVER TOUCHES THE SAVES. The engine's cloud code replaces and
 * deletes files by itself, so it only ever sees a copy of Save 1 in CLOUD. What
 * it brings back is used at the next start, when the player said so, and after
 * the old save went to REPLACED.
 * The engine lists that folder once and remembers what it compared, so there is
 * one comparison per start: copy, start the engine's part, compare. */
#include "utils/online_cloud.h"
#include "utils/online_account.h"
#include "utils/logger.h"
#include "utils/utils.h"
#include <psp2/appmgr.h>
#include <so_util/so_util.h>
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern so_module so_mod_gameengine;
#define SAVES DATA_PATH "Temp/"
#define CLOUD DATA_PATH "cloud/"
#define REPLACED DATA_PATH "replaced-saves/"
#define SWITCH DATA_PATH "assets/runtime/online/cloud-saves"
#define ACCEPTED DATA_PATH "assets/runtime/online/use-cloud-save"
/* There from the first file the archive sends until the player has chosen. The
 * engine's record then speaks of a save that is not in use here, and with it the
 * next comparison would replace the archive's. Without it, it asks. */
#define UNSETTLED DATA_PATH "assets/runtime/online/cloud-unsettled"
enum { MAX_FILES=128,NAME_SIZE=96 };
typedef struct { unsigned count;char name[MAX_FILES][NAME_SIZE]; } Files;
static int ready;
static Files sent;   /* only on this side before the comparison */
static uint64_t prepared;   /* content of CLOUD as this start left it */
static uint64_t left;       /* names, sizes and times of its files then */
static volatile int received;   /* the archive has sent something since then */

static int ends(const char *name,const char *tail) {
    const size_t n=strlen(name),t=strlen(tail);
    return n>t && !strcmp(name+n-t,tail);
}
static int belongs(const char *name) {
    return (!strncmp(name,"saveslot1.",10) || !strncmp(name,"_saveslot1_",11)) &&
           (ends(name,".bundle") || ends(name,".estore") || ends(name,".epage"));
}
/* 0 when the folder could not be read whole: then nothing may be decided. */
static int list(const char *folder,Files *files) {
    files->count=0;
    DIR *dir=opendir(folder);if(!dir)return 0;
    int whole=1;
    for(struct dirent *e;(e=readdir(dir));)if(belongs(e->d_name)) {
        if(files->count==MAX_FILES || strlen(e->d_name)>=NAME_SIZE){whole=0;break;}
        snprintf(files->name[files->count++],NAME_SIZE,"%s",e->d_name);
    }
    closedir(dir);
    return whole;
}
static int has(const Files *files,const char *name) {
    for(unsigned i=0;i<files->count;i++)if(!strcmp(files->name[i],name))return 1;
    return 0;
}
static int complete(const Files *files) { return has(files,"saveslot1.bundle"); }
static int same(const char *a,const char *b) {
    uint8_t *one=NULL,*two=NULL;size_t n=0,m=0;
    const int equal=file_size(a)==file_size(b) && file_load(a,&one,&n) && file_load(b,&two,&m) &&
                    n==m && !memcmp(one,two,n);
    free(one);free(two);return equal;
}
/* Makes `to` hold exactly the save in `from`. New data first, removals last. */
static int copy_all(const char *from,const Files *files,const char *to) {
    char a[256],b[256];static Files old;int copied=0;
    for(unsigned i=0;i<files->count;i++) {
        snprintf(a,sizeof(a),"%s%s",from,files->name[i]);snprintf(b,sizeof(b),"%s%s",to,files->name[i]);
        if(same(a,b))continue;
        copied=1;
        uint8_t *data=NULL;size_t size=0;
        const int ok=file_load(a,&data,&size) && size && file_mkpath(b,0777) && file_save_atomic(b,data,size);
        free(data);
        if(!ok || !same(a,b)){l_warn("CLOUD: could not copy %s to %s",files->name[i],to);return 0;}
    }
    if(!list(to,&old))return 0;
    for(unsigned i=0;i<old.count;i++)if(!has(files,old.name[i])) {
        snprintf(b,sizeof(b),"%s%s",to,old.name[i]);
        if(remove(b)){l_warn("CLOUD: could not remove %s",b);return 0;}
    }
    /* All of one moment: nothing was saved while this went on. */
    for(unsigned i=0;copied && i<files->count;i++) {
        snprintf(a,sizeof(a),"%s%s",from,files->name[i]);snprintf(b,sizeof(b),"%s%s",to,files->name[i]);
        if(!same(a,b)){l_warn("CLOUD: %s changed during the copy",files->name[i]);return 0;}
    }
    return 1;
}
/* The engine's record of the last comparison. Without it nothing counts as
 * deleted here, so nothing is deleted in the archive either. */
static void forget(void) {
    static Files files;char path[256];
    if(list(CLOUD,&files))for(unsigned i=0;i<files.count;i++) {
        snprintf(path,sizeof(path),CLOUD "%s",files.name[i]);(void)remove(path);
    }
    (void)remove(CLOUD "cloud_save_slot_location.mft");
}
static uint64_t content(const Files *files) {
    uint64_t sum=0;char path[256];
    for(unsigned i=0;i<files->count;i++) {
        uint64_t h=14695981039346656037ull;uint8_t *data=NULL;size_t size=0;
        snprintf(path,sizeof(path),CLOUD "%s",files->name[i]);
        for(const char *c=files->name[i];*c;c++)h=(h^(uint8_t)*c)*1099511628211ull;
        if(file_load(path,&data,&size))for(size_t k=0;k<size;k++)h=(h^data[k])*1099511628211ull;
        free(data);sum+=h;   /* the folder's order does not matter */
    }
    return sum;
}
/* 0 when a file cannot be looked at: then its content decides. */
static uint64_t stamp(const Files *files) {
    uint64_t sum=1;char path[256];struct stat st;
    for(unsigned i=0;i<files->count;i++) {
        uint64_t h=14695981039346656037ull;
        snprintf(path,sizeof(path),CLOUD "%s",files->name[i]);
        if(stat(path,&st))return 0;
        const uint64_t facts[2]={(uint64_t)st.st_size,(uint64_t)st.st_mtime};
        for(const char *c=files->name[i];*c;c++)h=(h^(uint8_t)*c)*1099511628211ull;
        for(unsigned k=0;k<16;k++)h=(h^((const uint8_t *)facts)[k])*1099511628211ull;
        sum+=h;
    }
    return sum;
}
static void mark(const char *path,int on) {
    if(!on)(void)remove(path);
    else if(!file_exists(path) && (!file_mkpath(path,0777) || !file_save_atomic(path,(const uint8_t *)"1",1)))
        l_warn("CLOUD: could not write %s",path);
}
/* One backup folder ("replaced-saves/<date>/"): the save's own files, then it. */
static int remove_backup(char *folder) {
    static Files old;char path[256];int all=1;
    if(!list(folder,&old))return 0;
    for(unsigned k=0;k<old.count;k++){snprintf(path,sizeof(path),"%s%s",folder,old.name[k]);if(remove(path))all=0;}
    folder[strlen(folder)-1]=0;
    return all && rmdir(folder)==0;
}
/* r321: keep the newest KEEP_BACKUPS backups. The names are dates, so the
 * oldest sort first; each folder holds only the save's own files. */
enum { KEEP_BACKUPS=5 };
static void prune_backups(const char *newest) {
    char names[64][40];unsigned count=0;
    DIR *dir=opendir(REPLACED);if(!dir)return;
    for(struct dirent *e;(e=readdir(dir)) && count<64;)
        if(e->d_name[0]>='0' && e->d_name[0]<='9' && strlen(e->d_name)<sizeof(names[0]))
            snprintf(names[count++],sizeof(names[0]),"%s",e->d_name);
    closedir(dir);
    for(unsigned i=1;i<count;i++)for(unsigned j=i;j && strcmp(names[j-1],names[j])>0;j--) {
        char t[40];memcpy(t,names[j],40);memcpy(names[j],names[j-1],40);memcpy(names[j-1],t,40);
    }
    for(unsigned i=0;i+KEEP_BACKUPS<count;i++) {
        char folder[128];
        snprintf(folder,sizeof(folder),REPLACED "%.39s/",names[i]);
        /* With a reset clock the backup just made sorts first. */
        if(!strcmp(folder,newest))continue;
        if(remove_backup(folder))l_info("CLOUD: removed the old backup %s",names[i]);
    }
}
static void use_accepted(void) {
    static Files mine,theirs;char folder[128]="";
    if(!file_exists(ACCEPTED))return;
    if(!list(SAVES,&mine) || !list(CLOUD,&theirs) || !complete(&theirs)) {
        l_warn("CLOUD: the accepted save is not usable");mark(ACCEPTED,0);return;
    }
    if(mine.count) {
        const time_t now=time(NULL);struct tm when;
        if(!localtime_r(&now,&when))memset(&when,0,sizeof(when));
        size_t n=(size_t)snprintf(folder,sizeof(folder),REPLACED);
        n+=strftime(folder+n,sizeof(folder)-n,"%Y-%m-%d_%H-%M-%S/",&when);
        if(!file_mkpath(folder,0777) || !copy_all(SAVES,&mine,folder)) {
            l_warn("CLOUD: no backup, so the save stays as it is");mark(ACCEPTED,0);return;
        }
        l_info("CLOUD: the old save is in %s",folder);
    }
    if(copy_all(CLOUD,&theirs,SAVES)){mark(ACCEPTED,0);mark(UNSETTLED,0);l_info("CLOUD: the save from the archive is in place");prune_backups(folder);return;}
    /* r321: never start the game on half of each save. Put the old one back.
     * r324: then this answer is over. The next comparison replaces what is in
     * CLOUD, so a later start would have put an old copy over newer progress.
     * UNSETTLED stays: the two are compared, and the player asked, again. */
    static const Files none;   /* no save before: take the half-copied one out again */
    if(!(mine.count?copy_all(folder,&mine,SAVES):copy_all(CLOUD,&none,SAVES)))
        l_warn("CLOUD: could not put the old save back; it is in %s",mine.count?folder:"(none)");
    else {
        /* The backup only repeats the save that is back in place. Kept, every
         * start would add another and fill the card that was too full already. */
        l_warn("CLOUD: the save from the archive could not be put in place; the old save is back");
        mark(ACCEPTED,0);
        if(mine.count)(void)remove_backup(folder);
    }
}
void mcsm_cloud_prepare(void) { if(mcsm_account_available())use_accepted(); }
static int make_copy(void) {
    static Files mine;int ok=0;
    /* Still set only when even the old save could not be put back: the next
     * start needs the files in CLOUD as they are. */
    if(file_exists(ACCEPTED))return 0;
    if(!file_mkpath(CLOUD "Net/x",0777))return 0;
    /* file_save_atomic() takes the save lock itself, so it must not be held here. */
    if(file_exists(UNSETTLED))forget();
    if(list(SAVES,&mine)) {
        /* No save here, such as after a reinstall: ask the archive for its copy. */
        if(!complete(&mine)){forget();ok=1;}
        else ok=copy_all(SAVES,&mine,CLOUD);
    }
    l_info("CLOUD: %u files to compare, %s",mine.count,ok?"ready":"not usable");
    received=0;
    if(!ok || !list(CLOUD,&mine))return 0;
    prepared=content(&mine);left=stamp(&mine);
    return 1;
}

/* The engine asks the platform for two folders while its cloud part starts. */
static void *cloud_folder(void *out,void *self,const void *name) {
    void (*string)(void *,const char *)=(void *)so_symbol(&so_mod_gameengine,"_ZN6StringC1EPKc");
    (void)self;(void)name;string(out,CLOUD);return out;
}
static int engine_start(void) {
    const uintptr_t table=so_symbol(&so_mod_gameengine,"_ZTV16Platform_Android"),
        known=so_symbol(&so_mod_gameengine,"_ZN16Platform_Android15GetUserLocationERK6String"),
        space=so_symbol(&so_mod_gameengine,"_ZN16Platform_Android19GetVolatileLocationERK6String");
    void (*start)(void)=(void *)so_symbol(&so_mod_gameengine,"_ZN16NetworkCloudSync10InitializeEv");
    int (*started)(void)=(void *)so_symbol(&so_mod_gameengine,"_ZN16NetworkCloudSync13IsInitializedEv");
    uintptr_t *slot=(uintptr_t *)(table+8+0x114);
    if(!table || !known || !start || !started || slot[0]!=known || slot[1]!=space ||
       !so_symbol(&so_mod_gameengine,"_ZN6StringC1EPKc") || (started()&0xff)) {
        l_warn("CLOUD: the engine's cloud part is not usable");return 0;
    }
    slot[0]=slot[1]=(uintptr_t)cloud_folder;
    start();
    slot[0]=known;slot[1]=space;
    return started()&0xff;
}
int mcsm_cloud_ready(void) { return ready; }
int mcsm_cloud_enabled(void) { return file_exists(SWITCH); }
int mcsm_cloud_receiving(void) { received=1;mark(UNSETTLED,1);return file_exists(UNSETTLED); }
void mcsm_cloud_sent(const char *name) {
    if(belongs(name) && !has(&sent,name) && sent.count<MAX_FILES && strlen(name)<NAME_SIZE)
        snprintf(sent.name[sent.count++],NAME_SIZE,"%s",name);
}

/* Against what went in at the start, not against the save, which may have moved
 * on since then. */
static const char *result(void) {
    static Files now;
    if(!ready || !list(CLOUD,&now))return "failed";
    (void)remove(SAVES "IN_cloud_save_slot_location");   /* the engine leaves its request there */
    /* r338: this runs during play, and reading the whole save again held the game
     * for 220 ms. Nothing downloaded, and names, sizes and times as they were:
     * then the content is, too. */
    if(complete(&now) && (received || !left || stamp(&now)!=left) && content(&now)!=prepared)return "new";
    mark(UNSETTLED,0);
    return "same";
}
const char *mcsm_cloud_command(const char *word) {
    static int tried;
    if(!strcmp(word,"on")){if(!file_exists(SWITCH))forget();mark(SWITCH,1);}
    else if(!strcmp(word,"off")){mark(SWITCH,0);mark(ACCEPTED,0);mark(UNSETTLED,0);ready=0;forget();}
    else if(!strcmp(word,"keep"))mark(UNSETTLED,0);
    else if(!strcmp(word,"result"))return result();
    else if(!strcmp(word,"use") || !strcmp(word,"theirs")) {
        /* A save is several files. After "keep the archive's", the ones it did not
         * have would turn two saves into one. */
        char path[256];
        if(*word=='t')for(unsigned i=0;i<sent.count;i++) {
            snprintf(path,sizeof(path),CLOUD "%s",sent.name[i]);(void)remove(path);
        }
        mark(ACCEPTED,1);
        const int rc=sceAppMgrLoadExec("app0:/eboot.bin",NULL,NULL);
        l_warn("CLOUD: restart failed: 0x%08X",(unsigned)rc);
    }
    const int on=file_exists(SWITCH);
    if(on && !strcmp(word,"start")) {
        if(tried)return "later";
        tried=1;
        return (ready=make_copy() && engine_start())?"ready":"failed";
    }
    return on?"on":"off";
}
