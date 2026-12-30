/* Everything here goes through mcsm_https(), which can only reach the archive.
 * Without cloud saves only the sign-in and the choice lists leave the console.
 * Cloud saves work on a copy, see online_cloud.c. */
#include "utils/online_account.h"
#include "utils/launch_state.h"
#include "utils/online_cloud.h"
#include "utils/online_extras.h"
#include "utils/online_http.h"
#include "utils/dialog.h"
#include "utils/logger.h"
#include "utils/mods.h"
#include "utils/utils.h"
#include <dirent.h>
#include <pthread.h>
#include <psp2/kernel/rng.h>
#include <psp2/kernel/threadmgr.h>
#include <so_util/so_util.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

extern so_module so_mod_gameengine;
#define GAME_SERVER "https://services.telltalegames.com/"
#define CONSOLE_ID DATA_PATH "assets/runtime/online/console-id"
#define SIGN_IN DATA_PATH "assets/runtime/online/sign-in"
enum { MAX_HEADERS=24,HTTP_POST=2 };

int mcsm_account_available(void) {
    static int known=-1;char folder[512];
    if(known<0)known=mcsm_mods_online(folder,sizeof(folder));
    return known;
}
int mcsm_account_signed_in(void) {
    static int (*has_token)(void);
    if(!mcsm_account_available())return 0;
    if(!has_token)has_token=(void *)so_symbol(&so_mod_gameengine,"_ZN18NetworkTelltaleAPI15HasAccountTokenEv");
    return has_token && (has_token()&0xff);
}

/* The game leaves its sign-in and the replies to it beside the saves. */
void mcsm_account_tidy(void) {
    static const char *const left[]={"ttcd.prop","IN_token","IN_ttgaccount","IN_tia_service",
        "IN_developer_feed","IN_choice_tracker"};
    char path[128];
    for(unsigned i=0;i<sizeof(left)/sizeof(*left);i++) {
        snprintf(path,sizeof(path),DATA_PATH "Temp/%s",left[i]);(void)remove(path);
    }
}

/* The game cannot read its own sign-in file back here, so the loader keeps the
 * text. It stays out of the save folder, which people copy and share. */
void mcsm_account_keep(const char *text) {
    if(!*text)(void)remove(SIGN_IN);
    else if(!file_mkpath(SIGN_IN,0777) || !file_save_atomic(SIGN_IN,(const uint8_t *)text,strlen(text)))
        l_warn("ONLINE: could not keep the sign-in");
    mcsm_account_tidy();
}
char *mcsm_account_kept(void) {
    uint8_t *data=NULL;size_t size=0;char *text=NULL;
    if(file_exists(SIGN_IN) && file_load(SIGN_IN,&data,&size) && size<4096 && (text=malloc(size+1))) {
        memcpy(text,data,size);text[size]='\0';
    }
    free(data);
    return text;
}

/* The account page. Switches are empty files; no file means the default (on). */
#define ONLINE_DIR DATA_PATH "assets/runtime/online/"
#define SEND_OFF ONLINE_DIR "send-choices-off"
#define UPDATES_OFF ONLINE_DIR "updates-off"
#define CHOICES_SENT ONLINE_DIR "choices-sent"
static void set_switch(const char *path,int on) {
    if(on)(void)remove(path);
    else if(!file_mkpath(path,0777) || !file_save_atomic(path,(const uint8_t *)"0",1))
        l_warn("ONLINE: could not keep a setting");
}
int mcsm_account_updates_on(void) { return !file_exists(UPDATES_OFF); }
void mcsm_account_set(const char *word) {
    if(!strcmp(word,"send on"))set_switch(SEND_OFF,1);
    else if(!strcmp(word,"send off"))set_switch(SEND_OFF,0);
    else if(!strcmp(word,"updates on"))set_switch(UPDATES_OFF,1);
    else if(!strcmp(word,"updates off"))set_switch(UPDATES_OFF,0);
}
static void when(char *out,size_t size,time_t t) {
    const struct tm *tm=t?localtime(&t):NULL;
    if(!tm || !strftime(out,size,"%d %b %Y %H:%M",tm))*out=0;
}
/* "_saveslot1_id.estore 8959 1765800000": what the choice list was when it was sent. */
static int choice_mark(const char *file,char *out,size_t size) {
    char path[256];struct stat st;
    if(strpbrk(file,"/\\\n ") || snprintf(path,sizeof(path),DATA_PATH "Temp/%s",file)>=(int)sizeof(path) ||
       stat(path,&st)<0)return 0;
    return snprintf(out,size,"%s %ld %ld\n",file,(long)st.st_size,(long)st.st_mtime)<(int)size;
}
static char *sent_list(void) {
    uint8_t *data=NULL;size_t size=0;char *text=calloc(1,1);
    if(text && file_exists(CHOICES_SENT) && file_load(CHOICES_SENT,&data,&size) && size<16384) {
        char *grown=realloc(text,size+1);
        if(grown){text=grown;memcpy(text,data,size);text[size]=0;}
    }
    free(data);
    return text;
}
static int has_line(const char *list,const char *line) {
    const size_t n=strlen(line);
    for(const char *at=list;(at=strstr(at,line));at+=n)if(at==list || at[-1]=='\n')return 1;
    return 0;
}
const char *mcsm_account_choices_due(const char *file) {
    char line[320];
    if(!choice_mark(file,line,sizeof(line)))return "no";
    char *list=sent_list();
    const int sent=list && has_line(list,line);
    free(list);
    return sent?"no":"yes";
}
static void note_sent(const char *line) {
    char *list=sent_list();if(!list)return;
    const size_t name=strcspn(line," "),cap=strlen(list)+strlen(line)+1;
    char *out=malloc(cap);size_t n=0;
    if(!out){free(list);return;}
    /* Keeps the other saves' lines, drops this save's old one. */
    for(char *at=list,*end;*at;at=end) {
        end=strchr(at,'\n');end=end?end+1:at+strlen(at);
        if(strncmp(at,line,name+1)){memcpy(out+n,at,(size_t)(end-at));n+=(size_t)(end-at);}
    }
    memcpy(out+n,line,strlen(line));n+=strlen(line);
    if(!file_mkpath(CHOICES_SENT,0777) || !file_save_atomic(CHOICES_SENT,(const uint8_t *)out,n))
        l_warn("ONLINE: could not note the sent choices");
    free(out);free(list);
}
/* r324: the engine sends the lists later, on a thread of its own. A list counts
 * as sent when the archive has taken the request that holds it. */
static struct { char line[320],name[64]; } queued[10];
static unsigned queued_count,queued_failed;
static pthread_mutex_t queued_lock=PTHREAD_MUTEX_INITIALIZER;
void mcsm_account_choices_queued(const char *file) {
    char line[320],name[64];const char *slot=strstr(file,"_saveslot"),*end=strstr(file,".estore");
    /* The name the menu script gives the list: "saveslot_choices_1_id". */
    if(slot!=file || !end || !choice_mark(file,line,sizeof(line)) ||
       snprintf(name,sizeof(name),"saveslot_choices_%.*s",(int)(end-file-9),file+9)>=(int)sizeof(name))return;
    pthread_mutex_lock(&queued_lock);
    unsigned i=0;
    while(i<queued_count && strcmp(queued[i].name,name))i++;
    if(!queued_count)queued_failed=0;
    if(i<10) {
        strcpy(queued[i].line,line);strcpy(queued[i].name,name);
        if(i==queued_count)queued_count++;
    }
    pthread_mutex_unlock(&queued_lock);
}
static void choices_answered(const char *body,int ok) {
    pthread_mutex_lock(&queued_lock);
    for(unsigned i=0;i<queued_count;)if(strstr(body,queued[i].name)) {
        if(ok)note_sent(queued[i].line);else queued_failed=1;
        queued[i]=queued[--queued_count];
    } else i++;
    pthread_mutex_unlock(&queued_lock);
}
const char *mcsm_account_choices_state(void) {
    pthread_mutex_lock(&queued_lock);
    const char *state=queued_count?"waiting":queued_failed?"failed":"sent";
    pthread_mutex_unlock(&queued_lock);
    return state;
}
/* What the account page shows. Values never hold a newline. No sign-in secret:
 * the address comes from the menu script, which has it already. */
const char *mcsm_account_info(void) {
    static char text[2048];
    size_t n=0;char date[40];struct stat st;
    #define PUT(...) do { if(n<sizeof(text)) { int w=snprintf(text+n,sizeof(text)-n,__VA_ARGS__);if(w>0)n+=(size_t)w; } } while(0)
    char folder[512]="";
    (void)mcsm_mods_online(folder,sizeof(folder));
    PUT("server\nservices.theinteractivearchive.com\nmod\n%s\n",folder);
    PUT("send\n%s\nupdates\n%s\ncloud\n%s\n",file_exists(SEND_OFF)?"off":"on",
        mcsm_account_updates_on()?"on":"off",mcsm_cloud_enabled()?"on":"off");
    when(date,sizeof(date),stat(MCSM_ONLINE_STAMP,&st)==0?st.st_mtime:0);PUT("checked\n%s\n",date);
    /* Saves: every file of slot N is _saveslotN_* or saveslotN.bundle. */
    struct { unsigned files;long bytes;time_t last; } slot[10];
    memset(slot,0,sizeof(slot));
    DIR *dir=opendir(DATA_PATH "Temp");struct dirent *ent;
    while(dir && (ent=readdir(dir))) {
        const char *name=ent->d_name;unsigned k;
        if(!strncmp(name,"_saveslot",9))k=(unsigned)(name[9]-'0');
        else if(!strncmp(name,"saveslot",8) && strstr(name,".bundle"))k=(unsigned)(name[8]-'0');
        else continue;
        char path[300];
        if(k<1 || k>9 || snprintf(path,sizeof(path),DATA_PATH "Temp/%s",name)>=(int)sizeof(path) ||
           stat(path,&st)<0 || !S_ISREG(st.st_mode))continue;
        slot[k].files++;slot[k].bytes+=(long)st.st_size;
        if(st.st_mtime>slot[k].last)slot[k].last=st.st_mtime;
    }
    if(dir)closedir(dir);
    for(unsigned k=1;k<10;k++)if(slot[k].files) {
        char estore[32];snprintf(estore,sizeof(estore),"_saveslot%u_id.estore",k);
        when(date,sizeof(date),slot[k].last);
        PUT("slot%u\n%s|%u|%ld|%s\n",k,date,slot[k].files,(slot[k].bytes+1023)/1024,
            !strcmp(mcsm_account_choices_due(estore),"no")?"sent":"due");
    }
    unsigned kept=0;
    if((dir=opendir(DATA_PATH "replaced-saves"))) {
        while((ent=readdir(dir)))if(ent->d_name[0]!='.')kept++;
        closedir(dir);
    }
    PUT("replaced\n%u\n",kept);
    #undef PUT
    return text;
}

/* The archive counts each console once. This is a random number made for that,
 * so the Vita's own ID is never sent. */
static const char *console_id_once(char *id) {
    unsigned char random[16];uint8_t *data=NULL;size_t size=0;
    if(*id)return id;
    if(file_exists(CONSOLE_ID) && file_load(CONSOLE_ID,&data,&size) && size==32) {
        memcpy(id,data,32);free(data);return id;
    }
    free(data);
    if(sceKernelGetRandomNumber(random,sizeof(random))<0)return "";
    for(int i=0;i<16;i++)snprintf(id+i*2,3,"%02x",random[i]);
    if(!file_mkpath(CONSOLE_ID,0777) || !file_save_atomic(CONSOLE_ID,(const uint8_t *)id,32))
        l_warn("ONLINE: could not keep the console number");
    return id;
}
/* One request makes the number; another at the same moment waits for the whole of it. */
static const char *console_id(void) {
    static char id[33];
    static atomic_flag busy=ATOMIC_FLAG_INIT;
    while(atomic_flag_test_and_set_explicit(&busy,memory_order_acquire))sceKernelDelayThread(1000);
    const char *made=console_id_once(id);
    atomic_flag_clear_explicit(&busy,memory_order_release);
    return made;
}
/* Swaps the text in "key":"text". Returns new memory, or NULL on no memory. */
static char *with_value(char *body,const char *key,const char *value) {
    char name[40];snprintf(name,sizeof(name),"\"%s\":\"",key);
    char *at=strstr(body,name),*end=at?at+strlen(name):NULL;
    if(!at)return body;
    char *from=end;
    while(*end && *end!='"')end+=end[0]=='\\' && end[1]?2:1;
    const size_t head=(size_t)(from-body),middle=strlen(value),tail=strlen(end);
    char *out=malloc(head+middle+tail+1);
    if(out){memcpy(out,body,head);memcpy(out+head,value,middle);memcpy(out+head+middle,end,tail+1);}
    memset(body,0,strlen(body));free(body);
    return out;
}

/* The engine's std::map of String to String, read in order. */
typedef struct Node { int colour;struct Node *parent,*left,*right;char *key,*value; } Node;
static Node *next_node(Node *n) {
    if(n->right){for(n=n->right;n->left;)n=n->left;return n;}
    Node *up=n->parent;
    while(n==up->right){n=up;up=up->parent;}
    return n->right!=up?up:n;
}
static unsigned copy_headers(char *map,char **lines,int named) {
    unsigned count=0;
    if(named && (lines[0]=malloc(64)))snprintf(lines[count++],64,"X-TTG-machineId: %s",console_id());
    Node *const end=(Node *)(map+8);
    for(Node *n=*(Node **)(map+0x10);n && n!=end && count<MAX_HEADERS;n=next_node(n)) {
        const char *value=n->value;
        if(!strcasecmp(n->key,"X-TTG-machineId") || !strcasecmp(n->key,"X-TTG-machineUser"))continue;
        if(strpbrk(n->key,"\r\n:") || strpbrk(value,"\r\n"))continue;
        const size_t size=strlen(n->key)+strlen(value)+3;
        if((lines[count]=malloc(size)))snprintf(lines[count++],size,"%s: %s",n->key,value);
    }
    return count;
}
typedef struct { const char *path;char **headers;const char *body;size_t size;int seconds,put,ok;McsmReply reply; } Job;
/* The engine's own threads are too small for a secure connection. */
static int job_thread(SceSize args,void *argp) {
    (void)args;Job *job=*(Job **)argp;
    job->ok=(job->put?mcsm_https_put:mcsm_https)(job->path,(const char *const *)job->headers,job->body,job->size,job->seconds,&job->reply);
    return sceKernelExitThread(0);
}
static void run_job(Job *job) {
    const SceUID thread=sceKernelCreateThread("mcsm_online_call",job_thread,0x10000110,0x20000,0,0,NULL);
    if(thread<0)return;
    if(sceKernelStartThread(thread,sizeof(job),&job)>=0)(void)sceKernelWaitThreadEnd(thread,NULL,NULL);
    sceKernelDeleteThread(thread);
}
/* They held the sign-in. */
static void wipe_lines(char **lines) {
    for(unsigned i=0;lines[i];i++){memset(lines[i],0,strlen(lines[i]));free(lines[i]);lines[i]=NULL;}
}
static int allowed(const char *url,int method,const char *body,const char **path) {
    if(strncmp(url,GAME_SERVER,sizeof(GAME_SERVER)-1))return 0;
    /* "Refresh" on the My Choices page: the public list, nothing sent along.
     * Not while starting, which never waits for a server. */
    if(method!=HTTP_POST) {
        *path="1/bulkresource/";
        return !*body && strstr(url,"/bulkresource") && !strchr(url,'?') && launch_state_local_content_ready();
    }
    if(!*body)return 0;
    /* The game signs in at version 2 and sends lists to version 1. */
    static const char *const calls[]={"1/auth/","2/auth/","1/bulkresource/","2/bulkresource/","1/cloudsync/","2/cloudsync/"};
    for(unsigned i=0;i<6;i++)if(!strcmp(url+sizeof(GAME_SERVER)-1,calls[i])) {
        *path=calls[i];
        if(i>=4)return mcsm_cloud_ready() && mcsm_account_signed_in();
        return i<2?strstr(body,"\"ttgaccount\"")!=NULL:mcsm_account_signed_in();
    }
    return 0;
}
static void set_text(char **string,const char *text,size_t size) {
    static void (*assign)(char **,const char *,unsigned);
    if(!assign)assign=(void *)so_symbol(&so_mod_gameengine,"_ZNSbIcSt11char_traitsIcE15StringAllocatorIcEE6assignEPKcj");
    if(assign)assign(string,text,(unsigned)size);
}
static void read_headers(char *text,char *map) {
    void (*construct)(void *,void *)=(void *)so_symbol(&so_mod_gameengine,"_ZN16HTTPHeaderParserC1ER3MapI6StringS1_St4lessIS1_EE");
    unsigned (*line)(void *,unsigned,unsigned,void *)=(void *)so_symbol(&so_mod_gameengine,"_ZN16HTTPHeaderParser7HandlerEPvjjS0_");
    uint32_t parser[8]={0};
    if(!text || !construct || !line)return;
    construct(parser,map);
    for(char *end;(end=strstr(text,"\r\n"));text=end+2)line(text,1,(unsigned)(end+2-text),parser);
}
/* The engine calls every HTTP error "Offline", so a refused code looked like no
 * Wi-Fi. The menu asks here what the last sign-in really got. */
static int sign_in_status;
const char *mcsm_account_answer(void) {
    const int s=sign_in_status;
    if(s==401 || s==403)return "refused";
    return s>=200 && s<500 && s!=408 && s!=429?"answered":"";
}
int mcsm_account_fetch(void *self,char **url,int method,char **body,int seconds,char *headers,char **response) {
    char *lines[MAX_HEADERS+1]={0};char *text=NULL;
    Job job={.headers=lines,.seconds=seconds>0 && seconds<30?seconds:30};
    (void)self;
    const int post=method==HTTP_POST;
    if(allowed(*url,method,*body,&job.path) && (!post || *console_id())) {
        text=strdup(*body);
        if(text && post)text=with_value(text,"machine_id",console_id());
        if(text && post)text=with_value(text,"machine_user","Vita");
    }
    l_info("ONLINE: the game asks for %s, kind %d, %u bytes: %s",*url,method,(unsigned)strlen(*body),text?"allowed":"refused");
    if(text) {
        if(post){job.body=text;job.size=strlen(text);}
        (void)copy_headers(headers,lines,post);
        run_job(&job);
    }
    if(job.path && strstr(job.path,"/auth/"))sign_in_status=job.reply.status;
    if(post && strstr(*url,"/bulkresource"))choices_answered(*body,job.ok);
    if(job.ok && job.reply.body) {
        set_text(response,job.reply.body,job.reply.size);
        read_headers(job.reply.headers,(char *)(response+3));
    } else set_text(response+1,"Offline",7);
    response[2]=(char *)(intptr_t)job.reply.status;
    mcsm_reply_free(&job.reply);
    wipe_lines(lines);
    if(text){memset(text,0,strlen(text));free(text);}
    return job.ok;
}

/* The files of a cloud save. Both replace the engine's own transfers, whose
 * reader and writer also work out the checksum the engine compares. */
static int cloud_address(const char *url,const char **path) {
    /* The archive writes http:// here. mcsm_https() makes it https in any case. */
    static const char *const hosts[]={"https://services.theinteractivearchive.com/","http://services.theinteractivearchive.com/",GAME_SERVER};
    for(unsigned i=0;i<3;i++)if(!strncmp(url,hosts[i],strlen(hosts[i]))) {
        *path=url+strlen(hosts[i]);
        return mcsm_cloud_ready() && mcsm_account_signed_in();
    }
    const char *host=strstr(url,"://");host=host?host+3:url;
    l_warn("ONLINE: a cloud file at %.*s was refused",(int)strcspn(host,"/?"),host);
    return 0;
}
typedef struct { uint32_t word[64]; } Stream;   /* HTTPContentReader or Writer */
static int stream_open(Stream *s,int writer,void *place,char **name,char **response) {
    void (*read)(void *,void *,char **)=(void *)so_symbol(&so_mod_gameengine,"_ZN17HTTPContentReaderC1E3PtrI24ResourceConcreteLocationE6String");
    void (*write)(void *,void *,char **,char **)=(void *)so_symbol(&so_mod_gameengine,"_ZN17HTTPContentWriterC1E3PtrI24ResourceConcreteLocationERK6StringPS3_");
    memset(s,0,sizeof(*s));
    if(writer?!write:!read)return 0;
    if(writer)write(s,place,name,response);else read(s,place,name);
    return 1;
}
static void stream_end(Stream *s,int writer,int done,char **response) {
    void (*close)(void *)=(void *)so_symbol(&so_mod_gameengine,writer?"_ZN17HTTPContentWriter5CloseEv":"_ZN17HTTPContentReader5CloseEv");
    void (*destroy)(void *)=(void *)so_symbol(&so_mod_gameengine,writer?"_ZN17HTTPContentWriterD1Ev":"_ZN17HTTPContentReaderD1Ev");
    if(done && close) {
        close(s);
        const char *sum=(const char *)(uintptr_t)s->word[writer?0x6c/4:0x68/4];
        set_text(response,sum,strlen(sum));
    }
    if(destroy)destroy(s);
}
int mcsm_account_push(void *self,char **url,void *place,char **name,int size,char *headers,char **response) {
    unsigned (*read)(void *,unsigned,unsigned,void *)=(void *)so_symbol(&so_mod_gameengine,"_ZN17HTTPContentReader7HandlerEPvjjS0_");
    char *lines[MAX_HEADERS+1]={0};char *data=NULL;Stream stream;
    Job job={.headers=lines,.seconds=30,.put=1};
    (void)self;
    if(read && size>0 && size<=0x400000 && cloud_address(*url,&job.path) && *console_id() && (data=malloc((size_t)size+1)) &&
       stream_open(&stream,0,place,name,NULL)) {
        while(job.size<=(size_t)size) {
            const unsigned n=read(data+job.size,1,(unsigned)((size_t)size+1-job.size),&stream);
            if(!n || n>(size_t)size+1-job.size)break;
            job.size+=n;
        }
        if(job.size==(size_t)size) {
            job.body=data;(void)copy_headers(headers,lines,1);run_job(&job);
        }
        stream_end(&stream,0,job.ok,response);
    }
    l_info("ONLINE: cloud upload of %s, %d bytes: %s",*name,size,job.ok?"done":"failed");
    if(job.ok){mcsm_cloud_sent(*name);read_headers(job.reply.headers,(char *)(response+3));}
    else set_text(response+1,"Offline",7);
    response[2]=(char *)(intptr_t)job.reply.status;
    mcsm_reply_free(&job.reply);wipe_lines(lines);free(data);
    return job.ok;
}
int mcsm_account_pull(void *self,char **url,void *place,char **name,int size,char *headers,char **response) {
    unsigned (*write)(void *,unsigned,unsigned,void *)=(void *)so_symbol(&so_mod_gameengine,"_ZN17HTTPContentWriter7HandlerEPvjjS0_");
    char *lines[MAX_HEADERS+1]={0};Stream stream;int stored=0;
    Job job={.headers=lines,.seconds=30};
    (void)self;
    if(write && cloud_address(*url,&job.path)) {
        (void)copy_headers(headers,lines,1);run_job(&job);
        if(job.ok && job.reply.size && (size<=0 || job.reply.size==(size_t)size) && mcsm_cloud_receiving() &&
           stream_open(&stream,1,place,name,response)) {
            stored=write(job.reply.body,1,(unsigned)job.reply.size,&stream)==job.reply.size;
            stream_end(&stream,1,stored,response);
        }
    }
    l_info("ONLINE: cloud download of %s, %d bytes: %s",*name,size,stored?"done":"failed");
    if(stored)read_headers(job.reply.headers,(char *)(response+3));
    else set_text(response+1,"Offline",7);
    response[2]=(char *)(intptr_t)job.reply.status;
    mcsm_reply_free(&job.reply);wipe_lines(lines);
    return stored;
}

static enum { BOX_CLOSED,BOX_ADDRESS,BOX_CODE,BOX_DONE } box;
static char box_text[2][128];
static int box_cancelled;
void mcsm_account_box_clear(void) {
    memset(box_text,0,sizeof(box_text));box=BOX_CLOSED;box_cancelled=1;
}
void mcsm_account_box_open(void) {
    mcsm_account_box_clear();
    mcsm_ime_begin_account("Archive sign-in address");box=BOX_ADDRESS;
}
int mcsm_account_box_finished(void) {
    if(box!=BOX_ADDRESS && box!=BOX_CODE)return 1;
    if(!mcsm_vkbd_finished())return 0;
    int cancelled=0;
    const char *typed=mcsm_vkbd_result(&cancelled);
    while(*typed==' ')typed++;
    char *to=box_text[box-BOX_ADDRESS];
    snprintf(to,sizeof(box_text[0]),"%s",typed);
    for(size_t n=strlen(to);n && to[n-1]==' ';)to[--n]='\0';
    mcsm_vkbd_reset();
    if(cancelled || !*to){box=BOX_DONE;return 1;}
    if(box==BOX_CODE){box_cancelled=0;box=BOX_DONE;return 1;}
    mcsm_ime_begin_account("Console code (not your password)");box=BOX_CODE;
    return 0;
}
int mcsm_account_box_result(const char **address,const char **code) {
    *address=box_text[0];*code=box_text[1];
    return box==BOX_DONE && !box_cancelled;
}

/* Runs once in each menu. The game's own cloud saves stay off in both cases. */
#define MENU_START \
"if rawget(_G,'__mcsm_menu_policy') or type(Menu_Add)~='function' or\n" \
"   type(UI_Confirm)~='function' or type(Main_AccountLink)~='function' then return end\n" \
"__mcsm_menu_policy=true\n" \
"SessionProperties_Set('Menu - Account Link First Splash',true,'bool')\n" \
"SaveLoad_SyncToCloudSave=function() return false end\n" \
/* The loader's own menu texts, in the languages of the game. */ \
"local words={\n" \
"english={\n" \
" name='Online Account',\n" \
" missing='Not installed',\n" \
" wait='Signing in...',\n" \
" ask='Sign in with the address and console code from your account page. Your choices then count in the player percentages. The game works the same without it.',\n" \
" on='You are signed in. Your choices are sent when this menu opens.',\n" \
" leave='Sign out',\n" \
" left='You are signed out on this console.',\n" \
" done='You are signed in. This console remembers it, and your choices now count in the player percentages.',\n" \
" wrong='The archive did not accept this address and code. Use the console code from your account page, not your password.',\n" \
" none='The archive did not answer. Check the Wi-Fi and try again later. The game works without it.',\n" \
" more='More...',\n" \
" pick='Turn cloud saves on or off, or sign out on this console.',\n" \
" cloud='Cloud saves',\n" \
" cloud_ask='Cloud saves copy Save 1 to your archive account, so you can continue it on another device. It is compared each time the game starts. Your save here is only replaced if you say so.',\n" \
" cloud_on='Cloud saves are on. Save 1 is compared with the archive each time the game starts.',\n" \
" turn_on='Turn on',\n" \
" turn_off='Turn off',\n" \
" both='Save 1 on this console and the one in the archive are different. Which one do you want to keep? The other one is replaced.',\n" \
" arrived='The archive has another Save 1. Use it on this console? The game restarts, and your old save goes to the replaced-saves folder. If not, yours replaces it in the archive.',\n" \
" use='Use it',\n" \
" keep='Keep mine',\n" \
" failed='Cloud saves did not work this time. Your save was not changed.',\n" \
"},\n" \
"french={\n" \
" name='Compte en ligne',\n" \
" missing='Non installé',\n" \
" wait='Connexion...',\n" \
" ask='Connectez-vous avec l\\'adresse et le code console de votre page de compte. Vos choix compteront alors dans les pourcentages. Le jeu fonctionne aussi sans compte.',\n" \
" on='Vous êtes connecté. Vos choix sont envoyés à l\\'ouverture de ce menu.',\n" \
" leave='Déconnexion',\n" \
" left='Cette console est déconnectée.',\n" \
" done='Vous êtes connecté. La console s\\'en souvient et vos choix comptent dans les pourcentages.',\n" \
" wrong='Adresse ou code refusé. Utilisez le code console de votre page de compte, pas votre mot de passe.',\n" \
" none='L\\'archive ne répond pas. Vérifiez le Wi-Fi et réessayez plus tard. Le jeu fonctionne sans.',\n" \
" more='Plus...',\n" \
" pick='Activer ou désactiver les sauvegardes en ligne, ou vous déconnecter sur cette console.',\n" \
" cloud='Sauvegardes en ligne',\n" \
" cloud_ask='Copie la sauvegarde 1 sur votre compte de l\\'archive pour la continuer sur un autre appareil. Comparaison à chaque lancement du jeu. La sauvegarde d\\'ici n\\'est remplacée que si vous le voulez.',\n" \
" cloud_on='Sauvegardes en ligne activées. La sauvegarde 1 est comparée à l\\'archive à chaque lancement du jeu.',\n" \
" turn_on='Activer',\n" \
" turn_off='Désactiver',\n" \
" both='La sauvegarde 1 de cette console et celle de l\\'archive sont différentes. Laquelle garder ? L\\'autre sera remplacée.',\n" \
" arrived='L\\'archive a une autre sauvegarde 1. L\\'utiliser ici ? Le jeu redémarre et l\\'ancienne va dans le dossier replaced-saves. Sinon, la vôtre la remplace dans l\\'archive.',\n" \
" use='L\\'utiliser',\n" \
" keep='Garder la mienne',\n" \
" failed='Les sauvegardes en ligne n\\'ont pas fonctionné cette fois. Votre sauvegarde n\\'a pas changé.',\n" \
"},\n" \
"german={\n" \
" name='Online-Konto',\n" \
" missing='Nicht installiert',\n" \
" wait='Anmeldung...',\n" \
" ask='Melde dich mit der Adresse und dem Konsolencode von deiner Kontoseite an. Deine Entscheidungen zählen dann in den Prozentwerten. Das Spiel läuft auch ohne Konto.',\n" \
" on='Du bist angemeldet. Deine Entscheidungen werden gesendet, wenn dieses Menü öffnet.',\n" \
" leave='Abmelden',\n" \
" left='Diese Konsole ist abgemeldet.',\n" \
" done='Du bist angemeldet. Die Konsole merkt sich das, und deine Entscheidungen zählen jetzt mit.',\n" \
" wrong='Adresse oder Code wurde nicht angenommen. Nimm den Konsolencode von deiner Kontoseite, nicht dein Passwort.',\n" \
" none='Das Archiv antwortet nicht. Prüfe das WLAN und versuche es später. Das Spiel läuft auch ohne.',\n" \
" more='Mehr...',\n" \
" pick='Cloud-Speicher ein- oder ausschalten oder auf dieser Konsole abmelden.',\n" \
" cloud='Cloud-Speicher',\n" \
" cloud_ask='Kopiert Spielstand 1 in dein Archiv-Konto, damit du ihn auf einem anderen Gerät fortsetzen kannst. Verglichen wird bei jedem Spielstart. Dein Spielstand hier wird nur ersetzt, wenn du es willst.',\n" \
" cloud_on='Der Cloud-Speicher ist an. Spielstand 1 wird bei jedem Spielstart mit dem Archiv verglichen.',\n" \
" turn_on='Einschalten',\n" \
" turn_off='Ausschalten',\n" \
" both='Spielstand 1 auf dieser Konsole und der im Archiv sind verschieden. Welchen möchtest du behalten? Der andere wird ersetzt.',\n" \
" arrived='Im Archiv liegt ein anderer Spielstand 1. Hier verwenden? Das Spiel startet neu, dein alter kommt in den Ordner replaced-saves. Sonst ersetzt deiner den im Archiv.',\n" \
" use='Verwenden',\n" \
" keep='Meinen behalten',\n" \
" failed='Der Cloud-Speicher hat diesmal nicht funktioniert. Dein Spielstand wurde nicht geändert.',\n" \
"},\n" \
"spanish={\n" \
" name='Cuenta en línea',\n" \
" missing='No instalado',\n" \
" wait='Iniciando sesión...',\n" \
" ask='Inicia sesión con la dirección y el código de consola de tu página de cuenta. Tus decisiones contarán en los porcentajes. El juego funciona igual sin cuenta.',\n" \
" on='Has iniciado sesión. Tus decisiones se envían al abrir este menú.',\n" \
" leave='Cerrar sesión',\n" \
" left='Se ha cerrado la sesión en esta consola.',\n" \
" done='Has iniciado sesión. La consola lo recordará y tus decisiones ya cuentan en los porcentajes.',\n" \
" wrong='El archivo no aceptó la dirección o el código. Usa el código de consola de tu página de cuenta, no tu contraseña.',\n" \
" none='El archivo no responde. Revisa el Wi-Fi e inténtalo más tarde. El juego funciona sin él.',\n" \
" more='Más...',\n" \
" pick='Activa o desactiva el guardado en la nube, o cierra la sesión en esta consola.',\n" \
" cloud='Guardado en la nube',\n" \
" cloud_ask='Copia la partida 1 en tu cuenta del archivo para seguirla en otro dispositivo. Se compara cada vez que empieza el juego. Tu partida de aquí solo se reemplaza si tú lo dices.',\n" \
" cloud_on='El guardado en la nube está activado. La partida 1 se compara con el archivo cada vez que empieza el juego.',\n" \
" turn_on='Activar',\n" \
" turn_off='Desactivar',\n" \
" both='La partida 1 de esta consola y la del archivo son diferentes. ¿Cuál quieres conservar? La otra se reemplaza.',\n" \
" arrived='El archivo tiene otra partida 1. ¿Usarla aquí? El juego se reinicia y la tuya va a la carpeta replaced-saves. Si no, la tuya la reemplaza en el archivo.',\n" \
" use='Usarla',\n" \
" keep='Conservar la mía',\n" \
" failed='El guardado en la nube no funcionó esta vez. Tu partida no ha cambiado.',\n" \
"},\n" \
"portuguese={\n" \
" name='Conta online',\n" \
" missing='Não instalado',\n" \
" wait='Entrando...',\n" \
" ask='Entre com o endereço e o código de console da sua página de conta. Suas escolhas contarão nas porcentagens. O jogo funciona igual sem conta.',\n" \
" on='Você entrou na conta. Suas escolhas são enviadas quando este menu abre.',\n" \
" leave='Sair da conta',\n" \
" left='Você saiu da conta neste console.',\n" \
" done='Você entrou na conta. O console vai lembrar, e suas escolhas já contam nas porcentagens.',\n" \
" wrong='O endereço ou o código não foi aceito. Use o código de console da sua página de conta, não a senha.',\n" \
" none='O arquivo não respondeu. Verifique o Wi-Fi e tente mais tarde. O jogo funciona sem ele.',\n" \
" more='Mais...',\n" \
" pick='Ative ou desative o salvamento na nuvem, ou saia da conta neste console.',\n" \
" cloud='Salvamento na nuvem',\n" \
" cloud_ask='Copia o jogo salvo 1 para sua conta do arquivo, para continuar em outro aparelho. A comparação é feita sempre que o jogo inicia. Seu jogo salvo aqui só é substituído se você quiser.',\n" \
" cloud_on='O salvamento na nuvem está ativado. O jogo salvo 1 é comparado com o arquivo sempre que o jogo inicia.',\n" \
" turn_on='Ativar',\n" \
" turn_off='Desativar',\n" \
" both='O jogo salvo 1 deste console e o do arquivo são diferentes. Qual você quer manter? O outro é substituído.',\n" \
" arrived='O arquivo tem outro jogo salvo 1. Usar aqui? O jogo reinicia e o seu vai para a pasta replaced-saves. Se não, o seu substitui o do arquivo.',\n" \
" use='Usar',\n" \
" keep='Manter o meu',\n" \
" failed='O salvamento na nuvem não funcionou desta vez. Seu jogo salvo não mudou.',\n" \
"},\n" \
"russian={\n" \
" name='Аккаунт',\n" \
" missing='Не установлен',\n" \
" wait='Вход...',\n" \
" ask='Войдите с адресом и кодом консоли со страницы аккаунта. Ваши решения войдут в проценты. Игра работает и без аккаунта.',\n" \
" on='Вы вошли. Ваши решения отправляются при открытии этого меню.',\n" \
" leave='Выйти',\n" \
" left='Вы вышли из аккаунта на этой консоли.',\n" \
" done='Вы вошли. Консоль это запомнит, а ваши решения войдут в проценты.',\n" \
" wrong='Адрес или код не принят. Нужен код консоли со страницы аккаунта, а не пароль.',\n" \
" none='Архив не отвечает. Проверьте Wi-Fi и повторите позже. Игра работает и без него.',\n" \
" more='Еще...',\n" \
" pick='Включите или выключите облачные сохранения либо выйдите на этой консоли.',\n" \
" cloud='Облачные сохранения',\n" \
" cloud_ask='Сохранение 1 копируется в ваш аккаунт архива, чтобы продолжить на другом устройстве. Сравнение идет при каждом запуске игры. Сохранение здесь заменяется только с вашего согласия.',\n" \
" cloud_on='Облачные сохранения включены. Сохранение 1 сравнивается с архивом при каждом запуске игры.',\n" \
" turn_on='Включить',\n" \
" turn_off='Выключить',\n" \
" both='Сохранение 1 на этой консоли и в архиве различаются. Какое оставить? Другое будет заменено.',\n" \
" arrived='В архиве другое сохранение 1. Использовать его здесь? Игра перезапустится, а ваше попадет в папку replaced-saves. Если нет, ваше заменит его в архиве.',\n" \
" use='Использовать',\n" \
" keep='Оставить мое',\n" \
" failed='Облачные сохранения в этот раз не сработали. Ваше сохранение не изменилось.',\n" \
"},\n" \
"chinese={\n" \
" name='在线账户',\n" \
" missing='未安装',\n" \
" wait='正在登录...',\n" \
" ask='请使用账户页面上的登录名和主机代码登录。您的选择将计入玩家百分比。不登录也能正常游戏。',\n" \
" on='您已登录。打开此菜单时会发送您的选择。',\n" \
" leave='退出登录',\n" \
" left='已在此主机上退出登录。',\n" \
" done='您已登录。主机会记住登录，您的选择将计入百分比。',\n" \
" wrong='登录名或代码不正确。请使用账户页面上的主机代码，而不是密码。',\n" \
" none='服务器没有回应。请检查 Wi-Fi，稍后再试。不登录也能游戏。',\n" \
" more='更多...',\n" \
" pick='打开或关闭云存档，或在此主机上退出登录。',\n" \
" cloud='云存档',\n" \
" cloud_ask='将存档 1 复制到您的服务器账户，以便在其他设备上继续。每次启动游戏时会进行比较。只有您同意，这里的存档才会被替换。',\n" \
" cloud_on='云存档已打开。每次启动游戏时，存档 1 会与服务器比较。',\n" \
" turn_on='打开',\n" \
" turn_off='关闭',\n" \
" both='此主机上的存档 1 与服务器上的不同。您想保留哪一个？另一个会被替换。',\n" \
" arrived='服务器上有另一个存档 1。要在这里使用吗？游戏会重新启动，旧存档会移到 replaced-saves 文件夹。否则您的存档会替换服务器上的。',\n" \
" use='使用',\n" \
" keep='保留我的',\n" \
" failed='这次云存档没有成功。您的存档没有改变。',\n" \
"},\n" \
"}\n" \
"local spoken=string.lower(LangGetCurLanguage and LangGetCurLanguage() or '')\n" \
"words=words[string.find(spoken,'chinese') and 'chinese' or spoken] or words.english\n" \
"local add=Menu_Add\n" \
"Menu_Add=function(kind,name,text,command,...)\n" \
"  if command=='Menu_AccountSettings()' then return nil end\n" \
"  if command=='Main_AccountLink()' then text=words.name end\n" \
"  return add(kind,name,text,command,...)\n" \
"end\n" \
/* Six buttons reach down to the button hint, so it moves below the last one. */ \
"if type(Legend)=='table' then\n" \
"  local place=Legend.Place\n" \
"  Legend.Place=function(self)\n" \
"    place(self)\n" \
"    if self.parent and self.parent.agent and AgentGetName(self.parent.agent)=='ui_menuMain' then\n" \
"      local at=AgentGetPos(self.agent)\n" \
"      at.y=-4.63\n" \
"      AgentSetPos(self.agent,at)\n" \
"    end\n" \
"  end\n" \
"end\n" \
/* Episodes whose files are missing were announced as still to be released. */ \
"if type(ListButtonStore)=='table' then\n" \
"  local refresh=ListButtonStore.Refresh\n" \
"  ListButtonStore.Refresh=function(self)\n" \
"    refresh(self)\n" \
"    if self.status=='store_purchasedComingSoon' or self.status=='store_comingsoon' then\n" \
"      local label=Clone_Find(self.agent,'ui_listStore_status')\n" \
"      AgentSetProperty(label,'Text Dialog 2.0 Node Name','')\n" \
"      AgentSetProperty(label,'Text String',words.missing)\n" \
"    end\n" \
"  end\n" \
"end\n"
static const char menu_off[]=MENU_START
"IsPlatformTTG=function() return true end\n";
static const char menu_on[]=MENU_START
/* The choice lists of every save, as the game's own start screen sent them. */
"local function ask(what,word)\n"
"  ShowPasswordBox(what,word or '')\n"
"  return GetPasswordBoxResults() or ''\n"
"end\n"
"local function info()\n"
"  local t={}\n"
"  for name,value in string.gmatch(ask('mcsm info'),'([^\\n]*)\\n([^\\n]*)\\n') do t[name]=value end\n"
"  return t\n"
"end\n"
"local function send_choices(all)\n"
"  local n=0\n"
"  for _,file in ipairs(ResourceLocationGetNames('<User>','_saveslot*.estore') or {}) do\n"
"    if all or ask('mcsm due',file)=='yes' then\n"
"      UploadCachedObjectToServer('logical:<Temp>/'..file,(string.gsub(string.gsub(file,'_saveslot','saveslot_choices_'),'.estore','')),true)\n"
"      ShowPasswordBox('mcsm sent',file)\n"
"      n=n+1\n"
"      Yield()\n"
"    end\n"
"  end\n"
"  if n>0 then UploadPendingObjectsToServer() end\n"
"  return n\n"
"end\n"
"local function keep()\n"
"  local text,now='',NetworkAPIGetCredential('ttgaccount')\n"
"  for name,value in pairs(type(now)=='table' and now or {}) do\n"
"    if type(value)=='string' then text=text..name..'\\n'..value..'\\n' end\n"
"  end\n"
"  ShowPasswordBox('mcsm keep',text)\n"
"end\n"
/* The game keeps this in user.prop, which has no file here, so setting it does
 * nothing. Only the menus may see it: in an episode it starts cloud saves. */
"local signed_in=false\n"
"local get=PropertyGet\n"
"PropertyGet=function(set,name,...)\n"
"  if name=='TT User' then return signed_in end\n"
"  return get(set,name,...)\n"
"end\n"
"local title='The Interactive Archive'\n"
/* ☠ UI_Confirm runs the second command when the first is nil: OK signed out. */
"local nothing=''\n"
"local function say(text) UI_Notify(title,text,'Menu_Hide(); Menu_Main()') end\n"
"local function cloud(word)\n"
"  ShowPasswordBox('mcsm cloud',word or '')\n"
"  return GetPasswordBoxResults()\n"
"end\n"
"__mcsm_cloud=cloud\n"
"local function answer()\n"
"  ShowPasswordBox('mcsm answer')\n"
"  return GetPasswordBoxResults() or ''\n"
"end\n"
"local function refused(problem)\n"
"  return problem=='Unauthorized' or problem=='UnknownUser' or answer()=='refused'\n"
"end\n"
/* The archive can answer while a page is still opening, or in another one. A
 * popup put on top of that would never go away. */
"local function in_main_menu(show)\n"
"  ThreadStart(function()\n"
"    local function busy()\n"
"      local page=Menu_GetCurrentMenu()\n"
"      return Menu_StackMemberLocked() or not page or AgentGetName(page.agent)~='ui_menuMain'\n"
"    end\n"
"    repeat\n"
"      while busy() do Yield() end\n"
"      Sleep(0.5)\n"
"    until not busy()\n"
"    show()\n"
"  end)\n"
"end\n"
"local function sorry() in_main_menu(function() UI_Notify(title,words.failed) end) end\n"
"local picked\n"
"__mcsm_cloud_pick=function(mine)\n"
"  picked=mine and 'keep' or 'theirs'\n"
"  if not NetworkAPICloudSyncResolveLocationConflict('cloud_save_slot_location',mine,'__mcsm_cloud_done') then sorry() end\n"
"end\n"
"__mcsm_cloud_done=function(pending,problem,failed,conflict,forced,locked)\n"
"  if cloud()=='off' then return end\n"
"  if (problem or '')~='' or failed or locked then sorry() return end\n"
"  if conflict then\n"
"    in_main_menu(function()\n"
"      UI_Confirm(title,words.both,'__mcsm_cloud_pick(true)','__mcsm_cloud_pick(false)','label_localFiles','label_serverFiles')\n"
"    end)\n"
"    return\n"
"  end\n"
"  local result=cloud('result')\n"
"  if result=='failed' then sorry()\n"
"  elseif picked=='keep' then cloud('keep')\n"
"  elseif result=='new' then\n"
"    in_main_menu(function()\n"
"      if picked then cloud(picked)\n"
"      else UI_Confirm(title,words.arrived,\"__mcsm_cloud('use')\",\"__mcsm_cloud('keep')\",words.use,words.keep) end\n"
"    end)\n"
"  end\n"
"end\n"
"local function compare()\n"
"  local state=cloud('start')\n"
"  if state=='failed' or state=='ready' and\n"
"     not NetworkAPICloudSyncUserData('cloud_save_slot_location',{'*saveslot1*.*'},'__mcsm_cloud_done',true,true) then\n"
"    sorry()\n"
"    return 'failed'\n"
"  end\n"
"  return state\n"
"end\n"
"__mcsm_cloud_page=function()\n"
"  if cloud()=='off' then\n"
"    UI_Confirm(title,words.cloud_ask,'__mcsm_cloud_on()',nil,words.turn_on,'label_cancel')\n"
"  else\n"
"    UI_Confirm(title,words.cloud_on,nothing,\"__mcsm_cloud('off')\",'label_ok',words.turn_off)\n"
"  end\n"
"end\n"
"__mcsm_cloud_on=function()\n"
"  cloud('on')\n"
"  if compare()~='failed' then UI_Notify(title,words.cloud_on) end\n"
"end\n"
"__mcsm_more=function()\n"
"  UI_Confirm(title,words.pick,'__mcsm_cloud_page()','__mcsm_sign_out()',words.cloud,words.leave)\n"
"end\n"
"local saved={}\n"
"ShowPasswordBox('mcsm kept')\n"
"for name,value in string.gmatch(GetPasswordBoxResults() or '','([^\\n]*)\\n([^\\n]*)\\n') do saved[name]=value end\n"
"__mcsm_sign_out=function()\n"
"  UserManager_TTAuthentication_Reset()\n"
"  signed_in=false\n"
"  saved={}\n"
"  keep()\n"
"  cloud('off')\n"
"  say(words.left)\n"
"end\n"
"if saved.status=='success' then\n"
"  NetworkAPIAddCredential('ttgaccount',saved)\n"
"  signed_in=true\n"
"  ThreadStart(function()\n"
"    UserManager_TTAuthentication_UploadCredentials()\n"
/* The engine reports the stored sign-in as good even if the archive refused it. */
"    local ok,_,_,problem=UserManager_TTAuthentication_CheckAuthData()\n"
"    if refused(problem) then\n"
"      UserManager_TTAuthentication_Reset()\n"
"      signed_in=false\n"
"      keep()\n"
"    elseif ok and answer()~='' then keep() if info().send~='off' then send_choices() end compare()\n"
"    end\n"
"  end)\n"
"end\n"
/* Telltale's own page is a web-style card that links to a site long gone. */
"__mcsm_sign_in=function()\n"
"  ThreadStart(function()\n"
"    ShowPasswordBox('')\n"
"    while not IsPasswordBoxFinished() do Yield() end\n"
"    local address,code=GetPasswordBoxResults()\n"
"    if not address or not code then return end\n"
"    local wait=Popup(title,words.wait)\n"
"    wait.Populate=function() end\n"
"    wait.OnB=function() end\n"
"    Menu_Push(wait)\n"
"    local ok,problem=UserManager_TTAuthentication_LogIn(address,code)\n"
"    Menu_Pop()\n"
"    if ok then\n"
"      signed_in=true\n"
"      saved.username=address\n"
"      keep()\n"
"      say(words.done)\n"
"      send_choices(true)\n"
"    elseif refused(problem) or answer()=='answered' then\n"
"      say(words.wrong)\n"
"    else\n"
"      say(words.none)\n"
"    end\n"
"  end)\n"
"end\n"
"Menu_AccountLinkSignIn=__mcsm_sign_in\n"
"Menu_AccountLinkJoin=__mcsm_sign_in\n"
"local extra={\n"
"english={\n"
" page='Online Account',\n"
" account='Account',\n"
" account_tip='Signed in as %s on services.theinteractivearchive.com with a console code, never your password.',\n"
" sign_in='Sign in',\n"
" sign_in_tip='Use the address and console code from your account page on theinteractivearchive.com.',\n"
" cloud_row='Cloud saves: %s',\n"
" cloud_tip='Keeps Save 1 on the archive. Copy here: ux0:data/mcsm/cloud. Replaced saves go to ux0:data/mcsm/replaced-saves (%s now).',\n"
" send_row='Auto send: %s',\n"
" send_tip='Sends the choices of changed saves when the menu opens, for the player percentages. Never the saves.',\n"
" send_now='Send choices now',\n"
" send_now_tip='Sends the choices of every save again.',\n"
" sent='Sent the choices of %s saves.',\n"
" sending='Sending...',\n"
" unsent='The choices could not be sent. Check the Wi-Fi connection and try again.',\n"
" out_tip='This Vita forgets the sign-in. Saves stay here.',\n"
" updates_row='Online updates: %s',\n"
" updates_tip='Newest player percentages and menu news at each start with Wi-Fi. Last: %s. Off: the stored list is used.',\n"
" never='never',\n"
" saves='Save files',\n"
" saves_tip='Each save in ux0:data/mcsm/Temp: when it was made and if its choices were sent.',\n"
" slot='Save %s: %s',\n"
" slot_tip='Saved %s, %s files, %s KB. Choices sent: %s. Cloud: %s.',\n"
" none_saved='No saves yet',\n"
" yes='yes', no='not since the last change',\n"
" cloud_slot='kept on the archive',\n"
" cloud_other='only Save 1 is kept',\n"
" cloud_none='off',\n"
"},\n"
"french={\n"
" page='Compte en ligne',\n"
" account='Compte',\n"
" account_tip='Connecté en tant que %s sur services.theinteractivearchive.com avec un code console, jamais votre mot de passe.',\n"
" sign_in='Connexion',\n"
" sign_in_tip='Utilisez l\\'adresse et le code console de votre page de compte sur theinteractivearchive.com.',\n"
" cloud_row='Sauvegarde cloud : %s',\n"
" cloud_tip='Garde la sauvegarde 1 sur l\\'archive. Copie ici : ux0:data/mcsm/cloud. Sauvegardes remplacées : ux0:data/mcsm/replaced-saves (%s pour l\\'instant).',\n"
" send_row='Envoi auto : %s',\n"
" send_tip='Envoie les choix des sauvegardes modifiées à l\\'ouverture du menu, pour les pourcentages. Jamais les sauvegardes.',\n"
" send_now='Envoyer les choix',\n"
" send_now_tip='Renvoie les choix de toutes les sauvegardes.',\n"
" sent='Choix de %s sauvegardes envoyés.',\n"
" sending='Envoi...',\n"
" unsent='Les choix n\\'ont pas pu être envoyés. Vérifiez la connexion Wi-Fi et réessayez.',\n"
" out_tip='Cette Vita oublie la connexion. Les sauvegardes restent ici.',\n"
" updates_row='Mises à jour : %s',\n"
" updates_tip='Pourcentages et actualités du menu à chaque lancement avec Wi-Fi. Dernière : %s. Désactivé : la liste enregistrée est utilisée.',\n"
" never='jamais',\n"
" saves='Sauvegardes',\n"
" saves_tip='Chaque sauvegarde dans ux0:data/mcsm/Temp : sa date et si ses choix ont été envoyés.',\n"
" slot='Sauvegarde %s : %s',\n"
" slot_tip='Sauvegardée le %s, %s fichiers, %s Ko. Choix envoyés : %s. Cloud : %s.',\n"
" none_saved='Aucune sauvegarde',\n"
" yes='oui',\n"
" no='pas depuis le dernier changement',\n"
" cloud_slot='gardée sur l\\'archive',\n"
" cloud_other='seule la sauvegarde 1 est gardée',\n"
" cloud_none='désactivé',\n"
"},\n"
"german={\n"
" page='Online-Konto',\n"
" account='Konto',\n"
" account_tip='Angemeldet als %s auf services.theinteractivearchive.com mit einem Konsolencode, nie mit deinem Passwort.',\n"
" sign_in='Anmelden',\n"
" sign_in_tip='Nimm die Adresse und den Konsolencode von deiner Kontoseite auf theinteractivearchive.com.',\n"
" cloud_row='Cloud-Speicher: %s',\n"
" cloud_tip='Behält Spielstand 1 im Archiv. Kopie hier: ux0:data/mcsm/cloud. Ersetzte Spielstände: ux0:data/mcsm/replaced-saves (jetzt %s).',\n"
" send_row='Auto-Senden: %s',\n"
" send_tip='Sendet beim Öffnen des Menüs die Entscheidungen geänderter Spielstände für die Prozentwerte. Nie die Spielstände.',\n"
" send_now='Jetzt senden',\n"
" send_now_tip='Sendet die Entscheidungen aller Spielstände noch einmal.',\n"
" sent='Entscheidungen von %s Spielständen gesendet.',\n"
" sending='Senden...',\n"
" unsent='Die Entscheidungen konnten nicht gesendet werden. Prüfe die WLAN-Verbindung und versuche es erneut.',\n"
" out_tip='Diese Vita vergisst die Anmeldung. Die Spielstände bleiben hier.',\n"
" updates_row='Online-Updates: %s',\n"
" updates_tip='Neueste Prozentwerte und Menü-News bei jedem Start mit WLAN. Zuletzt: %s. Aus: die gespeicherte Liste wird genutzt.',\n"
" never='nie',\n"
" saves='Spielstände',\n"
" saves_tip='Jeder Spielstand in ux0:data/mcsm/Temp: wann er entstand und ob seine Entscheidungen gesendet wurden.',\n"
" slot='Spielstand %s: %s',\n"
" slot_tip='Gespeichert %s, %s Dateien, %s KB. Entscheidungen gesendet: %s. Cloud: %s.',\n"
" none_saved='Noch keine Spielstände',\n"
" yes='ja',\n"
" no='nicht seit der letzten Änderung',\n"
" cloud_slot='im Archiv',\n"
" cloud_other='nur Spielstand 1 wird behalten',\n"
" cloud_none='aus',\n"
"},\n"
"spanish={\n"
" page='Cuenta en línea',\n"
" account='Cuenta',\n"
" account_tip='Sesión iniciada como %s en services.theinteractivearchive.com con un código de consola, nunca tu contraseña.',\n"
" sign_in='Iniciar sesión',\n"
" sign_in_tip='Usa la dirección y el código de consola de tu página de cuenta en theinteractivearchive.com.',\n"
" cloud_row='Guardado en nube: %s',\n"
" cloud_tip='Guarda la partida 1 en el archivo. Copia aquí: ux0:data/mcsm/cloud. Partidas reemplazadas: ux0:data/mcsm/replaced-saves (%s ahora).',\n"
" send_row='Envío auto: %s',\n"
" send_tip='Envía las decisiones de las partidas cambiadas al abrir el menú, para los porcentajes. Nunca las partidas.',\n"
" send_now='Enviar ahora',\n"
" send_now_tip='Envía de nuevo las decisiones de todas las partidas.',\n"
" sent='Enviadas las decisiones de %s partidas.',\n"
" sending='Enviando...',\n"
" unsent='No se pudieron enviar las decisiones. Comprueba la conexión Wi-Fi e inténtalo de nuevo.',\n"
" out_tip='Esta Vita olvida la sesión. Las partidas se quedan aquí.',\n"
" updates_row='Actualizaciones: %s',\n"
" updates_tip='Porcentajes y noticias del menú más recientes en cada inicio con Wi-Fi. Última: %s. Desactivado: se usa la lista guardada.',\n"
" never='nunca',\n"
" saves='Partidas guardadas',\n"
" saves_tip='Cada partida en ux0:data/mcsm/Temp: cuándo se hizo y si se enviaron sus decisiones.',\n"
" slot='Partida %s: %s',\n"
" slot_tip='Guardada %s, %s archivos, %s KB. Decisiones enviadas: %s. Nube: %s.',\n"
" none_saved='Aún no hay partidas',\n"
" yes='sí',\n"
" no='no desde el último cambio',\n"
" cloud_slot='guardada en el archivo',\n"
" cloud_other='solo se guarda la partida 1',\n"
" cloud_none='desactivada',\n"
"},\n"
"portuguese={\n"
" page='Conta online',\n"
" account='Conta',\n"
" account_tip='Conectado como %s em services.theinteractivearchive.com com um código de console, nunca a sua senha.',\n"
" sign_in='Entrar',\n"
" sign_in_tip='Use o endereço e o código de console da sua página de conta em theinteractivearchive.com.',\n"
" cloud_row='Salvar na nuvem: %s',\n"
" cloud_tip='Mantém o jogo salvo 1 no arquivo. Cópia aqui: ux0:data/mcsm/cloud. Jogos substituídos: ux0:data/mcsm/replaced-saves (%s agora).',\n"
" send_row='Envio auto: %s',\n"
" send_tip='Envia as escolhas dos jogos salvos alterados quando o menu abre, para as porcentagens. Nunca os jogos salvos.',\n"
" send_now='Enviar agora',\n"
" send_now_tip='Envia de novo as escolhas de todos os jogos salvos.',\n"
" sent='Escolhas de %s jogos salvos enviadas.',\n"
" sending='Enviando...',\n"
" unsent='Não foi possível enviar as escolhas. Verifique a conexão Wi-Fi e tente de novo.',\n"
" out_tip='Este Vita esquece a conta. Os jogos salvos ficam aqui.',\n"
" updates_row='Atualizações: %s',\n"
" updates_tip='Porcentagens e novidades do menu mais recentes a cada início com Wi-Fi. Última: %s. Desativado: a lista guardada é usada.',\n"
" never='nunca',\n"
" saves='Jogos salvos',\n"
" saves_tip='Cada jogo salvo em ux0:data/mcsm/Temp: quando foi feito e se as escolhas foram enviadas.',\n"
" slot='Jogo salvo %s: %s',\n"
" slot_tip='Salvo %s, %s arquivos, %s KB. Escolhas enviadas: %s. Nuvem: %s.',\n"
" none_saved='Nenhum jogo salvo',\n"
" yes='sim',\n"
" no='não desde a última mudança',\n"
" cloud_slot='mantido no arquivo',\n"
" cloud_other='só o jogo salvo 1 é mantido',\n"
" cloud_none='desativado',\n"
"},\n"
"russian={\n"
" page='Онлайн-аккаунт',\n"
" account='Аккаунт',\n"
" account_tip='Вход выполнен как %s на services.theinteractivearchive.com с кодом консоли, а не паролем.',\n"
" sign_in='Войти',\n"
" sign_in_tip='Используйте адрес и код консоли со страницы аккаунта на theinteractivearchive.com.',\n"
" cloud_row='Облако: %s',\n"
" cloud_tip='Сохранение 1 хранится в архиве. Копия здесь: ux0:data/mcsm/cloud. Замененные сохранения: ux0:data/mcsm/replaced-saves (сейчас %s).',\n"
" send_row='Автоотправка: %s',\n"
" send_tip='При открытии меню отправляет решения из измененных сохранений для процентов. Сами сохранения не отправляются.',\n"
" send_now='Отправить сейчас',\n"
" send_now_tip='Снова отправляет решения из всех сохранений.',\n"
" sent='Отправлены решения из сохранений: %s.',\n"
" sending='Отправка...',\n"
" unsent='Не удалось отправить решения. Проверьте подключение Wi-Fi и повторите попытку.',\n"
" out_tip='Эта Vita забудет вход. Сохранения останутся здесь.',\n"
" updates_row='Обновления: %s',\n"
" updates_tip='Свежие проценты и новости меню при каждом запуске с Wi-Fi. Последнее: %s. Выкл.: используется сохраненный список.',\n"
" never='никогда',\n"
" saves='Файлы сохранений',\n"
" saves_tip='Каждое сохранение в ux0:data/mcsm/Temp: когда оно сделано и отправлены ли его решения.',\n"
" slot='Сохранение %s: %s',\n"
" slot_tip='Сохранено %s, файлов: %s, %s КБ. Решения отправлены: %s. Облако: %s.',\n"
" none_saved='Сохранений пока нет',\n"
" yes='да',\n"
" no='нет, после изменения',\n"
" cloud_slot='хранится в архиве',\n"
" cloud_other='хранится только сохранение 1',\n"
" cloud_none='выкл.',\n"
"},\n"
"chinese={\n"
" page='在线账户',\n"
" account='账户',\n"
" account_tip='已用主机代码以 %s 登录 services.theinteractivearchive.com，从不使用密码。',\n"
" sign_in='登录',\n"
" sign_in_tip='请使用 theinteractivearchive.com 账户页面上的登录名和主机代码。',\n"
" cloud_row='云存档: %s',\n"
" cloud_tip='存档 1 保存在服务器上。本地副本: ux0:data/mcsm/cloud。被替换的存档: ux0:data/mcsm/replaced-saves (现有 %s 个)。',\n"
" send_row='自动发送: %s',\n"
" send_tip='打开菜单时发送已改动存档的选择，用于玩家百分比。从不发送存档本身。',\n"
" send_now='立即发送选择',\n"
" send_now_tip='重新发送所有存档的选择。',\n"
" sent='已发送 %s 个存档的选择。',\n"
" sending='正在发送...',\n"
" unsent='选择未能发送。请检查 Wi-Fi 连接后重试。',\n"
" out_tip='此 Vita 会忘记登录。存档仍保留在这里。',\n"
" updates_row='在线更新: %s',\n"
" updates_tip='每次联网启动时获取最新玩家百分比和菜单新闻。上次: %s。关闭时使用已保存的列表。',\n"
" never='从未',\n"
" saves='存档文件',\n"
" saves_tip='ux0:data/mcsm/Temp 中的每个存档: 保存时间以及选择是否已发送。',\n"
" slot='存档 %s: %s',\n"
" slot_tip='保存于 %s，%s 个文件，%s KB。选择已发送: %s。云存档: %s。',\n"
" none_saved='还没有存档',\n"
" yes='是',\n"
" no='上次改动后未发送',\n"
" cloud_slot='保存在服务器上',\n"
" cloud_other='只保留存档 1',\n"
" cloud_none='关闭',\n"
"},\n"
"}\n"
"local mine=extra[string.find(spoken,'chinese') and 'chinese' or spoken] or extra.english\n"
"if mine~=extra.english then setmetatable(mine,{__index=extra.english}) end\n"
"setmetatable(words,{__index=mine})\n"
"local function on_off(on) return Menu_Text(on and 'label_on' or 'label_off') end\n"
"local function page_end(menu)\n"
"  Legend_Add('faceButtonRight','legend_previousMenu','Menu_Pop()')\n"
"  local legendButton=Menu_Add(LegendButtonBack,'legendButton_back','Menu_Pop()','legendButton_back')\n"
"  function legendButton:Place()\n"
"    Menu_AlignHorizontal(self,IsPlatformSmallScreen() and -3.85 or -4.2)\n"
"  end\n"
"  local tooltipDisplay=Menu_Add(TooltipDisplay,'tooltipDisplay',8,menu.align)\n"
"  tooltipDisplay.alignmentH=menu.align\n"
"  tooltipDisplay.alignmentV='bottom'\n"
"end\n"
"local function new_page(name)\n"
"  local menu=Menu_Create(ListMenu,name)\n"
"  menu.align='left'\n"
"  menu.background={}\n"
"  return menu\n"
"end\n"
"local function relabel(page,name,text)\n"
"  AgentSetProperty(page..'_'..name..'_label','Text String',text)\n"
"end\n"
"local function slots()\n"
"  local list={}\n"
"  for k,value in pairs(info()) do\n"
"    local n=string.match(k,'^slot(%d)$')\n"
"    if n then\n"
"      local date,files,kb,state=string.match(value,'^([^|]*)|([^|]*)|([^|]*)|([^|]*)$')\n"
"      table.insert(list,{n=n,date=date or '',files=files or '0',kb=kb or '0',sent=state=='sent'})\n"
"    end\n"
"  end\n"
"  table.sort(list,function(a,b) return a.n<b.n end)\n"
"  return list\n"
"end\n"
"__mcsm_saves_page=function()\n"
"  local menu=new_page('ui_menuOnlineSaves')\n"
"  function menu:Populate()\n"
"    Menu_Add(Header,nil,words.saves)\n"
"    local now=info()\n"
"    local list=slots()\n"
"    for _,save in ipairs(list) do\n"
"      local cloud=now.cloud~='on' and words.cloud_none or save.n=='1' and words.cloud_slot or words.cloud_other\n"
"      Menu_Add(ListButton,'slot'..save.n,string.format(words.slot,save.n,(string.gsub(save.date,' %d%d%d%d',''))),'',\n"
"        string.format(words.slot_tip,save.date,save.files,save.kb,save.sent and words.yes or words.no,cloud))\n"
"    end\n"
"    if #list==0 then Menu_Add(ListButton,'empty',words.none_saved,'',words.saves_tip) end\n"
"    page_end(self)\n"
"  end\n"
"  Menu_Push(menu)\n"
"end\n"
"local function labels()\n"
"  local now=info()\n"
"  return {\n"
"    cloud=string.format(words.cloud_row,on_off(now.cloud=='on')),\n"
"    send=string.format(words.send_row,on_off(now.send~='off')),\n"
"    updates=string.format(words.updates_row,on_off(now.updates~='off')),\n"
"  },now\n"
"end\n"
"local function refresh()\n"
"  local r=labels()\n"
"  relabel('ui_menuOnline','cloud',r.cloud)\n"
"  relabel('ui_menuOnline','updates',r.updates)\n"
"  relabel('ui_menuOnlineAccount','send',r.send)\n"
"end\n"
"__mcsm_toggle=function(what)\n"
"  ShowPasswordBox('mcsm set',what..' '..((info()[what]=='off') and 'on' or 'off'))\n"
"  refresh()\n"
"end\n"
"__mcsm_send_now=function()\n"
"  ThreadStart(function()\n"
"    local wait=Popup(title,words.sending)\n"
"    wait.Populate=function() end\n"
"    wait.OnB=function() end\n"
"    Menu_Push(wait)\n"
"    local n,state=send_choices(true),'sent'\n"
/* Up to about a minute: one request with its one retry. */
"    for _=1,n>0 and 280 or 0 do\n"
"      state=ask('mcsm left')\n"
"      if state~='waiting' then break end\n"
"      Sleep(0.25)\n"
"    end\n"
"    Menu_Pop()\n"
"    if state=='sent' then UI_Notify(title,string.format(words.sent,tostring(n)))\n"
"    else UI_Notify(title,words.unsent) end\n"
"  end)\n"
"end\n"
"__mcsm_account_page=function()\n"
"  local menu=new_page('ui_menuOnlineAccount')\n"
"  function menu:Populate()\n"
"    local r=labels()\n"
"    local who=string.format(words.account_tip,saved.username or '')\n"
"    Menu_Add(Header,nil,words.account)\n"
"    Menu_Add(ListButton,'send',r.send,\"__mcsm_toggle('send')\",words.send_tip)\n"
"    Menu_Add(ListButton,'sendNow',words.send_now,'__mcsm_send_now()',who)\n"
"    Menu_Add(ListButton,'signOut',words.leave,'__mcsm_sign_out()',words.out_tip)\n"
"    page_end(self)\n"
"  end\n"
"  Menu_Push(menu)\n"
"end\n"
"__mcsm_page=function()\n"
"  local menu=new_page('ui_menuOnline')\n"
"  function menu:Populate()\n"
"    local r,now=labels()\n"
"    Menu_Add(Header,nil,words.page)\n"
"    if signed_in then\n"
"      Menu_Add(ListButton,'account',words.account,'__mcsm_account_page()',string.format(words.account_tip,saved.username or ''))\n"
"      Menu_Add(ListButton,'cloud',r.cloud,'__mcsm_cloud_page()',string.format(words.cloud_tip,now.replaced or '0'))\n"
"    else\n"
"      Menu_Add(ListButton,'signIn',words.sign_in,'__mcsm_sign_in()',words.sign_in_tip)\n"
"    end\n"
"    Menu_Add(ListButton,'saves',words.saves,'__mcsm_saves_page()',words.saves_tip)\n"
"    Menu_Add(ListButton,'updates',r.updates,\"__mcsm_toggle('updates')\",\n"
"      string.format(words.updates_tip,(now.checked or '')~='' and now.checked or words.never))\n"
"    page_end(self)\n"
"  end\n"
"  function menu:onModalPopped()\n"
"    Menu.onModalPopped(self)\n"
"    refresh()\n"
"  end\n"
"  Menu_Push(menu)\n"
"end\n"
"Main_AccountLink=function()\n"
"  if not signed_in and not MenuUtils_PlatformIsConnectedToInternet() then\n"
"    UI_Notify('ConnectedHeader','ConnectedMessage')\n"
"  else\n"
"    __mcsm_page()\n"
"  end\n"
"end\n";
const char *mcsm_account_menu_script(void) { return mcsm_account_available()?menu_on:menu_off; }
