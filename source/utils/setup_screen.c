#include "utils/perf_trace.h"
/* A small CPU-drawn setup screen, used before vitaGL/module initialization.
 * It owns no shader or GL texture. Its display memory is returned after
 * the first renderer presentation. Text/geometry are authored here, not loaded from a pack. */
#include "utils/setup_screen.h"
#include "utils/input_bindings.h"
#include "utils/utils.h"
#include "utils/boot_font.h"
#include "utils/system_dialog.h"
#include "utils/ui_text.h"
#include <stdarg.h>
#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/ctrl.h>
#include <psp2/power.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#define SETUP_COMPLETE DATA_PATH "assets/runtime/setup-complete.bin"
static int setup_state=-1;
static const unsigned char setup_record[12]={'M','C','S','M','S','E','T','U','P',1,0xa6,0x59};
int mcsm_setup_is_complete(void) {
    if(setup_state>=0)return setup_state;
    setup_state=0;
    const char *paths[]={SETUP_COMPLETE,SETUP_COMPLETE ".new",SETUP_COMPLETE ".old"};
    for(unsigned i=0;i<3;++i) {
        unsigned char record[sizeof(setup_record)];FILE *f=fopen(paths[i],"rb");
        if(!f)continue;
        int ok=fread(record,1,sizeof(record),f)==sizeof(record) && fgetc(f)==EOF && !ferror(f) &&
            !memcmp(record,setup_record,sizeof(record));
        if(fclose(f))ok=0;
        if(ok){setup_state=1;break;}
    }
    return setup_state;
}
void mcsm_setup_complete(void) {
    if(!mcsm_setup_is_complete() &&
       file_mkpath(SETUP_COMPLETE,0777))
        (void)file_save_atomic(SETUP_COMPLETE,setup_record,sizeof(setup_record));
    /* No later callback may acquire the setup framebuffer, even if saving the
     * marker failed. Errors retain their separate, explicit presentation path. */
    setup_state=1;
}


static SceUID screen_mem = -1;
static uint32_t *pixels;
static uint32_t *buffers[2];
static int displayed=-1;
static uint64_t last_draw;
static int showing_options;
static void rect(int x,int y,int w,int h,uint32_t color) {
    if (!pixels) return;
    for (int j=y;j<y+h && j<544;j++) for (int i=x;i<x+w && i<960;i++)
        if (i>=0 && j>=0) pixels[j*960+i]=color;
}
static const McsmBootGlyph *next_glyph(const char **text) {
    const unsigned char *p=(const unsigned char *)*text;
    unsigned c=*p++;
    if(c>=128) {
        /* Decode only the BMP. Short-circuit at NUL even on truncated mod
         * metadata. Keep the existing single replacement for a malformed run. */
        if(c>=0xc2 && c<=0xdf && (*p&0xc0)==0x80)c=((c&31)<<6)|(*p++&63);
        else if(c>=0xe0 && c<=0xef && (p[0]&0xc0)==0x80 && (p[1]&0xc0)==0x80 &&
                !(c==0xe0 && p[0]<0xa0) && !(c==0xed && p[0]>=0xa0)) {
            c=((c&15)<<12)|((p[0]&63)<<6)|(p[1]&63);p+=2;
        } else {while((*p&0xc0)==0x80)++p;c='?';}
        if(c>255) {
            unsigned lo=0,hi=sizeof(mcsm_extra_glyphs)/sizeof(mcsm_extra_glyphs[0]);
            while(lo<hi) {
                unsigned mid=lo+(hi-lo)/2;
                if(mcsm_extra_glyphs[mid].code==c) {
                    *text=(const char *)p;
                    return &mcsm_extra_glyphs[mid].glyph;
                }
                if(mcsm_extra_glyphs[mid].code<c)lo=mid+1;else hi=mid;
            }
        }
    }
    *text=(const char *)p;
    if(c<32 || c>255)c='?';
    return &mcsm_boot_glyphs[c-32];
}
static void glyph_at(int x,int y,const McsmBootGlyph *g,int scale,uint32_t color) {
    for(unsigned j=0;j<g->height;++j) {
        for(unsigned i=0;i<g->width;) {
            if(!(g->rows[j]&(1u<<i))){++i;continue;}
            unsigned first=i++;while(i<g->width && (g->rows[j]&(1u<<i)))++i;
            rect(x+(int)first*scale,y+(g->top+(int)j)*scale,(int)(i-first)*scale,scale,color);
        }
    }
}
static int text_width(const char *text,int scale) {
    int width=0;
    while(text && *text)width+=next_glyph(&text)->advance*scale;
    return width;
}
static void text_at(int x,int y,const char *s,int scale,uint32_t color) {
    int origin=x;
    while(s && *s) {
        if(*s=='\n'){++s;y+=10*scale;x=origin;continue;}
        const McsmBootGlyph *g=next_glyph(&s);
        if(x+g->advance*scale>936){y+=10*scale;x=origin;}
        glyph_at(x+scale,y+scale,g,scale,0xff151510);
        glyph_at(x,y,g,scale,color);x+=g->advance*scale;
    }
}
static void clipped_text(int x,int y,const char *s,int scale,uint32_t color,int right) {
    if(text_width(s,scale)<=right-x){text_at(x,y,s,scale,color);return;}
    int limit=right-text_width("...",scale);
    while(s && *s) {
        const McsmBootGlyph *g=next_glyph(&s);
        if(x+g->advance*scale>limit)break;
        glyph_at(x+scale,y+scale,g,scale,0xff151510);glyph_at(x,y,g,scale,color);
        x+=g->advance*scale;
    }
    text_at(x,y,"...",scale,color);
}
static int begin(void) {
    if(screen_mem<0) {
        screen_mem=sceKernelAllocMemBlock("mcsm_setup",SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,4*1024*1024,NULL);
        if(screen_mem<0)screen_mem=sceKernelAllocMemBlock("mcsm_setup",SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,4*1024*1024,NULL);
        if(screen_mem<0)return 0;
        if(sceKernelGetMemBlockBase(screen_mem,(void **)&buffers[0])<0 || !buffers[0]) {
            sceKernelFreeMemBlock(screen_mem);screen_mem=-1;buffers[0]=NULL;return 0;
        }
        buffers[1]=buffers[0]+(2*1024*1024)/sizeof(uint32_t);
    }
    /* Finish each complete redraw off screen, including setup and settings text. */
    pixels=buffers[displayed==0?1:0];
    return 1;
}
int mcsm_setup_screen_open(void) {return begin();}
static int present(void) {
    /* A CPU-drawn page (settings, fallback) takes the panel back from the dialog. */
    if(mcsm_sysdlg_active())mcsm_sysdlg_close();
    SceDisplayFrameBuf fb={sizeof(fb),pixels,960,SCE_DISPLAY_PIXELFORMAT_A8B8G8R8,960,544};
    if(sceDisplaySetFrameBuf(&fb,SCE_DISPLAY_SETBUF_NEXTFRAME)>=0) {
        sceDisplayWaitVblankStart();
        displayed=pixels==buffers[0]?0:1;
        return 1;
    }
    return 0;
}
#define UI_COLOR(r,g,b) (0xff000000u|((unsigned)(b)<<16)|((unsigned)(g)<<8)|(unsigned)(r))
static const uint32_t ui_ink=UI_COLOR(237,233,222),ui_muted=UI_COLOR(176,178,165);
static const uint32_t ui_green=UI_COLOR(139,188,81),ui_selected=UI_COLOR(56,77,39);
static const uint32_t ui_action=UI_COLOR(64,101,45);

static void dirt_panel(int x,int y,int w,int h) {
    rect(x,y,w,h,UI_COLOR(49,36,26));
    for(int py=y;py<y+h;py+=8)for(int px=x;px<x+w;px+=8)
        if(((px/8)*17+(py/8)*7)%11<4)rect(px,py,8,8,UI_COLOR(53,39,28));
}
/* r320: every label is looked up in the player's language here, and a
 * translation that is too wide for its place drops one size before it is cut. */
static void centered(int x,int y,int width,const char *text,int scale,uint32_t color) {
    const char *english=text;
    text=mcsm_tr(text);
    int size=text_width(text,scale);
    if(text!=english && size>width && scale==3 && text_width(text,2)<=width){y+=5;scale=2;size=text_width(text,2);}
    if(size>width)clipped_text(x,y,text,scale,color,x+width);
    else text_at(x+(width-size)/2,y,text,scale,color);
}
/* Include the actual ink and its pixel shadow when vertically centering.
 * The font's cap height and descenders differ; fixed baseline offsets made
 * labels sit low inside buttons and misalign with their neighboring toggles. */
static void box_text(int x,int y,int width,int height,const char *text,int scale,uint32_t color,int align_center) {
    const char *english=text;
    text=mcsm_tr(text);
    /* Only translations shrink: a long mod name keeps its row's size and is cut. */
    if(text!=english && scale==3 && text_width(text,3)>width)scale=2;
    int top=12,bottom=0;
    for(const char *s=text;s && *s;) {
        const McsmBootGlyph *g=next_glyph(&s);
        if(!g->height)continue;
        if(g->top<top)top=g->top;
        if(g->top+g->height>bottom)bottom=g->top+g->height;
    }
    if(bottom<=top){top=0;bottom=7;}
    int baseline=y+(height-(bottom-top+1)*scale)/2-top*scale;
    if(align_center)centered(x,baseline,width,text,scale,color);
    else clipped_text(x,baseline,text,scale,color,x+width);
}
/* The settings controls use a raised face and a recessed lower edge.
 * Keep the outline inside the existing touch rectangle. */
static void settings_button(int x,int y,int w,int h,int selected) {
    const uint32_t light=selected?UI_COLOR(157,226,91):UI_COLOR(171,174,175);
    const uint32_t dark=selected?UI_COLOR(38,86,20):UI_COLOR(57,59,64);
    rect(x,y+3,w,h,UI_COLOR(12,12,12));
    rect(x,y,w,h,selected?UI_COLOR(241,255,215):UI_COLOR(10,11,12));
    rect(x+2,y+2,w-4,h-4,dark);
    rect(x+2,y+2,w-7,h-9,light);
    rect(x+5,y+5,w-10,h-12,selected?UI_COLOR(55,118,26):UI_COLOR(99,102,107));
}
static void menu_button(int x,int y,int width,const char *label,int selected) {
    if(showing_options) {
        settings_button(x,y,width,48,selected);
        box_text(x+8,y-1,width-16,48,label,3,ui_ink,1);
        return;
    }
    rect(x+2,y+3,width,48,UI_COLOR(13,14,12));
    rect(x,y,width,48,selected?ui_green:UI_COLOR(106,108,95));
    rect(x+2,y+2,width-4,44,selected?ui_action:UI_COLOR(62,65,56));
    rect(x+3,y+3,width-6,2,selected?UI_COLOR(132,169,80):UI_COLOR(136,139,121));
    box_text(x+8,y,width-16,48,label,3,ui_ink,1);
}
static void stone_panel(int x,int y,int width,int height) {
    if(showing_options) {
        rect(x,y,width,height,UI_COLOR(12,13,14));
        rect(x+2,y+2,width-4,height-4,UI_COLOR(82,84,86));
        rect(x+2,y+2,width-7,height-7,UI_COLOR(23,24,26));
        rect(x+5,y+5,width-10,height-10,UI_COLOR(44,46,48));
        return;
    }
    rect(x+2,y+3,width,height,UI_COLOR(13,14,12));
    rect(x,y,width,height,UI_COLOR(97,100,89));
    rect(x+2,y+2,width-4,height-4,UI_COLOR(57,59,52));
}
/* Wrap words inside an explicit box; long unbroken paths still advance one
 * glyph at a time. No description can paint over controls or the status line. */
static void wrapped_text(int x,int y,const char *s,int scale,uint32_t color,int right,unsigned rows) {
    s=mcsm_tr(s);
    int origin=x,line_height=10*scale;unsigned row=0;
    while(s && *s && row<rows) {
        while(*s==' ')++s;
        if(!*s)break;
        const char *end=s;while(*end && *end!=' ' && *end!='\n')++end;
        const char *q=s;int width=0;
        while(q<end)width+=next_glyph(&q)->advance*scale;
        if(x>origin && x+width>right){x=origin;y+=line_height;if(++row>=rows)break;}
        while(s<end && row<rows) {
            const char *next=s;const McsmBootGlyph *g=next_glyph(&next);
            if(x+g->advance*scale>right){x=origin;y+=line_height;if(++row>=rows)break;}
            if(row==rows-1 && *next && x+(g->advance+text_width("...",1))*scale>right) {
                text_at(x,y,"...",scale,color);return;
            }
            glyph_at(x+scale,y+scale,g,scale,0xff151510);glyph_at(x,y,g,scale,color);
            x+=g->advance*scale;s=next;
        }
        if(*s=='\n'){++s;x=origin;y+=line_height;++row;}
        else if(*s==' '){++s;x+=mcsm_boot_glyphs[0].advance*scale;}
    }
    if(s && *s && row>=rows)text_at(right-text_width("...",scale),y-line_height,"...",scale,color);
}
/* Stable 8px tiles, drawn only when the settings page changes. */
static void settings_background(void) {
    static const uint32_t earth[]={UI_COLOR(62,43,32),UI_COLOR(70,49,35),
        UI_COLOR(54,39,30),UI_COLOR(60,43,33)};
    static const uint32_t stone[]={UI_COLOR(31,32,34),UI_COLOR(35,36,38),
        UI_COLOR(29,30,32),UI_COLOR(32,33,35)};
    unsigned seed=357;
    for(int y=0;y<544;y+=8)for(int x=0;x<960;x+=8) {
        seed=seed*1664525u+1013904223u;
        rect(x,y,8,8,(x<224?earth:stone)[seed>>30]);
    }
    for(int x=0;x<224;x+=8) {
        seed=seed*1664525u+1013904223u;
        rect(x,0,8,8+4*(int)(seed>>30),seed&0x10000u?UI_COLOR(77,131,39):UI_COLOR(96,148,48));
    }
    rect(0,0,224,4,UI_COLOR(149,201,76));
    rect(220,0,4,544,UI_COLOR(15,14,13));
    rect(16,382,188,2,UI_COLOR(31,22,17));
    rect(16,384,188,2,UI_COLOR(103,77,54));
}
/* Every loader page uses the Settings frame. Drawn directly, without image
 * decode, shaders or another allocation; only the sidebar's context changes. */
static void frame(const char *title,const char *hint) {
    if(showing_options)settings_background();
    else {
        rect(0,0,960,544,UI_COLOR(28,29,26));
        for(int y=0;y<544;y+=16)for(int x=224;x<960;x+=16)
            if(((x/16)^(y/16))&1)rect(x,y,16,16,UI_COLOR(30,31,28));
        dirt_panel(0,0,224,544);
        rect(0,0,224,6,UI_COLOR(83,125,43));
    }
    centered(16,30,192,"MINECRAFT",3,0xffffffff);
    centered(16,63,192,"STORY MODE",3,showing_options?UI_COLOR(255,201,69):0xffffffff);
    centered(16,103,192,"Before you play",2,UI_COLOR(173,189,128));
    if(title)centered(248,30,688,title,4,ui_ink);
    centered(248,80,688,hint,2,ui_muted);
}
static void sidebar_item(int y,const char *label,int selected) {
    if(showing_options) {
        settings_button(16,y-13,192,46,selected);
        box_text(24,y-14,176,46,label,3,0xffffffff,1);
        return;
    }
    if(selected){rect(16,y-13,192,46,ui_selected);rect(16,y-9,3,38,ui_green);}
    box_text(24,y-13,176,46,label,3,selected?0xffffffff:ui_muted,1);
}
static void loading_chrome(void) {
    frame("Getting ready","Preparing your game files.");
    sidebar_item(160,"Loading",1);
    centered(16,398,192,"Please wait...",2,ui_green);
    centered(16,438,192,"Keep open",2,ui_muted);
    stone_panel(248,120,688,292);
    centered(272,140,640,"CURRENT TASK",2,ui_green);
    centered(272,362,640,"Your story will continue automatically.",2,ui_muted);
    centered(248,520,688,"Loading continues automatically.",2,ui_muted);
}
enum { PROGRESS_X=272, PROGRESS_Y=260, PROGRESS_WIDTH=640, PROGRESS_SEGMENT=80 };
void mcsm_setup_progress(const char *stage,uint64_t done,uint64_t total) {
    if(!mcsm_setup_is_complete())mcsm_setup_task(stage,done,total);
}
void mcsm_setup_task(const char *stage,uint64_t done,uint64_t total) {
    sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
    uint64_t now=sceKernelGetSystemTimeWide();
    /* No one-frame setup flash when a cached/short stage finishes quickly.
     * Actual lengthy installs/checks still show progress, never settings. */
    static char previous_stage[96];static uint64_t stage_started,previous_done;
    /* Stage identity is bounded like its stored prefix, so a long label cannot
     * restart the first-show timer on every callback. */
    int changed=strncmp(previous_stage,stage,sizeof(previous_stage)-1) || done<previous_done;
    if(changed) {
        snprintf(previous_stage,sizeof(previous_stage),"%s",stage);stage_started=now;
    }
    previous_done=done;
    if(screen_mem<0 && now-stage_started<400000)return;
    /* Unknown totals still report done=0. Throttle those directory callbacks
     * exactly like byte progress, without restarting the stage's first-show timer. */
    if(!changed && !(total && done>=total) && now-last_draw<100000)return;
    last_draw=now;
    /* The Vita's own progress dialog over the LiveArea picture; the drawn page
     * below is only the fallback when GXM is not ours to use. */
    if(screen_mem<0) {
        char text[400],line[200];
        const char *localized=mcsm_tr(stage);
        if(localized!=stage)snprintf(line,sizeof(line),"%s",localized);
        else mcsm_sysdlg_sentence(stage,line,sizeof(line));
        snprintf(text,sizeof(text),"%s\n\n%s",line,mcsm_tr("This is done once. Please keep the game open."));
        int pct=-1;
        if(total){unsigned long long p=done*100ull/total;pct=p>100?100:(int)p;}
        if(mcsm_sysdlg_progress(text,pct))return;
    }
    if(!begin())return;
    showing_options=0;
    loading_chrome();
    if(text_width(stage,3)<=640)centered(272,172,640,stage,3,ui_ink);
    else wrapped_text(272,172,stage,3,ui_ink,912,2);
    rect(PROGRESS_X-4,PROGRESS_Y-4,PROGRESS_WIDTH+8,20,UI_COLOR(20,23,17));
    rect(PROGRESS_X-2,PROGRESS_Y-2,PROGRESS_WIDTH+4,16,UI_COLOR(37,40,32));
    char line[96];
    if(total) {
        unsigned pct=(unsigned)(done*100/total);if(pct>100)pct=100;
        rect(PROGRESS_X,PROGRESS_Y,PROGRESS_WIDTH*pct/100,12,ui_green);
        snprintf(line,sizeof(line),"%u%%",pct);
    } else {
        enum { TRAVEL=PROGRESS_WIDTH-PROGRESS_SEGMENT };
        unsigned offset=(unsigned)(((now-stage_started)/4000u)%(2u*TRAVEL));
        if(offset>TRAVEL)offset=2u*TRAVEL-offset;
        rect(PROGRESS_X+(int)offset,PROGRESS_Y,PROGRESS_SEGMENT,12,ui_green);
        snprintf(line,sizeof(line),"Please wait...");
    }
    centered(272,306,640,line,3,ui_green);
    present();
}

int mcsm_setup_draw_boot(void) {
    return 0; /* Retired: ordinary boots must never display a loader menu. */
}

int mcsm_setup_draw_launcher(unsigned row,const char *status) {
    (void)row;(void)status;return 0; /* Compatibility entrypoint, no scanout. */
}
/* Four original 12px menu icons. Align their shadows with the title. */
static void settings_title(unsigned tab,const char *label) {
    static const char icons[4][12][13]={
        { "     hh     "," hh  ss  hh "," hshhsshhsh ","  ssssssss  ",
          "  hs####sh  ","hss#    #ssh","dss#    #ssd","  ss####ss  ",
          "  dssssssd  "," ssddssddss "," dd  ss  dd ","     dd     " },
        { "            ","  ###  ###  "," #hhh##hhh# ","#hssssssssh#",
          "#hs#ssssgss#","#h###ssarsd#","#hs#ssssssd#","#dsss##sssd#",
          "#dsd#  #dsd#"," dd#    #dd "," ##      ## ","            " },
        { "############","#llglgglllg#","#ggggglgggg#","#fgffggfgfg#",
          "#bfbbfgbfbf#","#cbbcbbbcbb#","#bbbcbbubcb#","#bubbccbbbb#",
          "#cbbbbbcbbu#","#bbcubbubbb#","#ubbuubbubu#","############" },
        { "  ##    ##  ","  ha    ha  ","  aa    aa  ","  aa    aa  ",
          "############","#hhhhhhhhhh#","#dssssssssd#"," #dssssssd# ",
          "  #dddddd#  ","   ######   ","    #ss#    ","    #dd#    " }
    };
    static const char keys[]="#hsdglfbcuar";
    static const uint32_t colors[]={
        UI_COLOR(13,14,15),UI_COLOR(252,253,248),UI_COLOR(189,195,200),UI_COLOR(102,110,121),
        UI_COLOR(96,166,43),UI_COLOR(163,219,77),UI_COLOR(57,106,38),UI_COLOR(134,87,56),
        UI_COLOR(170,117,75),UI_COLOR(91,60,44),UI_COLOR(255,195,54),UI_COLOR(219,70,53)
    };
    const char *title=mcsm_tr(label);
    int w=text_width(title,4);
    if(tab>=4 || w>632){centered(248,30,688,label,4,ui_ink);return;}
    const int left=248+(688-w-52)/2;
    for(int y=0;y<12;y++)for(int x=0;x<12;x++) {
        const char pixel=icons[tab][y][x];
        if(pixel==' ')continue;
        const char *key=strchr(keys,pixel);
        if(key && *key)rect(left+x*3,26+y*3,3,3,colors[key-keys]);
    }
    text_at(left+52,30,title,4,ui_ink);
}
static void settings_chrome(unsigned tab,const char *title,const char *hint,int dirty,const char *status,const char *keys) {
    frame(NULL,hint);
    settings_title(tab,title);
    rect(224,510,736,34,UI_COLOR(20,21,23));
    rect(224,508,736,2,UI_COLOR(71,73,75));
    const char *tabs[MCSM_UI_TABS]={"General","Controls","Mods","Plugins"};
    for(unsigned i=0;i<MCSM_UI_TABS;++i)
        sidebar_item(MCSM_UI_TAB_TOP+13+(int)(MCSM_UI_TAB_STEP*i),tabs[i],tab==i);
    centered(16,398,192,dirty?"Changes to save":"Ready to play",2,ui_green);
    centered(16,438,192,"START: save",2,ui_muted);
    centered(16,470,192,"O: back",2,ui_muted);
    centered(16,508,192,"L / R: tabs",2,ui_green);
    /* Warnings are told apart by their English text; the "Nothing does" line
     * arrives already translated, so match its translated start too. */
    const char *nothing=mcsm_tr("Nothing does \"%s\". Save again to keep it.");
    uint32_t status_color=status && (!strncasecmp(status,"Could not",9) || !strncasecmp(status,"Nothing",7) ||
        !strncmp(status,nothing,6))?UI_COLOR(229,118,95):ui_green;
    centered(248,482,688,status?status:"",2,status_color);
    centered(248,520,688,keys,2,ui_muted);
}
static const uint32_t ui_bad=UI_COLOR(229,118,95);
static void card(int y,int h) {
    stone_panel(248,y,688,h);
}
static void selection(int y) {
    rect(258,y-11,668,38,UI_COLOR(170,215,119));
    rect(260,y-9,664,34,UI_COLOR(32,48,30));
}
static void toggle(int x,int y,int enabled) {
    rect(x,y,56,28,UI_COLOR(20,23,17));
    rect(x+2,y+2,52,24,enabled?UI_COLOR(54,123,24):UI_COLOR(75,77,80));
    rect(x+2,y+2,52,3,enabled?UI_COLOR(35,83,17):UI_COLOR(48,50,53));
    const int knob=x+(enabled?30:2);
    rect(knob,y+2,24,24,UI_COLOR(134,136,138));
    rect(knob,y+2,24,20,UI_COLOR(216,218,219));
    rect(knob,y+2,24,3,0xffffffff);
}
int mcsm_setup_draw_options(unsigned row,unsigned language,unsigned mods,int dirty,const char *status) {
    static const char *langs[]={"English","French","German","Spanish","Portuguese","Russian","Chinese"};
    (void)mods;
    if(!begin())return 0;
    showing_options=1;
    settings_chrome(0,"Settings","Saving closes the game. Open it again to play.",dirty,status,
                    "D-pad: move   X: select   or tap");
    card(120,132);
    /* Heading above the row, value between the two arrows. Drawn from the same
     * constants the hit-test uses, so a tap on this heading is not a tap on the
     * control under it. */
    centered(MCSM_UI_ARROW_L,MCSM_UI_OPT_ROW_Y-38,664,"GAME LANGUAGE",2,ui_muted);
    /* 7 = Automatic: the Vita's own language, named on the line below. */
    const int automatic=language==7u;
    rect(MCSM_UI_VALUE_X,MCSM_UI_OPT_ROW_Y,MCSM_UI_VALUE_W,MCSM_UI_ROW_H,UI_COLOR(12,13,14));
    rect(MCSM_UI_VALUE_X+2,MCSM_UI_OPT_ROW_Y+3,MCSM_UI_VALUE_W-4,MCSM_UI_ROW_H-5,UI_COLOR(28,30,31));
    box_text(MCSM_UI_VALUE_X,MCSM_UI_OPT_ROW_Y,MCSM_UI_VALUE_W,MCSM_UI_ROW_H,
             automatic?"Automatic":langs[language%7],3,ui_green,1);
    menu_button(MCSM_UI_ARROW_L,MCSM_UI_OPT_ROW_Y,MCSM_UI_ARROW_W,"<",row==0);
    menu_button(MCSM_UI_ARROW_R,MCSM_UI_OPT_ROW_Y,MCSM_UI_ARROW_W,">",row==0);
    menu_button(248,MCSM_UI_SAVE_Y,688,"Save & close",row==1);
    menu_button(248,MCSM_UI_CANCEL_Y,688,"Discard & play",row==2);
    if(automatic) {
        static char line[160];
        snprintf(line,sizeof(line),mcsm_tr("Same as the Vita: %s."),mcsm_tr(langs[mcsm_vita_language()%7]));
        centered(248,432,688,mcsm_vita_language_missing()?"The game does not have the Vita's language. It uses English.":line,2,ui_muted);
    } else centered(248,432,688,"Changes menus and subtitles. Voices stay English.",2,ui_muted);
    return present();
}
int mcsm_setup_draw_saved(void) {
    if(!begin())return 0;
    showing_options=1;
    frame("Settings saved","Your choices are stored.");
    sidebar_item(MCSM_UI_TAB_TOP+13,"Saved",1);
    centered(16,398,192,"Closing...",2,ui_green);
    stone_panel(248,160,688,212);
    centered(272,206,640,"The game will close now.",3,ui_ink);
    centered(272,262,640,"Open it again to play with your",2,ui_muted);
    centered(272,288,640,"new settings.",2,ui_muted);
    centered(248,460,688,"This keeps language and mod changes from being",2,ui_muted);
    centered(248,486,688,"applied halfway through a startup.",2,ui_muted);
    return present();
}
static void scrollbar(unsigned start,unsigned rows) {
    if(rows<=MCSM_UI_LIST_ROWS)return;
    const unsigned track=MCSM_UI_LIST_ROWS*MCSM_UI_LIST_STEP-12u;
    unsigned thumb=track*MCSM_UI_LIST_ROWS/rows;if(thumb<12)thumb=12;
    rect(928,132,3,(int)track,UI_COLOR(93,98,84));
    rect(928,132+(int)((track-thumb)*start/(rows-MCSM_UI_LIST_ROWS)),3,(int)thumb,ui_green);
}
static int list_row_y(unsigned i,unsigned start,unsigned row) {
    const int y=MCSM_UI_LIST_TOP+14+MCSM_UI_LIST_STEP*(int)(i-start);
    if(i==row)selection(y);
    return y-11;
}
/* A setting and its value. The value column starts where a tap changes it. */
static void value_row(int y,const char *label,const char *value,int active) {
    box_text(272,y,MCSM_UI_CTRL_VALUE_X-280,38,label,3,active?ui_ink:ui_muted,0);
    box_text(MCSM_UI_CTRL_VALUE_X,y,300,38,value,3,active?ui_green:ui_muted,0);
}
static void help_card(const char *first,const char *second) {
    card(384,82);
    centered(272,398,640,first,2,ui_ink);
    centered(272,432,640,second,2,ui_muted);
}
int mcsm_setup_draw_controls(unsigned row,unsigned start,const McsmControls *c,int dirty,const char *status) {
    if(!begin())return 0;
    showing_options=1;
    settings_chrome(1,"Controls","Choose what every button does.",dirty,status,
                    "X: change   Triangle: find a button");
    card(120,252);
    for(unsigned i=start;i<MCSM_CTRL_ROWS && i<start+MCSM_UI_LIST_ROWS;i++) {
        const int y=list_row_y(i,start,row);
        if(i==MCSM_CTRL_ROW_LAYOUT) {
            value_row(y,"Layout",mcsm_bindings_layout_name(mcsm_bindings_match(c)),1);
        } else if(i==MCSM_CTRL_ROW_CONFIRM) {
            static const char *const names[]={"Cross","Circle","Custom"};
            value_row(y,"Confirm button",names[mcsm_bindings_confirm(c)],1);
        } else if(i==MCSM_CTRL_ROW_REAR) {
            value_row(y,"Rear touch pad",c->back_touch?"On":"Off",1);
        } else if(i==MCSM_CTRL_ROW_STICKS) {
            value_row(y,"Analog sticks",c->swap_sticks?"Swapped":"Normal",1);
        } else if(i<MCSM_CTRL_ROW_RESET) {
            const unsigned src=i-MCSM_CTRL_ROW_SOURCE;
            const unsigned act=c->actions[src];
            value_row(y,mcsm_binding_source_name(src),mcsm_binding_action_name(act),
                      act!=MCSM_ACT_NONE && (src<MCSM_SRC_BACK_UL || c->back_touch));
        } else {
            box_text(272,y,640,38,i==MCSM_CTRL_ROW_RESET?"Reset to default":
                     i==MCSM_CTRL_ROW_SAVE?"Save & close":"Discard & play",3,ui_ink,0);
        }
    }
    scrollbar(start,MCSM_CTRL_ROWS);
    if(row==MCSM_CTRL_ROW_LAYOUT) {
        static const char *const about[MCSM_LAYOUT_COUNT+1]={
            "L looks around, R runs and crafts. No rear touch.",
            "Like Default, with L2, R2, L3 and R3 on the rear pad.",
            "L sends L2, R sends R2. The rear pad does nothing.",
            "Your own layout." };
        help_card(about[mcsm_bindings_match(c)],"Pick a ready-made layout, then change any button.");
    } else if(row==MCSM_CTRL_ROW_CONFIRM) {
        help_card("Choose which button confirms. The other one goes back.","Button pictures in the game do not change.");
    } else if(row==MCSM_CTRL_ROW_REAR) {
        help_card("The four corners of the rear pad work as extra buttons.","The game can be played without it.");
    } else if(row==MCSM_CTRL_ROW_STICKS) {
        help_card("Normal: the left stick walks, the right stick aims.","Swapped is handy if you are left-handed.");
    } else if(row<MCSM_CTRL_ROW_RESET) {
        const unsigned src=row-MCSM_CTRL_ROW_SOURCE;
        help_card(src>=MCSM_SRC_BACK_UL && !c->back_touch?"The rear touch pad is off.":
                  mcsm_binding_action_help(c->actions[src]),
                  "X: choose an action   Square: default");
    } else if(row==MCSM_CTRL_ROW_RESET) {
        help_card("Put every control back to how it came.","Nothing is stored until you save.");
    } else if(row==MCSM_CTRL_ROW_SAVE) {
        help_card("Save everything and close the game.","Open it again to play with your controls.");
    } else {
        help_card("Forget these changes and start the game.","");
    }
    return present();
}
int mcsm_setup_draw_picker(unsigned source,unsigned index,unsigned start,unsigned current,int dirty,const char *status) {
    if(!begin())return 0;
    showing_options=1;
    char title[48];snprintf(title,sizeof(title),"%s",mcsm_binding_source_name(source));
    settings_chrome(1,title,"What should this control do?",dirty,status,"X: choose   O: cancel");
    card(120,252);
    const unsigned rows=mcsm_binding_choice_count();
    for(unsigned i=start;i<rows && i<start+MCSM_UI_LIST_ROWS;i++) {
        const int y=list_row_y(i,start,index);
        const unsigned act=mcsm_binding_choice(i);
        box_text(272,y,480,38,mcsm_binding_action_name(act),3,ui_ink,0);
        if(act==current)box_text(760,y,152,38,"Now",3,ui_green,1);
    }
    scrollbar(start,rows);
    help_card(mcsm_binding_action_help(mcsm_binding_choice(index)),"Several controls can do the same thing.");
    return present();
}
int mcsm_setup_draw_mods(unsigned row,unsigned start,unsigned count,const McsmModRow *list,unsigned mods,int dirty,const char *status) {
    if(!begin())return 0;
    showing_options=1;
    settings_chrome(2,"Mods","Lower in the list loads later and wins.",dirty,status,
                    count>1?"X: on / off   Square / Triangle: move up / down":"X: on / off");
    card(120,252);
    const unsigned rows=count+2; /* master switch, mods, Save & close */
    for(unsigned i=start;i<rows && i<start+MCSM_UI_LIST_ROWS;i++) {
        const int y=list_row_y(i,start,row);
        if(!i || i>count) {
            box_text(272,y,550,38,i?"Save & close":"Use mods",3,ui_ink,0);
            if(!i)toggle(860,y+4,(int)mods);
            continue;
        }
        const McsmModRow *mod=&list[i-1];
        box_text(272,y,550,38,mod->title,3,*mod->problem?ui_bad:mods && mod->enabled?ui_ink:ui_muted,0);
        toggle(860,y+4,mod->enabled);
    }
    scrollbar(start,rows);
    if(row>0 && row<=count) {
        const McsmModRow *mod=&list[row-1];
        card(384,82);
        if(*mod->problem) {
            centered(272,398,640,"This mod is skipped:",2,ui_bad);
            centered(272,432,640,mod->problem,2,ui_ink);
        } else {
            wrapped_text(272,394,mod->description,2,ui_ink,914,*mod->detail?2:3);
            if(*mod->detail)clipped_text(272,440,mod->detail,2,ui_green,914);
        }
    } else if(!count) {
        help_card("No mods yet. Copy a mod folder or ZIP to","ux0:data/mcsm/mods/");
    } else if(!row) {
        help_card(mods?"Mods that are switched on will load.":"All mods are skipped.","Each mod also has its own switch below.");
    } else {
        help_card("Save everything and close the game.","Open it again to play with your mods.");
    }
    return present();
}
/* Read only: what each plugin is, whether this Vita has it, and the one step
 * that fixes it. Required ones that are missing are red, suggested ones grey. */
int mcsm_setup_draw_plugins(unsigned row,unsigned count,const McsmPluginRow *list,int dirty,const char *status) {
    if(!begin())return 0;
    showing_options=1;
    settings_chrome(3,"Plugins","What the game needs, and what helps.",dirty,status,"D-pad: move   O: back");
    card(120,252);
    for(unsigned i=0;i<count && i<MCSM_UI_LIST_ROWS;i++) {
        const McsmPluginRow *p=&list[i];
        const int y=list_row_y(i,0,row);
        box_text(272,y,360,38,p->name,3,p->ok?ui_ink:p->required?ui_bad:ui_muted,0);
        box_text(640,y,272,38,p->state,3,p->ok?ui_green:p->required?ui_bad:ui_muted,0);
    }
    if(row<count) {
        const McsmPluginRow *p=&list[row];
        card(384,82);
        wrapped_text(272,394,p->about,2,ui_ink,914,1);
        if(*p->fix)wrapped_text(272,418,p->fix,2,p->required?ui_bad:ui_green,914,2);
        else wrapped_text(272,418,"Nothing to do.",2,ui_muted,914,1);
    }
    return present();
}
/* Called after the first game display queue submission. Wait for that queue to
 * replace our framebuffer before freeing it; never blank the new game frame. */
static void mcsm_setup_release_after_present_measured_body(void) {
    if(screen_mem<0)return;
    sceGxmDisplayQueueFinish();
    sceDisplayWaitVblankStart();
    SceDisplayFrameBuf current={0};current.size=sizeof(current);
    if(sceDisplayGetFrameBuf(&current,SCE_DISPLAY_SETBUF_IMMEDIATE)<0 ||
       current.base==buffers[0] || current.base==buffers[1])return;
    sceKernelFreeMemBlock(screen_mem);screen_mem=-1;pixels=NULL;showing_options=0;
    buffers[0]=buffers[1]=NULL;displayed=-1;
}

void mcsm_setup_release_after_present(void) {
    if(screen_mem<0)return;
    const uint64_t start=mcsm_perf_begin(PERF_SETUP);
    mcsm_setup_release_after_present_measured_body();
    mcsm_perf_end(PERF_SETUP,start,0);
}

void mcsm_setup_screen_close(void) {
    mcsm_sysdlg_close();
    if(screen_mem<0)return;
    /* The last picture can stay on the panel until the game draws, and a menu
     * that no longer answers looks frozen. Leave a black one. */
    if(begin()){rect(0,0,960,544,0xff000000u);(void)present();}
    sceDisplaySetFrameBuf(NULL,SCE_DISPLAY_SETBUF_NEXTFRAME);
    sceDisplayWaitVblankStart(); sceDisplayWaitVblankStart();
    SceDisplayFrameBuf current={0};current.size=sizeof(current);
    /* A rejected blank or unreadable scanout must not free live display memory.
     * The first game presentation can retire it through the existing queue guard. */
    if(sceDisplayGetFrameBuf(&current,SCE_DISPLAY_SETBUF_IMMEDIATE)<0 ||
       current.base==buffers[0] || current.base==buffers[1]) {
        showing_options=0;return;
    }
    sceKernelFreeMemBlock(screen_mem); screen_mem=-1; pixels=NULL;showing_options=0;
    buffers[0]=buffers[1]=NULL;displayed=-1;
}
enum { ERROR_ROWS=12, ERROR_LEFT=272, ERROR_RIGHT=912, ERROR_TOP=140 };
static unsigned error_page(const char *message,unsigned first) {
    enum { LINE_BYTES=512, LEFT=ERROR_LEFT, RIGHT=ERROR_RIGHT };
    char line[LINE_BYTES];unsigned row=0,used=0;int width=0;
    if(!begin())return 0;
    frame("One more step","The game needs your attention before continuing.");
    sidebar_item(160,"Attention",1);
    centered(16,398,192,"Setup paused",2,UI_COLOR(229,118,95));
    centered(16,438,192,"Close and retry.",2,ui_muted);
    centered(16,470,192,"X / O: close",2,ui_muted);
    stone_panel(248,120,688,292);
    /* Wrap by glyph width rather than a character count, preserving every path
     * and UTF-8 character while keeping all twelve rows inside the stone panel. */
    for(;;) {
        const char *next=message;
        /* EOF/newline also produce a nonnull fallback glyph; the flush below
         * breaks/continues before consuming it. Keep no nullable glyph state. */
        const McsmBootGlyph *g=next_glyph(&next);
        const char *encoded=message;
        unsigned bytes=(unsigned)(next-message);
        /* The font substitutes unsupported UTF-8 with one question mark.
         * A malformed continuation run can consume arbitrarily many bytes;
         * retain its one visible glyph, never copy that run into a line. */
        if(g==&mcsm_boot_glyphs['?'-32] && bytes>1){encoded="?";bytes=1;}
        if(!*message || *message=='\n' || width+g->advance*2>RIGHT-LEFT || used+bytes>=LINE_BYTES) {
            /* Break at the last space, so a word stays whole. A long path or a
             * text without spaces is still cut where the panel ends. */
            unsigned cut=used;
            line[used]=0;
            if(*message && *message!='\n' && *message!=' ')
                for(unsigned k=used;k>1;--k)if(line[k-1]==' '){
                    if(text_width(line+k,2)<=(RIGHT-LEFT)/2)cut=k;
                    break;
                }
            char kept=line[cut];line[cut]=0;
            if(row>=first && row<first+ERROR_ROWS)
                text_at(LEFT,ERROR_TOP+(int)(row-first)*20,line,2,ui_ink);
            row++;
            if(cut<used) {
                line[cut]=kept;used-=cut;memmove(line,line+cut,used+1);
                width=text_width(line,2);
                continue;
            }
            used=0;width=0;
            if(!*message)break;
            if(*message=='\n' || *message==' '){message++;continue;}
        }
        memcpy(line+used,encoded,bytes);used+=bytes;width+=g->advance*2;message=next;
    }
    if(row>ERROR_ROWS) {
        unsigned thumb=240u*ERROR_ROWS/row;if(thumb<12)thumb=12;
        unsigned bounded=first<row-ERROR_ROWS?first:row-ERROR_ROWS;
        rect(928,136,3,240,UI_COLOR(93,98,84));
        rect(928,136+(240-thumb)*bounded/(row-ERROR_ROWS),3,thumb,ui_green);
        centered(248,432,688,"Up / Down: scroll details",2,ui_green);
    }
    menu_button(412,464,360,"Close game",1);
    centered(248,520,688,"Reopen the game when you are ready to retry.",2,ui_muted);
    return present()?row:0;
}
static void error_page_run(const char *message) __attribute__((noreturn));
void mcsm_setup_error(const char *message) {
    mcsm_setup_error_text(message,mcsm_tr(message));
}
void mcsm_setup_errorf(const char *format,...) {
    char english[720],localized[1024];
    va_list args,copy;
    va_start(args,format);va_copy(copy,args);
    vsnprintf(english,sizeof(english),format,args);
    const char *translated=mcsm_tr(format);
    if(translated!=format)vsnprintf(localized,sizeof(localized),translated,copy);
    else snprintf(localized,sizeof(localized),"%s",english);
    va_end(copy);va_end(args);
    mcsm_setup_error_text(english,localized);
}
void mcsm_setup_error_text(const char *english,const char *localized) {
    if(!localized)localized=english;
    showing_options=0;
    if(screen_mem<0) {
        /* The system message box: one OK, then the game closes. The system font
         * shows every game language. Only untranslated loader capitals are
         * rewritten as sentences. Text holds three bytes per Chinese glyph. */
        char text[1024];
        const char *closing=mcsm_tr("\n\nThe game will now close.");
        if(strcmp(localized,english))snprintf(text,sizeof(text)-strlen(closing),"%s",localized);
        else mcsm_sysdlg_sentence(english,text,(unsigned)(sizeof(text)-strlen(closing)));
        strcat(text,closing);
        if(mcsm_sysdlg_message(text)){mcsm_sysdlg_close();sceKernelExitProcess(0);}
    }
    error_page_run(localized);
}
void mcsm_setup_notice(const char *localized) {
    if(screen_mem<0)(void)mcsm_sysdlg_message(localized);
}
void mcsm_setup_guide(const char *english,const char *localized,const char *how) {
    showing_options=0;
    if(screen_mem<0) {
        char text[512];
        const char *steps=mcsm_tr(how),*closing=mcsm_tr("\n\nThe game will now close.");
        const int n=snprintf(text,sizeof(text),"%s\n\n%s%s",localized,steps,closing);
        const int fits=n>=0 && (size_t)n<sizeof(text);
        if(mcsm_sysdlg_message(fits?text:localized)) {
            if(!fits) {
                snprintf(text,sizeof(text),"%s%s",steps,closing);
                (void)mcsm_sysdlg_message(text);
            }
            mcsm_sysdlg_close();sceKernelExitProcess(0);
        }
    }
    /* Both pages as one drawn page; it scrolls. */
    static char page[2048];
    (void)english;
    snprintf(page,sizeof(page),"%s\n\n%s",localized,mcsm_tr(how));
    error_page_run(page);
}
static void error_page_run(const char *message) {
    unsigned first=0,rows=error_page(message,0),previous=~0u;
    if(!rows)sceKernelExitProcess(1);
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    int armed=0;
    for(;;) {
        SceCtrlData pad={0};
        if(sceCtrlPeekBufferPositive(0,&pad,1)>0) {
            unsigned pressed=pad.buttons&~previous;previous=pad.buttons;
            unsigned next=first;
            if((pressed&SCE_CTRL_DOWN) && first+ERROR_ROWS<rows)next++;
            if((pressed&SCE_CTRL_UP) && first)next--;
            if(next!=first){first=next;rows=error_page(message,first);if(!rows)sceKernelExitProcess(1);}
            if(!(pad.buttons&(SCE_CTRL_CROSS|SCE_CTRL_CIRCLE))) armed=1;
            else if(armed) { mcsm_setup_screen_close(); sceKernelExitProcess(0); }
        }
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT); sceKernelDelayThread(50000);
    }
}
