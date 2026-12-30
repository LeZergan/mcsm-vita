/* The server answers over plain HTTP, so nothing in its reply is trusted: the
 * parser is bounded, only known keys pass, and only values the game can use. */
#include "utils/online_convert.h"
#include <stdlib.h>
#include <string.h>

enum { T_STRING,T_SET,T_LIST,T_OTHER };
enum { MAX_NODES=8192,MAX_DEPTH=10,MAX_CHILDREN=256,MAX_OUT=1024*1024,NONE=0xffff };
typedef struct { const char *key; char *text; unsigned short child,next; unsigned char type; } Node;
typedef struct { char *p,*end; Node *nodes; unsigned count; } Json;

static void blank(Json *j) { while(j->p<j->end && (*j->p==' ' || *j->p=='\t' || *j->p=='\r' || *j->p=='\n'))j->p++; }
static int hex4(Json *j,unsigned *v) {
    if(j->end-j->p<4)return 0;
    *v=0;
    for(int i=0;i<4;i++) {
        const char c=*j->p++;
        *v=*v*16+(unsigned)(c>='0' && c<='9'?c-'0':c>='a' && c<='f'?c-'a'+10:c>='A' && c<='F'?c-'A'+10:1000);
        if(*v>0xffff)return 0;
    }
    return 1;
}
/* Unescapes in place; the result is never longer than its source. */
static char *string(Json *j) {
    if(j->p>=j->end || *j->p!='"')return NULL;
    char *const start=++j->p,*out=start;
    while(j->p<j->end) {
        unsigned char c=(unsigned char)*j->p++;
        if(c=='"'){*out=0;return start;}
        if(c<32)return NULL;
        if(c!='\\'){*out++=(char)c;continue;}
        if(j->p>=j->end)return NULL;
        c=(unsigned char)*j->p++;
        if(c=='u') {
            unsigned v,low;
            if(!hex4(j,&v) || !v || (v>=0xdc00 && v<0xe000))return NULL;
            if(v>=0xd800 && v<0xdc00) {
                if(j->end-j->p<6 || *j->p++!='\\' || *j->p++!='u' || !hex4(j,&low) || low<0xdc00 || low>0xdfff)return NULL;
                v=0x10000+((v-0xd800)<<10)+(low-0xdc00);
            }
            if(v<0x80)*out++=(char)v;
            else {
                if(v<0x800)*out++=(char)(0xc0|v>>6);
                else {
                    if(v<0x10000)*out++=(char)(0xe0|v>>12);
                    else {*out++=(char)(0xf0|v>>18);*out++=(char)(0x80|((v>>12)&63));}
                    *out++=(char)(0x80|((v>>6)&63));
                }
                *out++=(char)(0x80|(v&63));
            }
        } else if(c=='n')*out++='\n';
        else if(c=='r')*out++='\r';
        else if(c=='t' || c=='b' || c=='f')*out++=' ';
        else if(c=='"' || c=='\\' || c=='/')*out++=(char)c;
        else return NULL;
    }
    return NULL;
}
static unsigned value(Json *j,unsigned depth) {
    blank(j);
    if(j->p>=j->end || j->count>=MAX_NODES || depth>MAX_DEPTH)return NONE;
    const unsigned id=j->count++;Node *n=&j->nodes[id];
    *n=(Node){NULL,NULL,NONE,NONE,T_OTHER};
    const char c=*j->p;
    if(c=='"'){n->type=T_STRING;return (n->text=string(j))?id:NONE;}
    if(c=='{' || c=='[') {
        const char close=c=='{'?'}':']';
        unsigned last=NONE;
        n->type=c=='{'?T_SET:T_LIST;
        j->p++;blank(j);
        if(j->p<j->end && *j->p==close){j->p++;return id;}
        for(unsigned children=0;children<MAX_CHILDREN;children++) {
            const char *key=NULL;
            if(c=='{') {
                blank(j);
                if(!(key=string(j)))return NONE;
                blank(j);
                if(j->p>=j->end || *j->p++!=':')return NONE;
            }
            const unsigned child=value(j,depth+1);
            if(child==NONE)return NONE;
            j->nodes[child].key=key;
            if(last==NONE)n->child=(unsigned short)child;else j->nodes[last].next=(unsigned short)child;
            last=child;
            blank(j);
            if(j->p>=j->end)return NONE;
            const char next=*j->p++;
            if(next==close)return id;
            if(next!=',')return NONE;
        }
        return NONE;
    }
    /* Numbers, true, false and null: skipped, the documents keep text in strings. */
    const char *start=j->p;
    while(j->p<j->end && *j->p && strchr("+-.0123456789abcdefghijklmnopqrstuvwxyzE",*j->p))j->p++;
    return j->p>start?id:NONE;
}

static int same(const char *a,const char *b) {
    for(;*a && *b;a++,b++) {
        const char x=*a>='A' && *a<='Z'?(char)(*a+32):*a,y=*b>='A' && *b<='Z'?(char)(*b+32):*b;
        if(x!=y)return 0;
    }
    return *a==*b;
}
static Node *find(Json *j,const Node *set,const char *key) {
    if(!set || set->type!=T_SET)return NULL;
    for(unsigned i=set->child;i!=NONE;i=j->nodes[i].next)if(same(j->nodes[i].key,key))return &j->nodes[i];
    return NULL;
}
static char *text_of(Json *j,const Node *set,const char *key) {
    const Node *n=find(j,set,key);return n && n->type==T_STRING?n->text:NULL;
}
static int only(const char *s,const char *extra,size_t limit) {
    const char *p=s;
    for(;*p;p++)if(!((*p>='0' && *p<='9') || (*p>='a' && *p<='z') || (*p>='A' && *p<='Z') || strchr(extra,*p)))return 0;
    return (size_t)(p-s)<=limit;
}
/* Drops every key that is not in `keys`. */
static void keep(Json *j,Node *set,const char *const *keys) {
    unsigned short *link=&set->child;
    while(*link!=NONE) {
        Node *n=&j->nodes[*link];unsigned i=0;
        while(keys[i] && !same(n->key,keys[i]))i++;
        if(keys[i])link=&n->next;else *link=n->next;
    }
}
/* One text in the game's languages. `fill` puts English where the server has
 * none: the menu stops on a missing text, the choices screen does this itself. */
static int texts(Json *j,Node *set,int fill) {
    static const char *const langs[]={"english","french","german","spanish","portuguese","russian","chinese","simple chinese","traditional_chinese",NULL};
    if(!set)return 0;
    char *english=text_of(j,set,"english");
    if(!english || !*english)return 0;
    keep(j,set,langs);
    for(unsigned i=0;langs[i];i++) {
        const Node *n=find(j,set,langs[i]);
        if(n) {
            if(n->type!=T_STRING || strlen(n->text)>600)return 0;
            continue;
        }
        if(!fill)continue;
        if(j->count>=MAX_NODES)return 0;
        char *chinese=!strcmp(langs[i],"simple chinese")?text_of(j,set,"chinese"):NULL;
        j->nodes[j->count]=(Node){langs[i],chinese?chinese:english,NONE,set->child,T_STRING};
        set->child=(unsigned short)j->count++;
    }
    return 1;
}
/* The news box holds four short lines. Longer texts lose their last sentences
 * rather than stop in the middle of one; a single long sentence stays whole. */
static void fit(char *s) {
    enum { ROOM=104 };
    char *end=NULL;unsigned width=0;
    for(char *p=s;*p;) {
        const unsigned char c=(unsigned char)*p;
        const size_t n=c<0x80?1:c<0xe0?2:c<0xf0?3:4;
        if(strnlen(p,n)<n)return;
        width+=c<0xe0?1:2;                  /* Chinese letters are twice as wide */
        if(width>ROOM){if(end)*end=0;return;}
        const int wide=n==3 && (!memcmp(p,"\xe3\x80\x82",3) || !memcmp(p,"\xef\xbc\x81",3) || !memcmp(p,"\xef\xbc\x9f",3));
        p+=n;
        if(wide || ((c=='.' || c=='!' || c=='?') && (!*p || *p==' ')))end=p;
    }
}
/* Words the game's Chinese font has no letters for, with ones it does have. */
static void drawable(char *s) {
    static const char *const words[][2]={{"论坛","网页"},{"社区","玩家"},{"畅玩","游玩"}};
    for(unsigned i=0;i<3;i++)
        for(char *at=s;(at=strstr(at,words[i][0]));at+=6)memcpy(at,words[i][1],6);
}
static int feed(Json *j,Node *root) {
    static const char *const top[]={"status","items",NULL};
    static const char *const keys[]={"max_views","icon","link","id","header","text",NULL};
    Node *items=find(j,root,"items");
    if(!items || items->type!=T_LIST)return 0;
    keep(j,root,top);
    unsigned short *link=&items->child;
    while(*link!=NONE) {
        Node *n=&j->nodes[*link];
        const char *type=text_of(j,n,"type"),*url=text_of(j,n,"link"),*id=text_of(j,n,"id");
        Node *icon=find(j,n,"icon"),*views=find(j,n,"max_views"),*header=find(j,n,"header");
        /* Shop and account offers lead nowhere on a Vita. ☠ The menu pastes the
         * link into a script command, so it must not contain a quote. */
        int good=url && id && only(url,":/._-?=&%+",200) && only(id,"_-",64) &&
            (!type || (!same(type,"popup") && !same(type,"one_popup") && !same(type,"account_link") && !same(type,"episodes_menu"))) &&
            (!icon || (icon->type==T_STRING && only(icon->text,"_.-",64))) &&
            (!views || (views->type==T_STRING && only(views->text,"",6))) &&
            texts(j,header,1) && texts(j,find(j,n,"text"),1);
        if(good) {
            /* A leading ~ would turn the entry into a shop dialog. */
            for(unsigned i=header->child;i!=NONE;i=j->nodes[i].next) {
                while(*j->nodes[i].text=='~')j->nodes[i].text++;
                drawable(j->nodes[i].text);
            }
            for(unsigned i=find(j,n,"text")->child;i!=NONE;i=j->nodes[i].next){drawable(j->nodes[i].text);fit(j->nodes[i].text);}
            keep(j,n,keys);link=&n->next;
        } else *link=n->next;
    }
    return items->child!=NONE;
}
static int choices(Json *j,Node *root) {
    static const char *const top[]={"status","choices",NULL};
    static const char *const keys[]={"game","episode","seq","template","image","updatedate","description","options",NULL};
    static const char *const option_keys[]={"expression","image","description","percent",NULL};
    Node *list=find(j,root,"choices");unsigned count=0;
    if(!list || list->type!=T_LIST)return 0;
    keep(j,root,top);
    for(unsigned i=list->child;i!=NONE;i=j->nodes[i].next,count++) {
        Node *n=&j->nodes[i],*options=find(j,n,"options");
        const char *episode=text_of(j,n,"episode"),*seq=text_of(j,n,"seq");
        if(!episode || !seq || strlen(episode)!=3 || !*seq || !only(episode,"",3) || !only(seq,"",6) ||
           !texts(j,find(j,n,"description"),0) || !options || options->type!=T_LIST || options->child==NONE)return 0;
        keep(j,n,keys);
        for(unsigned o=options->child;o!=NONE;o=j->nodes[o].next) {
            Node *option=&j->nodes[o];
            const char *expression=text_of(j,option,"expression"),*image=text_of(j,option,"image"),*percent=text_of(j,option,"percent");
            if(!expression || !image || !percent || !*expression || !only(expression," -|&~()",2000) ||
               !only(image,"_.-",64) || !*percent || !only(percent,".",6) || !texts(j,find(j,option,"description"),0))return 0;
            keep(j,option,option_keys);
        }
    }
    return count>=41;       /* every choice of the eight episodes */
}

/* Property names are hashed without case: CRC-64, polynomial 42F0E1EBA9EA3693. */
static uint64_t hash(const char *s) {
    uint64_t h=0;
    for(;*s;s++) {
        unsigned char c=(unsigned char)*s;if(c>='A' && c<='Z')c+=32;
        h^=(uint64_t)c<<56;
        for(int i=0;i<8;i++)h=h>>63?(h<<1)^0x42f0e1eba9ea3693ull:h<<1;
    }
    return h;
}
typedef struct { uint8_t *data; size_t used; int full; } Out;
static void raw(Out *o,const void *p,size_t n) {
    if(o->full || n>MAX_OUT-o->used){o->full=1;return;}
    memcpy(o->data+o->used,p,n);o->used+=n;
}
static void put32(Out *o,uint32_t v) { raw(o,&v,4); }
static void put64(Out *o,uint64_t v) { raw(o,&v,8); }
typedef struct { uint64_t key; unsigned node; } Entry;
static int entry_cmp(const void *a,const void *b) {
    const Entry *x=a,*y=b;return x->key<y->key?-1:x->key>y->key;
}
static int usable(const Node *n) { return n->type==T_STRING || ((n->type==T_SET || n->type==T_LIST) && n->child!=NONE); }
/* A set holds its sub-sets first, then its strings, each sorted by name hash. */
static int put_set(Json *j,const Node *set,unsigned depth,Out *o) {
    Entry *list=malloc(MAX_CHILDREN*sizeof(*list));if(!list)return 0;
    put32(o,2);put32(o,depth?0x800000:0);
    const size_t start=o->used;
    put32(o,0);put32(o,0);put32(o,0);
    uint32_t groups=0;int ok=1;
    for(int strings=0;strings<2 && ok;strings++) {
        unsigned count=0,index=0;
        for(unsigned i=set->child;i!=NONE;i=j->nodes[i].next,index++) {
            const Node *n=&j->nodes[i];
            if(!usable(n) || (n->type==T_STRING)!=strings)continue;
            char number[8];const char *key=n->key;
            if(!key) {
                unsigned v=index,at=sizeof(number)-1;number[at]=0;
                do number[--at]=(char)('0'+v%10);while(v/=10);
                key=number+at;
            }
            if(count>=MAX_CHILDREN){ok=0;break;}
            list[count++]=(Entry){hash(key),i};
        }
        if(!count)continue;
        qsort(list,count,sizeof(*list),entry_cmp);
        for(unsigned i=1;i<count;i++)if(list[i].key==list[i-1].key)ok=0;
        groups++;
        put64(o,hash(strings?"String":"PropertySet"));put32(o,count);
        for(unsigned i=0;i<count && ok;i++) {
            const Node *n=&j->nodes[list[i].node];
            put64(o,list[i].key);
            if(strings) {
                const uint32_t length=(uint32_t)strlen(n->text);
                put32(o,length);raw(o,n->text,length);
            } else ok=put_set(j,n,depth+1,o);
        }
    }
    free(list);
    if(!ok || o->full)return 0;
    const uint32_t size=(uint32_t)(o->used-start);
    memcpy(o->data+start,&size,4);memcpy(o->data+start+8,&groups,4);
    return 1;
}

int mcsm_online_convert(char *json,size_t size,int what,uint8_t **out,size_t *out_size) {
    Json j={json,json+size,malloc(MAX_NODES*sizeof(Node)),0};
    Out o={malloc(MAX_OUT),0,0};
    int ok=0;
    if(!j.nodes || !o.data)goto done;
    const unsigned root=value(&j,0);
    if(root==NONE)goto done;
    blank(&j);
    if(j.p!=j.end || j.nodes[root].type!=T_SET)goto done;
    /* The server puts {Name} in front of each document's name. */
    const char *const want=what==MCSM_ONLINE_FEED?"developer_feed":"choice_tracker";
    Node *doc=NULL;
    for(unsigned i=j.nodes[root].child;i!=NONE && !doc;i=j.nodes[i].next) {
        const char *key=j.nodes[i].key,*brace=*key=='{'?strchr(key,'}'):NULL;
        if(same(brace?brace+1:key,want))doc=&j.nodes[i];
    }
    const char *status=doc?text_of(&j,doc,"status"):NULL;
    if(!status || strcmp(status,"success") || !(what==MCSM_ONLINE_FEED?feed(&j,doc):choices(&j,doc)))goto done;
    /* Header: sizes, then the three types the game's own converter lists. */
    raw(&o,"5VSM",4);put32(&o,0);put32(&o,0);put32(&o,0);put32(&o,3);
    put64(&o,hash("PropertySet"));put32(&o,0x6fb5e7ba);
    put64(&o,0x84283cb979d71641ull);put32(&o,0x04993c79);
    put64(&o,hash("Symbol"));put32(&o,0x8472f3d3);
    const size_t start=o.used;
    if(!put_set(&j,doc,0,&o))goto done;
    const uint32_t length=(uint32_t)(o.used-start);
    memcpy(o.data+4,&length,4);
    ok=1;
done:
    free(j.nodes);
    if(ok){*out=o.data;*out_size=o.used;}else free(o.data);
    return ok;
}
