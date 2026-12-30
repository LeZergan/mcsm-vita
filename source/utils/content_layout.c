#include "content_layout.h"
#include "chapter_import.h"
#include "utils/file_check.h"
#include "utils/utils.h"
#include "utils/telemetry.h"
#include "utils/setup_screen.h"
#include <psp2/kernel/processmgr.h>
#include "utils/logger.h"
#include <dirent.h>
#include <sys/stat.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>

DIR *mcsm_content_opendir(const char *path) {
    char normalized[512];struct stat st;
    size_t n=strlen(path);
    if(!n || n>=sizeof(normalized)){errno=ENAMETOOLONG;return NULL;}
    memcpy(normalized,path,n+1);
    while(n>1 && normalized[n-1]=='/' && normalized[n-2]!=':')normalized[--n]=0;
    /* Vita newlib _open_r maps a failed __is_dir probe to ENOTDIR whenever
     * O_DIRECTORY is set. stat first preserves the real missing-path error. */
    if(stat(normalized,&st)<0)return NULL;
    if(!S_ISDIR(st.st_mode)){errno=ENOTDIR;return NULL;}
    return opendir(normalized);
}

static void migrate(const char *old,const char *next,unsigned depth) {
    struct stat source,dest;
    if(stat(old,&source)<0 || !S_ISDIR(source.st_mode))return;
    if(stat(next,&dest)<0) {
        if(errno==ENOENT && rename(old,next)==0)return;
        return; /* Both data roots remain supported if a move is unavailable. */
    }
    if(!S_ISDIR(dest.st_mode) || depth>=8)return;
    DIR *dir=mcsm_content_opendir(old);if(!dir)return;
    struct dirent *entry;
    while((entry=readdir(dir))) {
        if(!strcmp(entry->d_name,".") || !strcmp(entry->d_name,".."))continue;
        char from[512],to[512];
        if(snprintf(from,sizeof(from),"%s/%s",old,entry->d_name)>=(int)sizeof(from) ||
           snprintf(to,sizeof(to),"%s/%s",next,entry->d_name)>=(int)sizeof(to))continue;
        if(stat(from,&source)<0)continue;
        if(stat(to,&dest)<0) {
            if(errno==ENOENT)(void)rename(from,to);
        } else if(S_ISDIR(source.st_mode) && S_ISDIR(dest.st_mode)) {
            migrate(from,to,depth+1);
        }
        /* Never replace a same-named file, even if its size matches. */
    }
    closedir(dir);
    (void)rmdir(old); /* Only succeeds after the source is empty. */
}
void mcsm_content_migrate(const char *legacy,const char *current) {
    migrate(legacy,current,0);
}

/* A single boot-only plan covers mixed downloads across all drop locations.
 * No Android workers or gameplay reads exist while these same-card moves run. */
typedef struct { char path[512],dest[512];struct stat identity,target_identity;unsigned leader;int duplicate,installed,keep,other; } ChapterMove;
typedef struct { char path[512]; } DownloadFolder;
typedef struct { ChapterMove *items;DownloadFolder *folders;unsigned folder_count,folder_capacity;
    unsigned count,capacity,scanned,recognized,moved,duplicates;char *error;size_t error_size;char root[512]; } MovePlan;
static int move_error(MovePlan *plan,const char *reason,const char *path) {
    snprintf(plan->error,plan->error_size,"%s\n%s\nNO EXISTING FILE WAS OVERWRITTEN.",reason,path);
    return 0;
}
static int move_cmp(const void *a,const void *b) {
    return strcasecmp(((const ChapterMove *)a)->dest,((const ChapterMove *)b)->dest);
}
static int download_folder(const char *name) {
    return !strncasecmp(name,"com.telltalegames.",sizeof("com.telltalegames.")-1) ||
        !strcasecmp(name,"minecraft100") || !strcasecmp(name,"files");
}
static int protected_directory(const char *name,unsigned depth) {
    static const char *keep[]={"mods","runtime","User","Temp","saves","savedata",
                              "cache","shadercache","logging","settings","replaced-saves"};
    for(unsigned i=0;i<sizeof(keep)/sizeof(keep[0]);i++)if(!strcasecmp(name,keep[i]))return 1;
    /* Match setup's protection of backups, also for loose inputs. */
    for(const char *p=name;*p;p++)if(!strncasecmp(p,"backup",6))return 1;
    (void)depth;
    return 0; /* Net/assets may themselves be the user's extracted download. */
}
/* A file directly inside chapters/chapter01..08 is already installed. */
static int installed_place(const MovePlan *plan,const char *path) {
    const size_t n=strlen(plan->root);
    if(strncasecmp(path,plan->root,n) || strncasecmp(path+n,"/chapters/chapter",17))return 0;
    const char *p=path+n+17;
    return p[0]=='0' && p[1]>='1' && p[1]<='8' && p[2]=='/' && !strchr(p+3,'/');
}
/* Which single episode the files next to this one belong to, or 0. */
static unsigned neighbours_episode(const char *path,const char *name) {
    const int dir=(int)(strlen(path)-strlen(name));unsigned found=0;
    for(unsigned n=1;n<=8;n++) {
        char core[512];struct stat st;
        if(snprintf(core,sizeof(core),"%.*sMCSM_android_Minecraft10%u_data.ttarch2",dir,path,n)>=(int)sizeof(core) || stat(core,&st)<0)continue;
        if(found)return 0;
        found=n;
    }
    return found;
}
/* Episode 7's download has its dialogue in MCSM_android_JesseMale105_dlog, the
 * name of a different file of Episode 5, and no ...107_dlog. Such a file stays
 * with the episode it came with (game_data.c shows it as ...107_dlog). */
static unsigned own_episode(const char *path,const char *name,unsigned named,const struct stat *info) {
    const size_t n=strlen(name);struct stat st;
    if(n<13 || strcasecmp(name+n-13,"_dlog.ttarch2"))return named;
    McsmKnownFile known;
    if(info->st_size>0 && mcsm_known_file(name,(uint32_t)info->st_size,&known))return known.episode;
    const unsigned from=neighbours_episode(path,name);
    if(!from || from==named)return named;
    char own[512];strcpy(own,path);
    for(char *p=own+strlen(path)-n;*p;p++)
        if(p[0]=='1' && p[1]=='0' && p[2]==(char)('0'+named) && p[3]=='_')p[2]=(char)('0'+from);
    return stat(own,&st)==0?named:from;
}
static int plan_file(MovePlan *plan,const char *path,const char *name,const struct stat *info) {
    const char *ext=strrchr(name,'.');if(!ext)return 1;
    int apk=!strcasecmp(ext,".apk"),obb=!strcasecmp(ext,".obb"),pack=!strcasecmp(ext,".pack");
    plan->scanned++;
    unsigned episode=mcsm_chapter_name_episode(name);
    if(!episode && !apk && !obb && !pack)return 1;
    char dest[512];
    if(episode) {
        plan->recognized++;episode=own_episode(path,name,episode,info);
        if(snprintf(dest,sizeof(dest),"%s/chapters/chapter%02u/%s",plan->root,episode,name)>=(int)sizeof(dest))
            return move_error(plan,"CHAPTER DESTINATION TOO LONG:",path);
        if(!strcasecmp(path,dest))return 1; /* No per-file stat on sorted loose data. */
    }
    const struct stat st=*info; /* already read by plan_directory */
    /* This identifies a base-input CANDIDATE, just like discover_inputs. Exact
     * SHA256 validation still follows before the loader accepts any base data. */
    if((apk && st.st_size==19835654) || (obb && (st.st_size==813669332 || st.st_size==3868418)))episode=1;
    else if(obb || pack)episode=mcsm_chapter_container_episode(path);
    if(!episode)return 1;
    if(snprintf(dest,sizeof(dest),"%s/chapters/chapter%02u/%s",plan->root,episode,name)>=(int)sizeof(dest))
        return move_error(plan,"CHAPTER DESTINATION TOO LONG:",path);
    if(!strcasecmp(path,dest))return 1; /* Already sorted: no allocation or rename. */
    if(plan->count==plan->capacity) {
        unsigned capacity=plan->capacity?plan->capacity*2:64;
        if(capacity>2048)return move_error(plan,"TOO MANY UNSORTED CHAPTER FILES:",path);
        ChapterMove *items=realloc(plan->items,capacity*sizeof(*items));
        if(!items)return move_error(plan,"NOT ENOUGH MEMORY TO ORGANIZE CHAPTERS:",path);
        plan->items=items;plan->capacity=capacity;
    }
    ChapterMove *item=&plan->items[plan->count++];
    memset(item,0,sizeof(*item));
    strcpy(item->path,path);strcpy(item->dest,dest);item->identity=st;
    item->installed=installed_place(plan,path);
    return 1;
}
static int plan_directory(MovePlan *plan,const char *dir,unsigned depth) {
    mcsm_setup_progress("ORGANIZING CHAPTER FILES",0,0);
    DIR *d=mcsm_content_opendir(dir);if(!d)return move_error(plan,"CANNOT READ CONTENT FOLDER:",dir);
    int ok=1;unsigned walked=0;struct dirent *ent;
    for(;;) {
        errno=0;ent=readdir(d);
        if(!ent){if(errno)ok=move_error(plan,"CANNOT FINISH CONTENT SCAN:",dir);break;}
        if(ent->d_name[0]=='.')continue;
        if((++walked&63u)==0)mcsm_setup_progress("ORGANIZING CHAPTER FILES",0,0);
        char path[512];
        if(snprintf(path,sizeof(path),"%s/%s",dir,ent->d_name)>=(int)sizeof(path)) {
            ok=move_error(plan,"CHAPTER PATH TOO LONG:",dir);break;
        }
        /* Do not depend on optional type metadata supplied by a card driver
         * through readdir. A real stat decides whether to descend or classify. */
        struct stat st;
        if(stat(path,&st)<0){ok=move_error(plan,"CANNOT READ CONTENT METADATA:",path);break;}
        if(S_ISDIR(st.st_mode)) {
            if(protected_directory(ent->d_name,depth))continue;
            /* A mod keeps its files, also when they are named like a chapter's. */
            if(strcasecmp(ent->d_name,"chapters") && strcasecmp(ent->d_name,"assets") && strncasecmp(ent->d_name,"chapter0",8) &&
               mcsm_content_has_modinfo(path))continue;
            if(depth>=24){ok=move_error(plan,"DOWNLOAD FOLDERS TOO DEEP:",path);break;}
            if(download_folder(ent->d_name)) {
                if(plan->folder_count==plan->folder_capacity) {
                    unsigned capacity=plan->folder_capacity?plan->folder_capacity*2:16;
                    if(capacity>256){ok=move_error(plan,"TOO MANY DOWNLOAD WRAPPERS:",path);break;}
                    DownloadFolder *folders=realloc(plan->folders,capacity*sizeof(*folders));
                    if(!folders){ok=move_error(plan,"NOT ENOUGH MEMORY TO SCAN DOWNLOADS:",path);break;}
                    plan->folders=folders;plan->folder_capacity=capacity;
                }
                strcpy(plan->folders[plan->folder_count++].path,path);
            }
            if(!plan_directory(plan,path,depth+1)){ok=0;break;}
        } else if(S_ISREG(st.st_mode) && !plan_file(plan,path,ent->d_name,&st)) {
            ok=0;break;
        }
    }
    closedir(d);return ok;
}
static void remove_empty_wrappers(const MovePlan *plan,const char *path) {
    char parent[512];strcpy(parent,path);size_t root_len=strlen(plan->root);char *slash;
    while((slash=strrchr(parent,'/')) && (size_t)(slash-parent)>root_len) {
        *slash=0;
        const char *relative=parent+root_len+1;
        /* Retain the canonical root and all eight chapter directories, even
         * after moving a misplaced chapter out of one of them. */
        if(!strcasecmp(relative,"chapters") || !strcasecmp(relative,"Net") || !strcasecmp(relative,"assets"))break;
        if(!strncasecmp(relative,"chapters/chapter",16) && strlen(relative)==18 &&
           relative[16]=='0' && relative[17]>='1' && relative[17]<='8')break;
        if(rmdir(parent)!=0)break; /* Empty wrappers ONLY; no recursive delete. */
    }
}
static int same_identity(const char *path,const struct stat *identity) {
    struct stat st;
    return stat(path,&st)==0 && S_ISREG(st.st_mode) && st.st_size==identity->st_size &&
        st.st_mtime==identity->st_mtime && st.st_ctime==identity->st_ctime;
}
static void compare_step(uint32_t bytes) { (void)bytes;mcsm_setup_task("CHECKING DUPLICATE FILES",0,0); }
static int same_bytes(const char *a,const struct stat *sa,const char *b,const struct stat *sb) {
    if(!S_ISREG(sb->st_mode) || sa->st_size!=sb->st_size || sa->st_size<0)return 0;
    FILE *fa=fopen(a,"rb"),*fb=fopen(b,"rb");
    unsigned char *buf=malloc(2*65536);int ok=fa && fb && buf;
    uint64_t left=(uint64_t)sa->st_size;
    while(ok && left) {
        size_t n=left<65536?(size_t)left:65536;
        if(fread(buf,1,n,fa)!=n || fread(buf+65536,1,n,fb)!=n || memcmp(buf,buf+65536,n)){ok=0;break;}
        left-=n;compare_step((uint32_t)n);
    }
    if(ok)ok=fgetc(fa)==EOF && !ferror(fa) && fgetc(fb)==EOF && !ferror(fb);
    if(fa)fclose(fa);
    if(fb)fclose(fb);
    free(buf);
    return ok && same_identity(a,sa) && same_identity(b,sb);
}
int mcsm_content_same_file(const char *a,const char *b) {
    struct stat sa,sb;
    return stat(a,&sa)==0 && stat(b,&sb)==0 && S_ISREG(sa.st_mode) && same_bytes(a,&sa,b,&sb);
}
int mcsm_content_has_modinfo(const char *dir) {
    DIR *d=mcsm_content_opendir(dir);struct dirent *e;int found=0;
    while(d && !found && (e=readdir(d)))found=!strncasecmp(e->d_name,"modinfo",7);
    if(d)closedir(d);
    return found;
}
/* Leftover download metadata is preserved internally, not mixed into saves.
 * Never hide an unrecognized archive/script or an unfinished download. */
static int only_leftovers(const char *dir,unsigned depth) {
    if(depth>24)return 0;
    DIR *d=mcsm_content_opendir(dir);if(!d)return 0;
    int ok=1;struct dirent *ent;
    for(;;) {
        errno=0;ent=readdir(d);if(!ent){if(errno)ok=0;break;}
        if(!strcmp(ent->d_name,".") || !strcmp(ent->d_name,".."))continue;
        char path[512];struct stat st;
        if(snprintf(path,sizeof(path),"%s/%s",dir,ent->d_name)>=(int)sizeof(path) || stat(path,&st)<0){ok=0;break;}
        if(S_ISDIR(st.st_mode)) { if(protected_directory(ent->d_name,depth) || !only_leftovers(path,depth+1)){ok=0;break;} }
        else if(S_ISREG(st.st_mode)) {
            const char *ext=strrchr(ent->d_name,'.');
            if(ext && (!strcasecmp(ext,".ttarch2") || !strcasecmp(ext,".lua") || !strcasecmp(ext,".obb") ||
               !strcasecmp(ext,".pack") || !strcasecmp(ext,".apk") || !strcasecmp(ext,".zip") || !strcasecmp(ext,".xapk") ||
               !strcasecmp(ext,".apkm") || !strcasecmp(ext,".apks") ||
               !strcasecmp(ext,".rar") || !strcasecmp(ext,".7z") || !strcasecmp(ext,".new") ||
               !strcasecmp(ext,".bundle") || !strcasecmp(ext,".epage") || !strcasecmp(ext,".estore") ||
               !strcasecmp(ext,".prop") || !strcasecmp(ext,".failed") || mcsm_partial_name(ent->d_name))){ok=0;break;}
        } else {ok=0;break;}
    }
    closedir(d);return ok;
}
static void tidy_download(const MovePlan *plan,const char *source) {
    remove_empty_wrappers(plan,source);
    char wrapper[512];strcpy(wrapper,source);
    char *part=wrapper+strlen(plan->root)+1,*end;
    while((end=strchr(part,'/'))) {
        char saved=*end;*end=0;
        int package=download_folder(part);
        if(package && only_leftovers(wrapper,0)) {
            char dest[512];struct stat st;
            for(unsigned i=1;i<10000;i++) {
                if(snprintf(dest,sizeof(dest),"%s/assets/runtime/import-leftovers/%u-%s",plan->root,i,part)>=(int)sizeof(dest))break;
                if(stat(dest,&st)==0)continue;
                if(errno!=ENOENT || !file_mkpath(dest,0777))break;
                if(rename(wrapper,dest)==0)remove_empty_wrappers(plan,wrapper);
                break;
            }
            return;
        }
        *end=saved;part=end+1;
    }
}
/* 1.x put Episode 7's dialogue file in chapter05 when Episode 5 was not there
 * yet. Its size tells whose it is: give it back before Episode 5 needs the name. */
static void return_dialogue(const char *root) {
    for(unsigned n=1;n<=8;n++) {
        char from[512],to[512],name[64];struct stat st;McsmKnownFile known;
        snprintf(name,sizeof(name),"MCSM_android_JesseMale10%u_dlog.ttarch2",n);
        if(snprintf(from,sizeof(from),"%s/chapters/chapter%02u/%s",root,n,name)>=(int)sizeof(from) || stat(from,&st)<0 ||
           st.st_size<=0 || !mcsm_known_file(name,(uint32_t)st.st_size,&known) || known.episode==n ||
           snprintf(to,sizeof(to),"%s/chapters/chapter%02u/%s",root,known.episode,name)>=(int)sizeof(to))continue;
        if(stat(to,&st)<0 && errno==ENOENT && rename(from,to)==0)l_info("SETUP: %s returned to chapter%02u",name,known.episode);
    }
}
static int (*base_check)(const char *,uint32_t);
void mcsm_content_base_check(int (*check)(const char *path,uint32_t size)) { base_check=check; }
static int copy_state(const char *path,const struct stat *st) {
    static struct { char path[512];int64_t size,mtime;int state; } seen[4];static unsigned turn;
    if(st->st_size<0)return MCSM_COPY_UNREAD;
    for(unsigned i=0;i<4;i++)if(!strcmp(seen[i].path,path) && seen[i].size==st->st_size && seen[i].mtime==st->st_mtime)return seen[i].state;
    const char *name=strrchr(path,'/');name=name?name+1:path;
    /* The APK and the base OBBs have a checksum of their own. */
    int state=base_check?base_check(path,(uint32_t)st->st_size):MCSM_COPY_WHOLE;
    if(state==MCSM_COPY_WHOLE)state=mcsm_copy_state(path,name,(uint32_t)st->st_size,compare_step);
    snprintf(seen[turn].path,sizeof(seen[0].path),"%s",path);
    seen[turn].size=st->st_size;seen[turn].mtime=st->st_mtime;seen[turn].state=state;turn=(turn+1)&3;
    return state;
}
/* Two different copies of one file: after a bad transfer the player copies it
 * again. Returns 1 when `a` should stay, -1 when `b` should, 0 if unclear. */
static int better_copy(const char *a,const struct stat *sa,const char *b,const struct stat *sb) {
    const int x=copy_state(a,sa),y=copy_state(b,sb);
    if(x<0 || y<0 || x==y)return 0;
    if(!x || !y)return x?1:-1;
    if(x==MCSM_COPY_GOOD && y==MCSM_COPY_ODD)return 1;
    return y==MCSM_COPY_GOOD && x==MCSM_COPY_ODD?-1:0;
}
/* The copy that gives way: damaged for certain, it goes; otherwise it is put
 * aside, because it may be somebody's changed file. */
static int drop_copy(const MovePlan *plan,const char *path,const struct stat *st) {
    const char *name=strrchr(path,'/');name=name?name+1:path;
    if(copy_state(path,st)==MCSM_COPY_CUT)return remove(path)==0;
    for(unsigned i=1;i<10000;i++) {
        char dest[512];struct stat there;
        if(snprintf(dest,sizeof(dest),"%s/assets/runtime/import-leftovers/%u-%s",plan->root,i,name)>=(int)sizeof(dest))return 0;
        if(stat(dest,&there)==0)continue;
        return errno==ENOENT && file_mkpath(dest,0777) && rename(path,dest)==0;
    }
    return 0;
}
int mcsm_content_sort_chapters(const char *root,char *error,size_t capacity) {
    MovePlan plan={.error=error,.error_size=capacity};
    size_t n=strlen(root);
    if(!n || n>=sizeof(plan.root))return move_error(&plan,"INVALID DATA ROOT:",root);
    strcpy(plan.root,root);while(n>1 && plan.root[n-1]=='/')plan.root[--n]=0;
    return_dialogue(plan.root);
    int ok=plan_directory(&plan,plan.root,0);
    if(!ok)goto done;
    if(plan.count>1)qsort(plan.items,plan.count,sizeof(*plan.items),move_cmp);
    /* Resolve complete destination groups before writes. An identical repeat
     * import is redundant; a different same-named file is a real conflict. */
    for(unsigned i=0;i<plan.count;) {
        unsigned end=i+1;while(end<plan.count && !move_cmp(&plan.items[i],&plan.items[end]))end++;
        ChapterMove *first=&plan.items[i];struct stat target;
        int exists=stat(first->dest,&target)==0;
        if(!exists && errno!=ENOENT){ok=move_error(&plan,"CANNOT READ IMPORT DESTINATION:",first->dest);goto done;}
        /* The best copy leads; a copy that was cut short or changed while it was
         * transferred gives way to it, wherever each of them is. */
        for(unsigned j=i+1;j<end;j++)
            if(!same_bytes(plan.items[j].path,&plan.items[j].identity,first->path,&first->identity) &&
               better_copy(plan.items[j].path,&plan.items[j].identity,first->path,&first->identity)>0) {
                ChapterMove swap=*first;*first=plan.items[j];plan.items[j]=swap;
            }
        if(exists && !first->installed && !same_bytes(first->path,&first->identity,first->dest,&target) &&
           better_copy(first->path,&first->identity,first->dest,&target)>0) {
            if(!drop_copy(&plan,first->dest,&target)){ok=move_error(&plan,"COULD NOT ORGANIZE CHAPTER - REOPEN TO RETRY:",first->dest);goto done;}
            exists=0;
        }
        const char *reference=exists?first->dest:first->path;
        const struct stat *identity=exists?&target:&first->identity;
        first->target_identity=*identity;
        for(unsigned j=i;j<end;j++) {
            ChapterMove *item=&plan.items[j];item->leader=i;item->duplicate=exists || j!=i;
            /* An installed file whose named episode already has that file stays
             * where it is: nothing is moved, deleted or refused. */
            if(item->duplicate && item->installed){item->keep=1;continue;}
            if(item->duplicate && !same_bytes(item->path,&item->identity,reference,identity)) {
                if(better_copy(reference,identity,item->path,&item->identity)<=0) {
                    ok=move_error(&plan,"DIFFERENT COPIES OF THE SAME CHAPTER FILE - KEEP ONE:",item->path);goto done;
                }
                item->other=1;
            }
        }
        i=end;
    }
    for(unsigned i=0;i<plan.count;i++) {
        ChapterMove *item=&plan.items[i];struct stat st;
        if(!same_identity(item->path,&item->identity)) {
            ok=move_error(&plan,"CHAPTER FILE CHANGED DURING INSTALL - REOPEN TO RETRY:",item->path);goto done;
        }
        if(item->duplicate)continue;
        if(stat(item->dest,&st)==0 || errno!=ENOENT || rename(item->path,item->dest)!=0 ||
           stat(item->dest,&item->target_identity)<0) {
            ok=move_error(&plan,"COULD NOT ORGANIZE CHAPTER - REOPEN TO RETRY:",item->path);goto done;
        }
        plan.moved++;
    }
    /* Only after all primary moves succeed may byte-verified redundant input
     * copies be removed. Recheck both retained and redundant identities. */
    for(unsigned i=0;i<plan.count;i++) {
        ChapterMove *item=&plan.items[i];if(!item->duplicate || item->keep)continue;
        if(!same_identity(item->path,&item->identity) ||
           !same_identity(item->dest,&plan.items[item->leader].target_identity) ||
           !(item->other?drop_copy(&plan,item->path,&item->identity):remove(item->path)==0)) {
            ok=move_error(&plan,"IMPORTED DATA KEPT - REOPEN TO FINISH DUPLICATE CLEANUP:",item->path);goto done;
        }
        plan.duplicates++;
    }
    for(unsigned i=0;i<plan.count;i++)if(!plan.items[i].keep)tidy_download(&plan,plan.items[i].path);
    /* Also finish wrappers left by an interrupted/older successful import.
     * No remaining asset, script or download is ever archived as metadata. */
    for(unsigned i=0;i<plan.folder_count;i++) {
        char child[512];
        if(snprintf(child,sizeof(child),"%s/.import-complete",plan.folders[i].path)<(int)sizeof(child))
            tidy_download(&plan,child);
    }
done:
    {
        char line[192];snprintf(line,sizeof(line),"[IMPORT r239] checked=%u recognized=%u planned=%u moved=%u duplicates=%u ok=%d",
            plan.scanned,plan.recognized,plan.count,plan.moved,plan.duplicates,ok);
        telemetry_stamp(line); /* Existing logging-folder opt-in, no new log root. */
    }
    free(plan.folders);free(plan.items);return ok;
}
