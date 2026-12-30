/* ☠ READ ONLY. One GET for a public document. It carries the game's name and
 * "vita" and nothing else. Signing in is separate, see online_account.c. */
#include "utils/online_extras.h"
#include "utils/online_convert.h"
#include "utils/online_account.h"
#include "utils/online_http.h"
#include "utils/launch_state.h"
#include "utils/logger.h"
#include "utils/mods.h"
#include "utils/utils.h"
#include <psp2/kernel/threadmgr.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define READY DATA_PATH "assets/runtime/online/"
enum { CHECK_EVERY=6*60*60 };
static const char *const names[]={[MCSM_ONLINE_FEED]="feed.prop",[MCSM_ONLINE_CHOICES]="choice.prop"};
static char mod_dir[512];

static void target(int what,char *path,size_t size) {
    if(what==MCSM_ONLINE_FEED)snprintf(path,size,"%sfeed.prop",mod_dir);
    else snprintf(path,size,DATA_PATH "Temp/choice.prop");
}
/* Puts downloaded files where the game reads them. They wait in READY while the
 * game may have the old ones open. The choice file that came with the game data
 * stays in the data folder as it is. */
static void apply(void) {
    for(int what=0;what<2;what++) {
        char from[256],to[560];uint8_t *data=NULL;size_t size=0;
        snprintf(from,sizeof(from),READY "%s",names[what]);target(what,to,sizeof(to));
        if(!file_exists(from) || !file_load(from,&data,&size))continue;
        if(size>64 && !memcmp(data,"5VSM",4) && file_save_atomic(to,data,size)) {
            (void)remove(from);l_info("ONLINE: %s is up to date",names[what]);
        } else l_warn("ONLINE: could not update %s",to);
        free(data);
    }
}
static void store(const char *reply,size_t size) {
    unsigned saved=0;
    for(int what=0;what<2;what++) {
        char path[256];uint8_t *data=NULL;size_t length=0;
        char *copy=malloc(size);if(!copy)return;
        memcpy(copy,reply,size);
        if(!mcsm_online_convert(copy,size,what,&data,&length))l_warn("ONLINE: %s was not usable",names[what]);
        else {
            snprintf(path,sizeof(path),READY "%s",names[what]);
            if(file_mkpath(path,0777) && file_save_atomic(path,data,length))saved++;
            free(data);
        }
        free(copy);
    }
    if(!saved)return;
    if(!launch_state_local_content_ready())apply();   /* else at the next start */
    (void)remove(MCSM_ONLINE_STAMP);                  /* a new file, so a new date */
    (void)file_save_atomic(MCSM_ONLINE_STAMP,(const uint8_t *)"1",1);
}
static int worker(SceSize args,void *argp) {
    static const char *const headers[]={"X-TTG-game: minecraft","X-TTG-platform: vita",NULL};
    McsmReply reply;(void)args;(void)argp;
    if(mcsm_https("1/bulkresource/",headers,NULL,0,30,&reply) && reply.size)store(reply.body,reply.size);
    mcsm_reply_free(&reply);
    return sceKernelExitDeleteThread(0);
}
/* Without a connection the game reads the last download, else the file that came
 * with the game data, else the one inside the mod. A damaged file counts as none. */
static int usable(const char *path) {
    char head[4]={0};struct stat st;FILE *f=fopen(path,"rb");
    const int ok=f && fread(head,1,4,f)==4 && !memcmp(head,"5VSM",4);
    if(f)fclose(f);
    return ok && stat(path,&st)==0 && st.st_size>64;
}
static void offline_choices(void) {
    char to[560],spare[560];
    target(MCSM_ONLINE_CHOICES,to,sizeof(to));
    if(usable(to))return;
    snprintf(spare,sizeof(spare),DATA_PATH "choice.prop");
    if(!usable(spare))snprintf(spare,sizeof(spare),"%schoices-offline.prop",mod_dir);
    uint8_t *data=NULL;size_t size=0;
    const int ok=usable(spare) && file_load(spare,&data,&size) && file_save_atomic(to,data,size);
    free(data);
    if(ok)l_info("ONLINE: player choices come from %s",spare);
    else l_warn("ONLINE: no player choices file");
}
void mcsm_online_start(void) {
    mcsm_account_tidy();
    if(!mcsm_mods_online(mod_dir,sizeof(mod_dir)))return;
    offline_choices();
    apply();
    struct stat st;char path[560];
    target(MCSM_ONLINE_CHOICES,path,sizeof(path));
    const time_t now=time(NULL);
    if(!mcsm_account_updates_on()){l_info("ONLINE: updates at start are off");return;}
    if(file_exists(path) && stat(MCSM_ONLINE_STAMP,&st)==0 && now>=st.st_mtime && now-st.st_mtime<CHECK_EVERY)return;
    const SceUID thread=sceKernelCreateThread("mcsm_online",worker,0x10000110,0x20000,0,0,NULL);
    const int rc=thread<0?thread:sceKernelStartThread(thread,0,NULL);
    if(rc<0)l_warn("ONLINE: could not start: 0x%08X",(unsigned)rc);
}
