/* Native resource sets for archive and loose mods. Files remain in their folders. */
#include "utils/mods.h"
#include "utils/ui_text.h"
#include "utils/mod_zip.h"
#include "utils/online_extras.h"
#include "utils/boot_settings.h"
#include "utils/utils.h"
#include "utils/setup_screen.h"
#include "utils/logger.h"
#include "utils/content_layout.h"
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#define MOD_DIR DATA_PATH "mods/"
#define LEGACY_MOD_DIR DATA_PATH "assets/mods/"
#define MOD_DESC DATA_PATH "assets/runtime/assets/_resdesc_50_MCSMVitaMods.lua"
#define START_COUNT DATA_PATH "assets/runtime/mod-starts.bin"
#define MAX_DIRS 128u
#define MAX_ARCHIVES 256u
#define DESC_CAP (1024u * 1024u)
/* A hidden loader-owned marker belongs to the folder, never to an ordinal.
 * Missing marker means enabled. Renaming a folder preserves its selection. */
#define DISABLED_MARKER ".mcsm-disabled"
#define MOD_TEXT_CAP 512u
#define MOD_TEXT_READ_CAP 2048u
#define MOD_TEXT_ENTRY_CAP 256u
#define MOD_ORDER DATA_PATH "assets/runtime/mod-order.txt"
#define LOOSE_MOD "Loose files"
typedef struct {
    char name[256],description[MOD_TEXT_CAP];
    char title[64],version[24],author[40];   /* from the mod's own JSON, if any */
    char detail[112],problem[96];            /* filled by mcsm_mods_inspect */
    unsigned roots,order;                    /* later in the order wins */
    int enabled,online;                      /* online: asks for utils/online_extras */
} Mod;
static Mod mods[MAX_DIRS];
static unsigned mod_count;
static int catalog_ready;
static const char *mod_roots[]={MOD_DIR,LEGACY_MOD_DIR};
static int mod_cmp(const void *a,const void *b) {
    const Mod *x=a,*y=b;
    /* Folders nobody has moved keep alphabetical order, after the ones that were. */
    if(x->order!=y->order)return x->order<y->order?-1:1;
    return strcmp(x->name,y->name);
}
static void mod_path(char *path,size_t size,const Mod *mod,unsigned root,const char *suffix) {
    if(snprintf(path,size,"%s%s/%s",mod_roots[root],mod->name,suffix)>=(int)size)
        mcsm_setup_error("MOD PATH TOO LONG.");
}
static unsigned text_priority(const char *name) {
    if(!strcasecmp(name,"description.txt"))return 0;
    if(!strcasecmp(name,"readme.txt"))return 1;
    if(!strcasecmp(name,"info.txt"))return 2;
    return 3;
}
/* Descriptions are optional metadata, never executable content or a reason to
 * reject an otherwise usable mod. Read one deterministically chosen regular .txt
 * per root, at most 2 KiB, with bounded directory inspection and display storage. */
static int read_mod_text(Mod *mod,unsigned root) {
    char folder[512],chosen[256]={0};
    if(snprintf(folder,sizeof(folder),"%s%s/",mod_roots[root],mod->name)>=(int)sizeof(folder))return 0;
    DIR *dir=mcsm_content_opendir(folder);if(!dir)return 0;
    struct dirent *ent;unsigned entries=0;
    while(entries++<MOD_TEXT_ENTRY_CAP && (ent=readdir(dir))) {
        const char *ext=strrchr(ent->d_name,'.');
        if(ent->d_name[0]=='.' || !ext || strcasecmp(ext,".txt") || strlen(ent->d_name)>=sizeof(chosen))continue;
        char path[768];struct stat st;
        if(snprintf(path,sizeof(path),"%s%s",folder,ent->d_name)>=(int)sizeof(path) ||
           stat(path,&st)<0 || !S_ISREG(st.st_mode) || st.st_size<=0)continue;
        if(!*chosen || text_priority(ent->d_name)<text_priority(chosen) ||
           (text_priority(ent->d_name)==text_priority(chosen) && strcmp(ent->d_name,chosen)<0))
            strcpy(chosen,ent->d_name);
    }
    closedir(dir);if(!*chosen)return 0;
    char path[768];snprintf(path,sizeof(path),"%s%s",folder,chosen);
    FILE *f=fopen(path,"rb");if(!f)return 0;
    unsigned char bytes[MOD_TEXT_READ_CAP];size_t size=fread(bytes,1,sizeof(bytes),f);
    int ok=!ferror(f);fclose(f);if(!ok || !size)return 0;
    size_t i=size>=3 && !memcmp(bytes,"\xef\xbb\xbf",3)?3:0,used=0;int space=0;
    for(;i<size && used+1<sizeof(mod->description);++i) {
        unsigned char c=bytes[i];
        if(c<=32 || c==127){space=used!=0;continue;}
        if(space){mod->description[used++]=' ';space=0;if(used+1>=sizeof(mod->description))break;}
        /* Preserve complete UTF-8 characters. The renderer substitutes its
         * unsupported glyphs once per codepoint, without corrupting the row. */
        unsigned length=c<128?1:(c>=0xc2 && c<=0xdf)?2:(c>=0xe0 && c<=0xef)?3:(c>=0xf0 && c<=0xf4)?4:0;
        int valid=length && i+length<=size;
        for(unsigned j=1;valid && j<length;++j)valid=(bytes[i+j]&0xc0)==0x80;
        if(!valid){mod->description[used++]='?';continue;}
        if(used+length>=sizeof(mod->description))break;
        memcpy(mod->description+used,bytes+i,length);used+=length;i+=length-1;
    }
    mod->description[used]=0;return used!=0;
}
/* One flat string value from a small JSON file. PC mod tools write these; a file
 * that does not parse simply leaves the folder name on screen. */
static int json_string(const char *text,const char *key,char *out,size_t cap) {
    char quoted[48];snprintf(quoted,sizeof(quoted),"\"%s\"",key);
    const char *p=strstr(text,quoted);if(!p)return 0;
    p+=strlen(quoted);
    while(*p && strchr(" \t\r\n:",*p))p++;
    if(*p++!='"')return 0;
    size_t n=0;
    while(*p && *p!='"' && n+1<cap) {
        char c=*p++;
        if(c=='\\') {
            if(!*p)break;
            c=*p++;
            if(c=='u'){for(int i=0;i<4 && *p;i++)p++;c='?';}
            else if(c=='n' || c=='r' || c=='t')c=' ';
        }
        out[n++]=(unsigned char)c<32?' ':c;
    }
    out[n]=0;return n!=0;
}
static void read_mod_json(Mod *mod,unsigned root) {
    char folder[512],path[768]={0};
    if(snprintf(folder,sizeof(folder),"%s%s/",mod_roots[root],mod->name)>=(int)sizeof(folder))return;
    DIR *dir=mcsm_content_opendir(folder);if(!dir)return;
    struct dirent *ent;unsigned entries=0;
    while(entries++<MOD_TEXT_ENTRY_CAP && (ent=readdir(dir))) {
        const char *ext=strrchr(ent->d_name,'.');
        if(!ext || strcasecmp(ext,".json") ||
           (strncasecmp(ent->d_name,"modinfo",7) && strcasecmp(ent->d_name,"manifest.json") && strcasecmp(ent->d_name,"mod.json")))continue;
        snprintf(path,sizeof(path),"%s%s",folder,ent->d_name);break;
    }
    closedir(dir);if(!*path)return;
    FILE *f=fopen(path,"rb");if(!f)return;
    char text[4097];size_t size=fread(text,1,sizeof(text)-1,f);fclose(f);text[size]=0;
    if(!json_string(text,"ModDisplayName",mod->title,sizeof(mod->title)))(void)json_string(text,"name",mod->title,sizeof(mod->title));
    if(!json_string(text,"ModVersion",mod->version,sizeof(mod->version)))(void)json_string(text,"version",mod->version,sizeof(mod->version));
    if(!json_string(text,"ModAuthor",mod->author,sizeof(mod->author)))(void)json_string(text,"author",mod->author,sizeof(mod->author));
    char online[32];
    mod->online=json_string(text,"VitaOnline",online,sizeof(online)) && !strcmp(online,"interactive-archive");
    if(!*mod->description)(void)json_string(text,"description",mod->description,sizeof(mod->description));
}
static void read_mod_order(Mod *list,unsigned count) {
    for(unsigned i=0;i<count;i++)list[i].order=~0u;
    FILE *f=fopen(MOD_ORDER,"rb");if(!f)return;
    char line[300];
    for(unsigned at=0;fgets(line,sizeof(line),f);at++) {
        line[strcspn(line,"\r\n")]=0;
        for(unsigned i=0;i<count;i++)if(list[i].order==~0u && !strcmp(list[i].name,line)){list[i].order=at;break;}
    }
    fclose(f);
}
/* Catalog refresh is transactional: a failed scan retains the previous list.
 * Settings call it only before loading begins. */
int mcsm_mods_catalog_refresh(void) {
    Mod *next=calloc(MAX_DIRS,sizeof(*next));unsigned count=0;DIR *dir=NULL;int ok=0;
    if(!next){catalog_ready=1;return 0;}
    for(unsigned root=0;root<2;root++) {
        dir=mcsm_content_opendir(mod_roots[root]);
        if(!dir){if(errno==ENOENT)continue;goto done;}
        struct dirent *ent;
        errno=0;
        while((ent=readdir(dir))) {
            if(ent->d_name[0]=='.')continue;
            char path[512];struct stat st;
            if(snprintf(path,sizeof(path),"%s%s",mod_roots[root],ent->d_name)>=(int)sizeof(path) ||
               stat(path,&st)<0)goto done;
            if(!S_ISDIR(st.st_mode))continue;
            unsigned i;
            for(i=0;i<count;i++)if(!strcmp(next[i].name,ent->d_name))break;
            if(i==count) {
                if(count==MAX_DIRS || strlen(ent->d_name)>=sizeof(next[i].name))goto done;
                strcpy(next[i].name,ent->d_name);count++;
            }
            next[i].roots|=1u<<root;
            errno=0;
        }
        if(errno)goto done;
        closedir(dir);dir=NULL;
    }
    read_mod_order(next,count);
    qsort(next,count,sizeof(*next),mod_cmp);
    for(unsigned i=0;i<count;i++) {
        char path[512];struct stat st;unsigned root=(next[i].roots&1)?0:1;
        if(snprintf(path,sizeof(path),"%s%s/%s",mod_roots[root],next[i].name,DISABLED_MARKER)>=(int)sizeof(path))goto done;
        int result=stat(path,&st);
        if(result<0 && errno!=ENOENT)goto done;
        next[i].enabled=result<0;
        for(unsigned source=0;source<2;++source)if((next[i].roots&(1u<<source)) && read_mod_text(&next[i],source))break;
        for(unsigned source=0;source<2 && !*next[i].title;++source)if(next[i].roots&(1u<<source))read_mod_json(&next[i],source);
    }
    memcpy(mods,next,count*sizeof(*next));mod_count=count;ok=1;
done:
    if(dir)closedir(dir);
    free(next);catalog_ready=1;return ok;
}
static char notice[160];
static void say(const char *fmt,...) {
    va_list ap;va_start(ap,fmt);vsnprintf(notice,sizeof(notice),mcsm_tr(fmt),ap);va_end(ap);
    _log_print(LT_INFO,"MODS: %s",notice);
}
const char *mcsm_mods_notice(void) { return notice; }
/* Files that describe a mod or belong to the PC version. Never game assets. */
static int ignored(const char *name) {
    static const char *types[]={".txt",".md",".pdf",".png",".jpg",".jpeg",".gif",".exe",".dll",".bat",".cmd",
        ".json",".ini",".log",".url",".html",".htm",".db",".nfo",".installed"};
    const char *ext=strrchr(name,'.');
    if(!ext || !strncasecmp(name,"_resdesc_",9))return 1;
    for(unsigned i=0;i<sizeof(types)/sizeof(types[0]);i++)if(!strcasecmp(ext,types[i]))return 1;
    return 0;
}
enum { NOT_PACKED, PACKED_ZIP, PACKED_OTHER, PACKED_FAILED };
static int packed_kind(const char *name) {
    const char *ext=strrchr(name,'.');
    if(!ext)return NOT_PACKED;
    if(!strcasecmp(ext,".zip"))return PACKED_ZIP;
    if(!strcasecmp(ext,".rar") || !strcasecmp(ext,".7z"))return PACKED_OTHER;
    return !strcasecmp(ext,".failed")?PACKED_FAILED:NOT_PACKED;
}
/* Whatever people drop straight into the mods folder ends up as a normal mod:
 * ZIPs install themselves and single files move into one shared folder. Nothing
 * is deleted or overwritten; a ZIP is only renamed once it has been dealt with,
 * so a damaged one is not read again on every start. */
static void tidy_mods_folder(void) {
    enum { MAX_ITEMS=64 };
    mcsm_mod_unzip_cleanup();
    char (*names)[256]=calloc(MAX_ITEMS,sizeof(*names));unsigned count=0;
    if(!names)return;
    DIR *dir=mcsm_content_opendir(MOD_DIR);struct dirent *ent;
    while(dir && count<MAX_ITEMS && (ent=readdir(dir))) {
        char path[512];struct stat st;
        if(ent->d_name[0]=='.' || strlen(ent->d_name)>=sizeof(*names) || ignored(ent->d_name) ||
           snprintf(path,sizeof(path),MOD_DIR "%s",ent->d_name)>=(int)sizeof(path) ||
           stat(path,&st)<0 || !S_ISREG(st.st_mode))continue;
        strcpy(names[count++],ent->d_name);
    }
    if(dir)closedir(dir);
    for(unsigned i=0;i<count;i++) {
        const char *name=names[i];
        char from[512],to[512],folder[256];struct stat st;
        snprintf(from,sizeof(from),MOD_DIR "%s",name);
        switch(packed_kind(name)) {
        case PACKED_FAILED:
            say("Could not install %.*s. Copy it again.",(int)(strlen(name)-7<60?strlen(name)-7:60),name);break;
        case PACKED_OTHER:
            say("Could not install %.60s. Unpack it on a PC.",name);break;
        case PACKED_ZIP: {
            strcpy(folder,name);*strrchr(folder,'.')=0;
            /* FAT drops trailing dots and spaces, so such a folder could never be found again. */
            for(size_t n=strlen(folder);n && (folder[n-1]=='.' || folder[n-1]==' ');)folder[--n]=0;
            if(!*folder){say("Could not install %.60s. Rename it.",name);break;}
            snprintf(to,sizeof(to),MOD_DIR "%s",folder);
            if(stat(to,&st)==0){say("Could not install %.60s. That mod already exists.",name);break;}
            int damaged=0;
            const char *error=mcsm_mod_unzip(from,to,&damaged);
            if(!error || damaged==1) {
                snprintf(to,sizeof(to),MOD_DIR "%s%s",name,error?".failed":".installed");
                (void)rename(from,to);
            }
            if(error)say("Could not install %.60s. %s",name,mcsm_tr(error));
            else say("Installed %.60s.",folder);
            break;
        }
        default:
            snprintf(to,sizeof(to),MOD_DIR LOOSE_MOD "/%s",name);
            if(!file_mkpath(to,0777) || stat(to,&st)==0 || rename(from,to)!=0)
                say("Could not move %.60s into a mod folder.",name);
            else say("Moved single files into the mod \"" LOOSE_MOD "\".");
        }
    }
    free(names);
}
/* ---- mods built into the VPK --------------------------------------------
 * app0:mods/<name>.zip installs itself as mods/<name>, once per copy of the zip
 * (the record holds "name size" for every copy already installed). A player who
 * switches one off keeps it off across updates; one who deletes it gets it back
 * only with a VPK that carries a different copy. Nothing else is touched, except
 * that the first install switches off (never deletes) the separate mods these
 * replace, so the same files are not loaded twice. */
#define BUNDLED_DIR "app0:mods/"
#define BUNDLED_RECORD DATA_PATH "assets/runtime/bundled-mods.txt"
static const char *const bundle_replaces[]={"01-Vita-Glyphs","02-Vita-Prompts","03-Vita-Glyphs-Update",
    "Online Extras","Lighter Wither Storm"};
/* What a folder holds: names, sizes and times, whatever the order. Tells an
 * installed copy that was left alone from one the player changed. */
static uint64_t folder_print(const char *dir,unsigned depth) {
    uint64_t sum=0;DIR *d=depth<8?opendir(dir):NULL;struct dirent *e;
    while(d && (e=readdir(d))) {
        char path[512];struct stat st;
        if(e->d_name[0]=='.' || snprintf(path,sizeof(path),"%s/%s",dir,e->d_name)>=(int)sizeof(path) || stat(path,&st)<0)continue;
        uint64_t h=14695981039346656037ull;
        for(const char *c=e->d_name;*c;c++)h=(h^(uint8_t)*c)*1099511628211ull;
        h=(h^(S_ISDIR(st.st_mode)?folder_print(path,depth+1):((uint64_t)st.st_size<<32)^(uint64_t)st.st_mtime))*1099511628211ull;
        sum+=h^(h>>29);
    }
    if(d)closedir(d);
    return sum;
}
static void drop_line(char *record,const char *head) {
    char *at=record;
    while((at=strstr(at,head)) && at!=record && at[-1]!='\n')at++;
    if(at){char *end=strchr(at,'\n');end=end?end+1:at+strlen(at);memmove(at,end,strlen(end)+1);}
}
static void install_bundled_mods(void) {
    const char *source=BUNDLED_DIR;
    DIR *d=opendir(source);
#ifdef DEBUG_SOLOADER
    /* Device tests swap only the eboot; test copies sit in the data folder. */
    if(!d && (d=opendir(DATA_PATH "logging/stage_mods/")))source=DATA_PATH "logging/stage_mods/";
#endif
    if(!d)return;
    char record[2048]="";size_t record_len=0;int first=1;
    FILE *f=fopen(BUNDLED_RECORD,"rb");
    if(f){record_len=fread(record,1,sizeof(record)-1,f);record[record_len]=0;fclose(f);first=0;}
    struct dirent *ent;int changed=0;
    while((ent=readdir(d))) {
        const size_t len=strlen(ent->d_name);
        if(len<5 || len>=200 || strcasecmp(ent->d_name+len-4,".zip") || ent->d_name[0]=='.')continue;
        char zip[300],name[200],line[300],dest[300],marker[340],old[320];struct stat st;
        snprintf(zip,sizeof(zip),"%s%s",source,ent->d_name);
        if(stat(zip,&st)<0)continue;
        memcpy(name,ent->d_name,len-4);name[len-4]=0;
        /* The VPK packer takes no spaces in names: MCSM_Vita_Essentials.zip. */
        for(char *p=name;*p;p++)if(*p=='_')*p=' ';
        snprintf(line,sizeof(line),"%s %lld\n",name,(long long)st.st_size);
        snprintf(dest,sizeof(dest),MOD_DIR "%s",name);
        snprintf(old,sizeof(old),MOD_DIR ".old-%s",name);
        /* Stopped halfway last time: the copy that was there comes back first. What
         * is in its place, if anything, is the built-in one just unpacked. */
        if(stat(old,&st)==0) {
            snprintf(marker,sizeof(marker),"%s/" DISABLED_MARKER,dest);
            const int off=stat(marker,&st)==0;
            if(stat(dest,&st)==0)mcsm_remove_tree(dest);
            if(rename(old,dest)==0 && off)(void)mkdir(marker,0777);
        }
        if(strstr(record,line))continue;
        snprintf(marker,sizeof(marker),"%s/" DISABLED_MARKER,dest);
        const int existed=stat(dest,&st)==0,was_off=stat(marker,&st)==0;
        const char *fresh=MOD_DIR ".bundled-new";
        mcsm_remove_tree(fresh);
        char print[300];snprintf(print,sizeof(print),"#%s %016llx\n",name,existed?(unsigned long long)folder_print(dest,0):0ull);
        const int changed_by_player=existed && !strstr(record,print);
        int unusable=0;
        const char *error=mcsm_mod_unzip(zip,fresh,&unusable);
        if(error){l_warn("MODS: built-in %s not installed: %s",name,error);mcsm_remove_tree(fresh);continue;}
        if(existed && rename(dest,old)!=0){l_warn("MODS: built-in %s: old copy is in use",name);mcsm_remove_tree(fresh);continue;}
        if(rename(fresh,dest)!=0) {
            if(existed)(void)rename(old,dest);
            mcsm_remove_tree(fresh);continue;
        }
        if(was_off)(void)mkdir(marker,0777);
        if(changed_by_player) {
            /* Not what was installed here: the player's own work stays, switched off. */
            char kept[340],off[380];
            for(unsigned n=1;n<100;n++) {
                if(n==1)snprintf(kept,sizeof(kept),MOD_DIR "%s (old)",name);
                else snprintf(kept,sizeof(kept),MOD_DIR "%s (old %u)",name,n);
                if(stat(kept,&st)==0)continue;
                snprintf(off,sizeof(off),"%s/" DISABLED_MARKER,old);(void)mkdir(off,0777);
                if(rename(old,kept)==0)say("Your changed copy of %.60s was kept, switched off.",name);
                break;
            }
        } else mcsm_remove_tree(old);
        /* Drop the old lines for this name, then add the new ones. */
        char head[210];snprintf(head,sizeof(head),"%s ",name);drop_line(record,head);
        snprintf(head,sizeof(head),"#%s ",name);drop_line(record,head);
        snprintf(print,sizeof(print),"#%s %016llx\n",name,(unsigned long long)folder_print(dest,0));
        if(strlen(record)+strlen(line)+strlen(print)<sizeof(record)){strcat(record,line);strcat(record,print);}
        changed=1;
        say("Installed the built-in mod %.60s.",name);
    }
    closedir(d);
    if(!changed)return;
    if(first) {
        for(unsigned i=0;i<sizeof(bundle_replaces)/sizeof(bundle_replaces[0]);i++) {
            char path[300];struct stat st;
            snprintf(path,sizeof(path),MOD_DIR "%s",bundle_replaces[i]);
            if(stat(path,&st)<0 || !S_ISDIR(st.st_mode))continue;
            strcat(path,"/" DISABLED_MARKER);
            if(mkdir(path,0777)==0)l_info("MODS: switched off %s, the built-in mods replace it",bundle_replaces[i]);
        }
    }
    if(!file_mkpath(BUNDLED_RECORD,0777) || !file_save_atomic(BUNDLED_RECORD,(const uint8_t *)record,strlen(record)))
        l_warn("MODS: could not record the built-in mods");
}
void mcsm_mods_settings_prepare(void) {
    /* Only mod folders participate. Existing same-card rename/merge retains
     * every conflicting asset and does not scan chapters or generate resources.
     * Settle marker moves before a user sees or edits a folder selection. */
    mcsm_content_migrate(DATA_PATH "assets/mods",DATA_PATH "mods");
    if(!file_mkpath(MOD_DIR "ready",0777))mcsm_setup_error("CANNOT CREATE MCSM/MODS.");
    install_bundled_mods();
    tidy_mods_folder();
}
/* Kept a real call: the ARM boot-UI test models it as one step. */
__attribute__((noinline)) void mcsm_mods_refresh(void) {
    mcsm_mods_settings_prepare();
    if(!file_mkpath(MOD_DIR "ready",0777))mcsm_setup_error("CANNOT CREATE MCSM/MODS.");
    if(!mcsm_mods_catalog_refresh())mcsm_setup_error("COULD NOT READ MOD FOLDERS OR SELECTIONS.");
}
unsigned mcsm_mod_count(void) { if(!catalog_ready)mcsm_mods_refresh();return mod_count; }
const char *mcsm_mod_name(unsigned i) { return i<mcsm_mod_count()?mods[i].name:NULL; }
const char *mcsm_mod_title(unsigned i) {
    return i<mcsm_mod_count()?(*mods[i].title?mods[i].title:mods[i].name):NULL;
}
const char *mcsm_mod_detail(unsigned i) { return i<mcsm_mod_count()?mods[i].detail:""; }
const char *mcsm_mod_problem(unsigned i) { return i<mcsm_mod_count()?mods[i].problem:""; }
const char *mcsm_mod_description(unsigned i) {
    return i<mcsm_mod_count() && *mods[i].description?mods[i].description:
        "No description supplied.";
}
int mcsm_mod_enabled(unsigned i) { return i<mcsm_mod_count() && mods[i].enabled; }
int mcsm_mod_set_enabled(unsigned i,int enabled) {
    if(i>=mcsm_mod_count() || (enabled!=0 && enabled!=1))return 0;
    Mod *mod=&mods[i];char path[512];struct stat st;
    unsigned root=(mod->roots&1)?0:1;
    mod_path(path,sizeof(path),mod,root,"");
    if(stat(path,&st)<0 || !S_ISDIR(st.st_mode))return 0;
    mod_path(path,sizeof(path),mod,root,DISABLED_MARKER);
    if(enabled) {
        if(stat(path,&st)==0) {
            if((S_ISDIR(st.st_mode)?rmdir(path):remove(path))!=0)return 0;
        } else if(errno!=ENOENT)return 0;
    } else {
        /* Empty-directory creation/removal is one filesystem operation. No
         * partially written preference or recovery sidecar can flip a mod. */
        if(mkdir(path,0777)!=0 && errno!=EEXIST)return 0;
    }
    mod->enabled=enabled;return 1;
}
/* Put a mod earlier or later. The list order IS the load order, later wins. */
int mcsm_mod_move(unsigned i,int delta) {
    const unsigned count=mcsm_mod_count(),to=i+(unsigned)delta;
    if(i>=count || to>=count || (delta!=1 && delta!=-1))return 0;
    Mod swap=mods[i];mods[i]=mods[to];mods[to]=swap;
    char *text=malloc(MAX_DIRS*sizeof(mods[0].name)+1);size_t size=0;
    if(text) {
        for(unsigned n=0;n<count;n++)
            size+=(size_t)sprintf(text+size,"%s\n",mods[n].name);
        const int ok=file_mkpath(MOD_ORDER,0777) && file_save_atomic(MOD_ORDER,(const uint8_t *)text,size);
        free(text);
        if(ok)return 1;
    }
    swap=mods[i];mods[i]=mods[to];mods[to]=swap;
    return 0;
}
typedef struct { char path[512]; unsigned loose, episode; } ModDir; /* episode 0: all */
static ModDir *dirs;
static char (*archives)[512];
static unsigned dir_count, archive_count, loose_count;
static char *body;
static size_t used;
static void append(const char *fmt,...) {
    va_list ap;va_start(ap,fmt);
    int n=vsnprintf(body+used,DESC_CAP-used,fmt,ap);va_end(ap);
    if(n<0 || (size_t)n>=DESC_CAP-used)mcsm_setup_error("MOD DESCRIPTION TOO LARGE.");
    used+=(size_t)n;
}
static void literal(const char *s) {
    append("\"");
    /* Fixed-width decimal escapes preserve UTF-8 without injecting Lua code. */
    for(const unsigned char *p=(const unsigned char *)s;*p;p++)append("\\%03u",*p);
    append("\"");
}
static int path_cmp(const void *a,const void *b){return strcmp(a,b);}
/* Loose files by name, to tell the player which mods change the same thing. */
enum { MAX_LOOSE_NAMES=8192 };
typedef struct { uint32_t hash; unsigned mod; } LooseName;
static LooseName *loose_names;
static unsigned loose_name_count,scanning_mod;
static uint32_t name_hash(const char *s) {
    uint32_t h=2166136261u;
    for(;*s;s++){unsigned char c=(unsigned char)*s;if(c>='A' && c<='Z')c+=32;h=(h^c)*16777619u;}
    return h;
}
/* ☠ THE ENGINE HANGS FOREVER ON AN ARCHIVE IT CANNOT READ, before its first frame
 * and without an error (device, r315). This checks what a cut-off copy or an
 * archive from another game gets wrong. The three containers are the ones this
 * engine build tests for; later Telltale games use others. */
static const char *archive_problem(const char *path,uint64_t size) {
    uint32_t h[4]={0};uint64_t first=0,last=0;
    FILE *f=fopen(path,"rb");
    if(!f)return "An archive could not be read. Copy the mod again.";
    int ok=fread(h,1,12,f)==12;
    const uint32_t magic=h[0];
    if(!ok) {
        /* shorter than any header: a cut-off copy */
    } else if(magic==0x5454434e) {                      /* TTCN: plain */
        ok=((uint64_t)h[2]<<32|h[1])==size-12;
    } else if(magic==0x5454435a || magic==0x54544345) { /* TTCZ, TTCE: 64 KB blocks */
        const uint64_t table=12+8*((uint64_t)h[2]+1);
        ok=h[1] && h[1]<=0x100000 && h[2] && table<size &&
            fread(&first,1,8,f)==8 && first==table &&
            !fseek(f,(long)(table-8),SEEK_SET) && fread(&last,1,8,f)==8 && last==size;
    } else {
        fclose(f);return "Its archives are for another Telltale game.";
    }
    fclose(f);
    return ok?NULL:"An archive in it is damaged. Copy the mod again.";
}
/* "Episode 3", "Episode 3+4" and "Episodes 1-4" apply only there. One bit for
 * each episode; 0 for any other name. */
static unsigned folder_episodes(const char *name) {
    if(strncasecmp(name,"episode",7))return 0;
    unsigned mask=0,last=0;int range=0;
    for(name+=7;*name;name++) {
        if(*name=='-')range=last!=0;
        if(*name<'0' || *name>'9')continue;
        char *end;const unsigned long n=strtoul(name,&end,10);name=end-1;
        if(n>=1 && n<=8) {
            for(unsigned i=range && last<n?last:(unsigned)n;i<=n;i++)mask|=1u<<i;
            last=(unsigned)n;
        }
        range=0;
    }
    return mask;
}
/* Adds one folder of a mod. Returns 0, or why this mod cannot be used: one bad
 * download must not stop the game or the other mods. */
static const char *scan(const char *dir,unsigned depth,unsigned episodes) {
    DIR *d=mcsm_content_opendir(dir);
    if(!d)return "This folder could not be read.";
    unsigned loose=0,packed=0;struct dirent *ent;const char *error=NULL;
    while(!error && (ent=readdir(d))) {
        if(ent->d_name[0]=='.')continue;
        char path[512];struct stat st;
        if(snprintf(path,sizeof(path),"%s%s",dir,ent->d_name)>=(int)sizeof(path)-1){error="A folder or file name is too long.";break;}
        if(stat(path,&st)<0){error="A file could not be read. Copy the mod again.";break;}
        if(S_ISDIR(st.st_mode)) {
            if(depth>=6)error="Its folders are nested too deep.";
            else {
                const unsigned only=folder_episodes(ent->d_name);
                strcat(path,"/");error=scan(path,depth+1,only?only:episodes);
            }
            continue;
        }
        if(!S_ISREG(st.st_mode) || ignored(ent->d_name))continue;
        const char *ext=strrchr(ent->d_name,'.');
        if(packed_kind(ent->d_name)!=NOT_PACKED)
            error="Contains a packed file. Move the ZIP into the mods folder.";
        else if(st.st_size<=0)error="A file in it is empty. Copy the mod again.";
        else if(!strcasecmp(ext,".ttarch2")) {
            if(archive_count==MAX_ARCHIVES)error="Too many mod archives. The limit is 256.";
            else if(!(error=archive_problem(path,(uint64_t)st.st_size))) {
                strcpy(archives[archive_count++],path);packed++;
            }
        } else {
            loose++;loose_count++;
            if(loose_names && loose_name_count<MAX_LOOSE_NAMES)
                loose_names[loose_name_count++]=(LooseName){name_hash(ent->d_name),scanning_mod};
        }
    }
    closedir(d);
    if(!error && (loose || packed)) {
        for(unsigned e=0;e<=8;e++) {
            if(episodes?!(episodes>>e&1u):e!=0)continue;
            if(dir_count==MAX_DIRS)return "Too many mod folders. The limit is 128.";
            strcpy(dirs[dir_count].path,dir);dirs[dir_count].episode=e;dirs[dir_count++].loose=loose;
        }
    }
    return error;
}
static int scan_alloc(void) {
    dirs=calloc(MAX_DIRS,sizeof(*dirs));archives=calloc(MAX_ARCHIVES,sizeof(*archives));
    dir_count=archive_count=loose_count=loose_name_count=0;
    return dirs && archives;
}
static void scan_free(void) {
    free(dirs);free(archives);free(loose_names);dirs=NULL;archives=NULL;loose_names=NULL;
}
/* Scans one mod into the tables, or leaves them exactly as they were. */
static int scan_mod(unsigned i) {
    const unsigned d=dir_count,a=archive_count,l=loose_count,n=loose_name_count;
    const char *error=NULL;Mod *mod=&mods[i];
    scanning_mod=i;
    for(unsigned root=0;root<2 && !error;root++)if(mod->roots&(1u<<root)) {
        char path[512];
        if(snprintf(path,sizeof(path),"%s%s/",mod_roots[root],mod->name)>=(int)sizeof(path))error="Its folder name is too long.";
        else error=scan(path,1,folder_episodes(mod->name));
    }
    if(!error && dir_count==d)error="No game files in this folder.";
    if(error) {
        dir_count=d;archive_count=a;loose_count=l;loose_name_count=n;
        snprintf(mod->problem,sizeof(mod->problem),"%s",error);
        return 0;
    }
    mod->problem[0]=0;
    qsort(dirs+d,dir_count-d,sizeof(*dirs),path_cmp);
    qsort(archives+a,archive_count-a,sizeof(*archives),path_cmp);
    return 1;
}
static int loose_cmp(const void *a,const void *b) {
    const LooseName *x=a,*y=b;
    return x->hash!=y->hash?(x->hash<y->hash?-1:1):x->mod<y->mod?-1:x->mod>y->mod;
}
/* Settings only: what each mod holds, and which ones replace each other's files. */
void mcsm_mods_inspect(void) {
    const unsigned count=mcsm_mod_count();
    loose_names=malloc(MAX_LOOSE_NAMES*sizeof(*loose_names));
    if(!scan_alloc()){scan_free();return;}
    unsigned char usable[MAX_DIRS]={0};
    for(unsigned i=0;i<count;i++) {
        Mod *mod=&mods[i];
        dir_count=archive_count=loose_count=0;   /* names accumulate, the tables do not */
        usable[i]=(unsigned char)scan_mod(i);
        size_t n=0;
        #define ADD(...) do { if(n<sizeof(mod->detail)) { int w=snprintf(mod->detail+n,sizeof(mod->detail)-n,__VA_ARGS__);if(w>0)n+=(size_t)w; } } while(0)
        mod->detail[0]=0;
        if(*mod->version)ADD("%s%s",mod->version[0]>='0' && mod->version[0]<='9'?"v":"",mod->version);
        if(*mod->author){if(n)ADD(" ");ADD(mcsm_tr("by %s"),mod->author);}
        if(usable[i]) {
            if(archive_count){if(n)ADD(" - ");ADD(mcsm_tr(archive_count==1?"%u archive":"%u archives"),archive_count);}
            if(loose_count){if(n)ADD(" - ");ADD(mcsm_tr(loose_count==1?"%u file":"%u files"),loose_count);}
        }
        if(mod->online) {
            struct stat st;char date[24]="";
            if(stat(MCSM_ONLINE_STAMP,&st)==0)strftime(date,sizeof(date),"%d %b %Y",localtime(&st.st_mtime));
            n=0;ADD("%s%s",mcsm_tr(*date?"Last update: ":"Updates when the game starts with Wi-Fi"),date);
        }
        #undef ADD
    }
    if(loose_names) {
        qsort(loose_names,loose_name_count,sizeof(*loose_names),loose_cmp);
        for(unsigned i=0;i<count;i++) {
            unsigned lost=0,winner=0;
            if(!usable[i] || !mods[i].enabled)continue;
            for(unsigned n=0;n<loose_name_count;n++) {
                if(loose_names[n].mod!=i || (n && loose_names[n-1].hash==loose_names[n].hash && loose_names[n-1].mod==i))continue;
                unsigned best=i;
                for(unsigned j=n+1;j<loose_name_count && loose_names[j].hash==loose_names[n].hash;j++)
                    if(mods[loose_names[j].mod].enabled && loose_names[j].mod>best)best=loose_names[j].mod;
                if(best!=i){lost++;winner=best;}
            }
            if(lost)snprintf(mods[i].detail,sizeof(mods[i].detail),mcsm_tr(lost==1?"%u file replaced by %.60s":"%u files replaced by %.60s"),lost,mcsm_mod_title(winner));
        }
    }
    scan_free();
}
/* The folder of the switched-on mod that wants online files. */
int mcsm_mods_online(char *folder,size_t size) {
    if(!mcsm_mods_enabled())return 0;
    for(unsigned i=0;i<mcsm_mod_count();i++)if(mods[i].online && mods[i].enabled)
        return snprintf(folder,size,"%s%s/",mod_roots[(mods[i].roots&1u)?0:1],mods[i].name)<(int)size;
    return 0;
}
static void clear_description(void) {
    if(remove(MOD_DESC)!=0 && errno!=ENOENT)
        mcsm_setup_error("COULD NOT UPDATE MOD SETTINGS.\nCHECK FREE SPACE, THEN REOPEN THE GAME.");
    (void)remove(MOD_DESC ".new");(void)remove(MOD_DESC ".old");
    (void)rmdir(DATA_PATH "assets/runtime/assets");
}
void mcsm_prepare_mods(void) {
    if(!mcsm_mods_enabled()) { clear_description();return; }
    mcsm_mods_refresh();
    unsigned selected = 0;
    for (unsigned i = 0; i < mod_count; ++i) selected += !!mods[i].enabled;
    if (!selected) { clear_description(); return; }
    if(!scan_alloc()) {
        scan_free();
        mcsm_setup_error("NOT ENOUGH MEMORY TO SCAN MODS.");
    }
    /* Only selected top-level folders become native resource locations, in list
     * order so the last one wins. Disabled mods are never opened. */
    for(unsigned i=0;i<mod_count;i++)if(mods[i].enabled && !scan_mod(i))
        l_warn("MODS: skipped %s: %s",mods[i].name,mods[i].problem);
    _log_print(LT_INFO,"MODS: %u content folders, %u archives, %u loose assets",dir_count,archive_count,loose_count);
    if(!dir_count) {
        scan_free();
        clear_description();return;
    }
    body=malloc(DESC_CAP);used=0;
    if(!body)mcsm_setup_error("NOT ENOUGH MEMORY TO REGISTER MODS.");
    append("-- Generated at boot. Native resource sets; later mods win.\nlocal mods = {\n");
    for(unsigned i=0;i<dir_count;i++) {
        append("{dir=");literal(dirs[i].path);append(",loose=%s,to=\"",dirs[i].loose?"true":"false");
        if(dirs[i].episode)append("<Minecraft10%u>\",needs=\"Minecraft10%u",dirs[i].episode,dirs[i].episode);
        else append("<>");
        append("\",archives={");
        size_t len=strlen(dirs[i].path);
        for(unsigned j=0;j<archive_count;j++) {
            if(strncmp(archives[j],dirs[i].path,len) || strchr(archives[j]+len,'/'))continue;
            literal(archives[j]);append(",");
        }
        append("}},\n");
    }
    /* AssembleResourcesEnd is the engine's extension point. Use the same
     * native set/location APIs and enable order as its assembler, but provide
     * explicit directory IDs instead of treating user paths as Lua patterns. */
    append("}\nlocal previousEnd = AssembleResourcesEnd\n"
        "AssembleResourcesEnd = function()\n"
        "  if previousEnd then previousEnd() end\n"
        "  for i,mod in ipairs(mods) do if not mod.needs or ResourceSetExists(mod.needs) then\n"
        "    local name = \"MCSMVitaMod\" .. i\n"
        "    local logical = \"<\" .. name .. \">\"\n"
        "    local data = name .. \" Game Data\"\n"
        "    local directory = logical .. \"/\"\n"
        "    local set = {name=name, setName=name, logicalName=logical,\n"
        "      logicalDestination=mod.to, priority=10000+i, descriptionPriority=0,\n"
        "      localDir=mod.dir, localDirIncludeBase=true, localDirRecurse=false,\n"
        "      enableMode=\"constant\", version=\"vita\",\n"
        "      gameDataName=data, gameDataPriority=0, gameDataEnableMode=\"constant\",\n"
        "      gameDataArchives=mod.archives}\n"
        "    ResourceCreateLogicalLocation(logical)\n"
        "    ResourceSetCreate(name, set.priority, false, false, false)\n"
        "    ResourceSetMapLocation(name, mod.to, logical)\n"
        "    ResourceSetCreate(data, 0, false, false, false)\n"
        "    ResourceCreateConcreteDirectoryLocation(directory, mod.dir)\n"
        "    ResourceSetMapLocation(data, logical, directory)\n"
        "    for _,path in ipairs(mod.archives) do\n"
        "      local resource = path:match(\"([^/]+)$\")\n"
        "      local id = directory .. resource .. \"/\"\n"
        "      local lower = resource:lower()\n"
        "      local mode = lower:find(\"_mem\",1,true) and \"mem\" or\n"
        "        lower:find(\"_sync\",1,true) and \"hddsync\" or\n"
        "        lower:find(\"_disc\",1,true) and \"none\" or \"hdd\"\n"
        "      ResourceCreateConcreteArchiveLocation(id, resource, directory, mode)\n"
        "      ResourceSetMapLocation(data, logical, id)\n"
        "    end\n"
        "    RegisterResourceDescriptionWithEngine(set)\n"
        "    ResourceSetEnable(data)\n"
        "    ResourceSetEnable(name)\n"
        "  end end\nend\n");
    FILE *f=fopen(MOD_DESC,"rb");int same=0;
    if(f) {
        char *old=malloc(used);
        if(old){same=fread(old,1,used,f)==used && fgetc(f)==EOF && !memcmp(old,body,used);free(old);}
        fclose(f);
    }
    if(!same && (!file_mkpath(MOD_DESC,0777) || !file_save_atomic(MOD_DESC,(const uint8_t *)body,used)))
        mcsm_setup_error("COULD NOT REGISTER MODS.\nCHECK FREE SPACE, THEN REOPEN THE GAME.");
    free(body);body=NULL;scan_free();
    /* Counts starts that never reached the title; mcsm_mods_started clears it. */
    const uint8_t tries=(uint8_t)(mcsm_mods_failed_starts()+1);
    (void)file_save_atomic(START_COUNT,&tries,1);
}
unsigned mcsm_mods_failed_starts(void) {
    FILE *f=fopen(START_COUNT,"rb");
    if(!f)return 0;
    const int n=fgetc(f);fclose(f);
    return n>0 && n<200?(unsigned)n:0;
}
void mcsm_mods_started(void) { (void)remove(START_COUNT); }
