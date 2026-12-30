/* ☠ The game's own client does not check certificates, so a sign-in through it
 * could be read by anyone on the same Wi-Fi. This one checks the certificate
 * and the host name, and can only reach the archive's address. */
#include "utils/online_http.h"
#include "utils/online_roots.h"
#include "utils/logger.h"
#include <curl/curl.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <psp2/kernel/rng.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/sysmodule.h>
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SERVICE "https://services.theinteractivearchive.com/"
enum { NET_MEMORY=256*1024,MAX_REPLY=1024*1024,MAX_HEADERS=16*1024 };
typedef struct { char *data;size_t size,room,limit; } Buffer;
typedef struct { void *memory;int module,mine,ctl; } Net;
/* One request at a time: OpenSSL has no locks of its own here. */
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;

static int net_open(Net *n) {
    int connected=0;
    memset(n,0,sizeof(*n));
    /* Another plugin may own the network already; then leave it running. */
    n->module=sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    if(n->module<0){n->ctl=-1;return 0;}
    if(sceNetShowNetstat()==(int)SCE_NET_ERROR_ENOTINIT && (n->memory=malloc(NET_MEMORY))) {
        SceNetInitParam param={n->memory,NET_MEMORY,0};n->mine=sceNetInit(&param)>=0;
    }
    n->ctl=sceNetCtlInit();
    /* r321: right after waking from sleep the Wi-Fi is still connecting: give
     * it up to 6 seconds instead of saying "no Wi-Fi" at once. */
    for(unsigned waited=0;;waited++) {
        connected=SCE_NETCTL_STATE_DISCONNECTED;
        (void)sceNetCtlInetGetState(&connected);
        if((connected!=SCE_NETCTL_STATE_CONNECTING && connected!=SCE_NETCTL_STATE_FINALIZING) || waited>=24)break;
        sceKernelDelayThread(250000);
    }
    return connected==SCE_NETCTL_STATE_CONNECTED;
}
static void net_close(Net *n) {
    if(n->ctl>=0)sceNetCtlTerm();
    if(n->mine)sceNetTerm();
    free(n->memory);
    if(n->mine)sceSysmoduleUnloadModule(SCE_SYSMODULE_NET);
}
static size_t receive(char *data,size_t unit,size_t count,void *user) {
    Buffer *b=user;const size_t size=unit*count;
    if(size>b->limit || b->size>b->limit-size)return 0;   /* too big: stops the transfer */
    if(b->size+size+1>b->room) {
        size_t room=b->room?b->room*2:8192;
        while(room<b->size+size+1)room*=2;
        char *more=realloc(b->data,room);
        if(!more)return 0;
        b->data=more;b->room=room;
    }
    memcpy(b->data+b->size,data,size);b->size+=size;b->data[b->size]='\0';
    return size;
}
static CURLcode trust(CURL *curl,void *context,void *user) {
    (void)curl;(void)user;
    X509_STORE *store=SSL_CTX_get_cert_store(context);
    BIO *bio=BIO_new_mem_buf((void *)mcsm_online_roots,sizeof(mcsm_online_roots)-1);
    unsigned count=0;X509 *root;
    if(!store || !bio){BIO_free(bio);return CURLE_SSL_CACERT;}
    while((root=PEM_read_bio_X509(bio,NULL,NULL,NULL))) {
        count+=X509_STORE_add_cert(store,root)==1;X509_free(root);
    }
    ERR_clear_error();BIO_free(bio);
    X509_STORE_set_flags(store,X509_V_FLAG_TRUSTED_FIRST);
    SSL_CTX_set_verify(context,SSL_VERIFY_PEER,NULL);
    return count?CURLE_OK:CURLE_SSL_CACERT;
}
static int seeded(void) {
    unsigned char seed[64];
    if(sceKernelGetRandomNumber(seed,sizeof(seed))<0)return 0;
    RAND_seed(seed,sizeof(seed));memset(seed,0,sizeof(seed));
    return RAND_status()==1;
}
typedef struct { const char *data;size_t left; } Source;
static size_t supply(char *to,size_t unit,size_t count,void *user) {
    Source *s=user;size_t size=unit*count;
    if(size>s->left)size=s->left;
    memcpy(to,s->data,size);s->data+=size;s->left-=size;
    return size;
}
/* *again: nothing came back because the connection itself failed, so the
 * request may be sent once more. A certificate or server answer never is. */
static int request(int put,const char *path,const char *const *headers,const void *body,size_t size,int seconds,McsmReply *reply,int *again) {
    static int ready;
    char url[2048];Source source={body,size};
    Buffer content={.limit=MAX_REPLY},lines={.limit=MAX_HEADERS};
    struct curl_slist *list=NULL;long status=0;double secured=0;
    if(snprintf(url,sizeof(url),SERVICE "%s",path)>=(int)sizeof(url))return 0;
    if(!ready)ready=curl_global_init(CURL_GLOBAL_ALL)==CURLE_OK;
    CURL *curl=ready && seeded()?curl_easy_init():NULL;
    if(!curl){snprintf(reply->error,sizeof(reply->error),"could not start");return 0;}
    for(;headers && *headers;headers++) {
        struct curl_slist *next=curl_slist_append(list,*headers);
        if(next)list=next;
    }
    CURLcode rc=CURLE_OK;
#define SET(option,value) do { if(rc==CURLE_OK)rc=curl_easy_setopt(curl,option,value); } while(0)
    /* Every setting here must hold, or nothing is sent. */
    SET(CURLOPT_PROTOCOLS,(long)CURLPROTO_HTTPS);
    SET(CURLOPT_SSLVERSION,(long)CURL_SSLVERSION_TLSv1_2);
    SET(CURLOPT_SSL_VERIFYPEER,1L);SET(CURLOPT_SSL_VERIFYHOST,2L);
    SET(CURLOPT_CAINFO,NULL);SET(CURLOPT_CAPATH,NULL);
    SET(CURLOPT_SSL_CTX_FUNCTION,trust);
    SET(CURLOPT_URL,url);SET(CURLOPT_FOLLOWLOCATION,0L);
    SET(CURLOPT_NOSIGNAL,1L);SET(CURLOPT_USERAGENT,"MCSM-Vita"); /* the archive tells a Vita by this name */
    SET(CURLOPT_CONNECTTIMEOUT,10L);SET(CURLOPT_TIMEOUT,(long)seconds);
    SET(CURLOPT_WRITEFUNCTION,receive);SET(CURLOPT_WRITEDATA,&content);
    SET(CURLOPT_HEADERFUNCTION,receive);SET(CURLOPT_HEADERDATA,&lines);
    SET(CURLOPT_HTTPHEADER,list);
    if(put) {
        SET(CURLOPT_UPLOAD,1L);SET(CURLOPT_INFILESIZE,(long)size);
        SET(CURLOPT_READFUNCTION,supply);SET(CURLOPT_READDATA,&source);
    } else if(body){SET(CURLOPT_POSTFIELDSIZE,(long)size);SET(CURLOPT_POSTFIELDS,body);}
#undef SET
    if(rc==CURLE_OK)rc=curl_easy_perform(curl);
    (void)curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&status);
    (void)curl_easy_getinfo(curl,CURLINFO_APPCONNECT_TIME,&secured);
    *again=rc==CURLE_COULDNT_RESOLVE_HOST || rc==CURLE_COULDNT_CONNECT || rc==CURLE_SSL_CONNECT_ERROR ||
           (rc==CURLE_OPERATION_TIMEDOUT && secured<=0) || rc==CURLE_SEND_ERROR || rc==CURLE_GOT_NOTHING;
    if(status || content.size || lines.size)*again=0;   /* a slow answer is an answer */
    if(rc!=CURLE_OK)snprintf(reply->error,sizeof(reply->error),"%s",curl_easy_strerror(rc));
    else if(status<200 || status>299)snprintf(reply->error,sizeof(reply->error),"status %ld",status);
    curl_easy_cleanup(curl);curl_slist_free_all(list);
    reply->body=content.data;reply->size=content.size;reply->headers=lines.data;reply->status=(int)status;
    return rc==CURLE_OK && status>=200 && status<300;
}
static int exchange(int put,const char *path,const char *const *headers,const void *body,size_t size,int seconds,McsmReply *reply) {
    Net net;int ok=0;const int shown=(int)strcspn(path,"?");
    memset(reply,0,sizeof(*reply));
    pthread_mutex_lock(&lock);
    if(net_open(&net)) {
        int again=0;
        ok=request(put,path,headers,body,size,seconds,reply,&again);
        if(!ok && again) {
            /* One more try after a short wait: a weak signal often drops one. */
            l_warn("ONLINE: %.*s: %s, trying once more",shown,path,reply->error);
            mcsm_reply_free(reply);memset(reply,0,sizeof(*reply));
            sceKernelDelayThread(1500000);
            ok=request(put,path,headers,body,size,seconds,reply,&again);
        }
    }
    else snprintf(reply->error,sizeof(reply->error),"no Wi-Fi");
    net_close(&net);
    pthread_mutex_unlock(&lock);
    /* Never the headers or the text: they can hold the sign-in. */
    if(ok)l_info("ONLINE: %.*s answered with %u bytes",shown,path,(unsigned)reply->size);
    else l_warn("ONLINE: %.*s failed: %s",shown,path,reply->error);
    return ok;
}
int mcsm_https(const char *path,const char *const *headers,const void *body,size_t size,int seconds,McsmReply *reply) {
    return exchange(0,path,headers,body,size,seconds,reply);
}
int mcsm_https_put(const char *path,const char *const *headers,const void *body,size_t size,int seconds,McsmReply *reply) {
    return exchange(1,path,headers,body,size,seconds,reply);
}
void mcsm_reply_free(McsmReply *reply) {
    free(reply->body);free(reply->headers);reply->body=reply->headers=NULL;reply->size=0;
}
