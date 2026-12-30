#include "utils/perf_trace.h"
#include "utils/boot_settings.h"
#include "reimpl/controls.h"
#include "utils/mods.h"
#include "utils/setup_screen.h"
#include "utils/plugins.h"
#include "utils/ui_text.h"
#include "utils/input_bindings.h"
#include "utils/config.h"
#include "utils/utils.h"
#include "utils/logger.h"
#include "utils/dialog.h"
#include "reimpl/miniz_zlib.h"
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/apputil.h>
#include <psp2/appmgr.h>
#include <psp2/system_param.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include <ctype.h>
#include <strings.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <unistd.h>

#define OPTIONS DATA_PATH "settings/boot.bin" /* migration input only */
#define PREFERENCES DATA_PATH "assets/runtime/preferences.bin"
typedef struct { uint32_t magic,version,fps,resolution,language,crc; } LegacyBootOptions;
_Static_assert(sizeof(McsmBootOptions)==28,"preferences record ABI");
#define DISPLAY_OPTIONS DATA_PATH "assets/runtime/display.bin"
typedef struct { uint32_t magic,resolution,crc; } DisplayOptions;
_Static_assert(sizeof(DisplayOptions)==12,"display preset record ABI");
/* The only menu owner is main's synchronous startup call. Once it returns,
 * loading is permanently locked, even if an old input/present caller remains. */
static atomic_uint menu_active,startup_entered,loading_started;
static const unsigned fps_values[]={20,24,30,60};
static const unsigned widths[]={480,640,720,960};
static const char *languages[]={"en","fr","de","es","pt","ru","zh"};
static const char *language_names[]={"English","French","German","Spanish","Portuguese","Russian","Chinese"};
static const unsigned heights[]={272,362,408,544};
static McsmBootOptions current_options;
#define LANGUAGE_MARKER DATA_PATH "assets/runtime/imported-language.bin"
static int pending_language=-1;
static int options_loaded; /* Initialized before any native workers. */
static atomic_int have_options; /* A successful preference save can publish this. */
/* One atomic snapshot prevents mixed FPS/resolution/mod/language writes. The
 * low byte holds options; the upper bits distinguish pending save generations. */
static atomic_uint preference_state, persisted_state;
static atomic_flag save_busy=ATOMIC_FLAG_INIT;
static McsmBootOptions disk_options;
static int disk_options_valid;
static int resolution_saved;
static unsigned saved_resolution;

/* r321: language 7 = Automatic, the Vita's own language, looked up once per
 * start. It is the default; picking a language in Settings fixes that one. */
static int system_language_cache=-1;
static int system_language_missing; /* the game has no texts in the Vita's language */
static unsigned system_language_lookup(void) {
    /* AppUtil can be temporarily unavailable just after initialization.
     * Retry once before choosing English for this process only. */
    int language=-1;
    if(sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG,&language)<0 &&
       sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG,&language)<0)return 0;
    switch(language) {
        case SCE_SYSTEM_PARAM_LANG_ENGLISH_US:
        case SCE_SYSTEM_PARAM_LANG_ENGLISH_GB:return 0;
        case SCE_SYSTEM_PARAM_LANG_FRENCH:return 1;
        case SCE_SYSTEM_PARAM_LANG_GERMAN:return 2;
        case SCE_SYSTEM_PARAM_LANG_SPANISH:return 3;
        case SCE_SYSTEM_PARAM_LANG_PORTUGUESE_PT:
        case SCE_SYSTEM_PARAM_LANG_PORTUGUESE_BR:return 4;
        case SCE_SYSTEM_PARAM_LANG_RUSSIAN:return 5;
        case SCE_SYSTEM_PARAM_LANG_CHINESE_T:
        case SCE_SYSTEM_PARAM_LANG_CHINESE_S:return 6;
        default:system_language_missing=1;return 0; /* English for unsupported game languages. */
    }
}
static unsigned initial_system_language(void) {
    if(system_language_cache<0)system_language_cache=(int)system_language_lookup();
    return (unsigned)system_language_cache;
}
static unsigned effective_language(unsigned language) {
    return language==MCSM_LANGUAGE_AUTO?initial_system_language():language<7?language:0;
}
unsigned mcsm_vita_language(void){return initial_system_language();}
int mcsm_vita_language_missing(void){(void)initial_system_language();return system_language_missing;}

static int load_legacy_options(McsmBootOptions *options) {
    const char *paths[]={OPTIONS,OPTIONS ".new",OPTIONS ".old"};
    for(unsigned i=0;i<3;i++) {
        LegacyBootOptions r;FILE *f=fopen(paths[i],"rb");if(!f)continue;
        int ok=fread(&r,1,sizeof(r),f)==sizeof(r) && fgetc(f)==EOF;fclose(f);
        if(ok && r.magic==0x5343534d && r.version==1 && r.fps<4 && r.resolution<4 && r.language<7 &&
           r.crc==(uint32_t)mz_crc32(0,(const unsigned char *)&r,offsetof(LegacyBootOptions,crc))) {
            *options=(McsmBootOptions){r.magic,3,r.fps,r.resolution,r.language?r.language:MCSM_LANGUAGE_AUTO,1,0};return 1;
        }
    }
    return 0;
}
static int load_resolution(unsigned *resolution) {
    const char *paths[]={DISPLAY_OPTIONS,DISPLAY_OPTIONS ".new",DISPLAY_OPTIONS ".old"};
    for(unsigned i=0;i<3;i++) {
        DisplayOptions r;FILE *f=fopen(paths[i],"rb");if(!f)continue;
        int ok=fread(&r,1,sizeof(r),f)==sizeof(r) && fgetc(f)==EOF;fclose(f);
        if(ok && r.magic==0x3153444d && r.resolution<4 &&
           r.crc==(uint32_t)mz_crc32(0,(const unsigned char *)&r,offsetof(DisplayOptions,crc))) {
            *resolution=r.resolution;return i==0?1:2;
        }
    }
    return 0;
}

int mcsm_language_index(const char *value) {
    /* Other names for a language the game has. "Simple Chinese" is what the
     * game's own scripts and the engine call the set stored as "Chinese". */
    static const struct { const char *name; int index; } aliases[]={
        {"Simple Chinese",6},{"Simple_Chinese",6},{"Simplified Chinese",6},
        {"Traditional Chinese",6},{"Traditional_Chinese",6},{"Brazilian Portuguese",4}};
    if(!value)return -1;
    for(unsigned i=0;i<sizeof(aliases)/sizeof(aliases[0]);i++)
        if(!strcasecmp(value,aliases[i].name))return aliases[i].index;
    for(unsigned i=0;i<7;i++) {
        if(!strcasecmp(value,language_names[i]) ||
           (!strncasecmp(value,languages[i],2) && (!value[2] || value[2]=='_' || value[2]=='-')))return (int)i;
    }
    return -1;
}
static char *trim(char *s) {
    while(isspace((unsigned char)*s))s++;
    char *end=s+strlen(s);
    while(end>s && isspace((unsigned char)end[-1]))*--end=0;
    return s;
}
static int read_text_options(const char *path,McsmBootOptions *options,int language_only,int legacy,int binary_present) {
    FILE *f=fopen(path,"rb");if(!f)return 0;
    McsmBootOptions next=*options;char line[384];int found=0,obsolete=0,legacy_graphics=0;
    while(fgets(line,sizeof(line),f)) {
        if(strstr(line,"Boot menu overrides this file."))obsolete=1;
        if(strstr(line,"# Updated by the boot menu. Edit while the game is closed."))legacy_graphics=1;
        char *s=line;
        if(strlen(s)>=3 && !memcmp(s,"\xef\xbb\xbf",3))s+=3;
        char *comment=strpbrk(s,"#;");if(comment)*comment=0;
        s=trim(s);if(!*s)continue;
        char *equals=strchr(s,'=');char *key=NULL;
        if(equals){*equals=0;key=trim(s);s=trim(equals+1);}
        else if(legacy || !language_only)continue;
        if(language_only) {
            if(key && strcasecmp(key,"language"))continue;
            /* Automatic is a preference, never an eighth engine language. */
            int language=(!strcasecmp(s,"auto") || !strcasecmp(s,"automatic")) ?
                (int)MCSM_LANGUAGE_AUTO : mcsm_language_index(s);
            if(language>=0){next.language=(unsigned)language;found=1;}
        } else if(key && (!strcasecmp(key,"fps_cap") || !strcasecmp(key,"fps"))) {
            unsigned fps;char extra;
            if(sscanf(s,"%u %c",&fps,&extra)==1)for(unsigned i=0;i<4;i++)
                if(fps==fps_values[i]){next.fps=i;found=1;}
        } else if(!resolution_saved && legacy_graphics && key && !strcasecmp(key,"resolution")) {
            /* Carry the r178 generated selection forward once. Current text
             * files only report resolution; the boot menu owns that setting. */
            unsigned w,h;char extra;
            if(sscanf(s,"%u%*[xX]%u %c",&w,&h,&extra)==2)for(unsigned i=0;i<4;i++)
                if(w==widths[i] && h==heights[i]){next.resolution=i;found=1;}
        }
    }
    int ok=!ferror(f);fclose(f);
    /* r174-r177 generated a stale language mirror beneath boot.bin. Migrate
     * that known format once; current editable text always wins thereafter. */
    if(ok && found && !(language_only && obsolete && binary_present))*options=next;
    return ok && found;
}
static int read_setting_options(const char *name,McsmBootOptions *options,int language_only,int legacy,int binary_present) {
    const char *suffixes[]={"",".new",".old"};char path[256];
    for(unsigned location=0;location<2;location++)for(unsigned i=0;i<3;i++) {
        snprintf(path,sizeof(path),DATA_PATH "%s%s%s",location?"":"settings/",name,suffixes[i]);
        if(read_text_options(path,options,language_only,legacy,binary_present))return 1;
    }
    return 0;
}
static int valid_options(const McsmBootOptions *r) {
    return r->magic==0x5343534d && (r->version==2 || r->version==3) && r->fps<4 && r->resolution<4 &&
           r->language<(r->version==2?7u:8u) && r->mods_enabled<2 &&
           r->crc==(uint32_t)mz_crc32(0,(const unsigned char *)r,offsetof(McsmBootOptions,crc));
}
static int load_preferences(McsmBootOptions *options) {
    const char *paths[]={PREFERENCES,PREFERENCES ".new",PREFERENCES ".old"};
    for(unsigned i=0;i<3;i++) {
        McsmBootOptions r;FILE *f=fopen(paths[i],"rb");if(!f)continue;
        int ok=fread(&r,1,sizeof(r),f)==sizeof(r) && fgetc(f)==EOF;fclose(f);
        if(ok && valid_options(&r)) {
            *options=r;disk_options=r;disk_options_valid=i==0;
            /* Version 2 stored English for "never chosen" too: English becomes
             * Automatic, another language stays picked. Written back as 3. */
            if(r.version==2){options->version=3;if(!r.language)options->language=MCSM_LANGUAGE_AUTO;}
            return 1;
        }
    }
    return 0;
}
static unsigned options_bits(const McsmBootOptions *r) {
    /* Keep the old record ABI for migration/rollback, rendering comes from graphics.txt. */
    return 2u | (2u<<2) | (r->language<<4) | (r->mods_enabled<<7);
}
static void options_from_state(McsmBootOptions *r,unsigned state) {
    *r=(McsmBootOptions){0x5343534d,3,2,2,(state>>4)&7,(state>>7)&1,0};
}
static void request_options(unsigned bits,unsigned mask) {
    unsigned old=atomic_load_explicit(&preference_state,memory_order_relaxed);
    for(;;) {
        unsigned next=(old&255u&~mask)|(bits&mask);
        if(next==(old&255u))return;
        next|=(old+256u)&~255u;
        if(atomic_compare_exchange_weak_explicit(&preference_state,&old,next,
                memory_order_release,memory_order_relaxed))return;
    }
}
int mcsm_boot_options_load(McsmBootOptions *options) {
    if(!options)return 0;
    if(!options_loaded) {
        current_options=(McsmBootOptions){0x5343534d,3,2,2,MCSM_LANGUAGE_AUTO,1,0};
        have_options=load_preferences(&current_options);
        if(!have_options) {
            /* Import old selections once. New preferences always win afterward. */
            int binary=load_legacy_options(&current_options);have_options=binary;
            int display=load_resolution(&saved_resolution);
            resolution_saved=display>0;
            if(resolution_saved){current_options.resolution=saved_resolution;have_options=1;}
            have_options|=read_setting_options("graphics.txt",&current_options,0,0,binary);
            int language=read_setting_options("game.txt",&current_options,1,1,binary);
            if(!language)language=read_setting_options("language.txt",&current_options,1,0,binary);
            have_options|=language;
            /* No stored choice: Automatic (the default above) follows the Vita. */
        }
        /* Import a changed language line once. A subsequent SELECT edit wins
         * until the line changes again. Never rewrite a player's comments. */
        McsmBootOptions text=current_options;
        if(read_setting_options("game.txt",&text,1,1,1)) {
            FILE *f=fopen(LANGUAGE_MARKER,"rb");
            int previous=f ? fgetc(f) : -1;
            if(f)fclose(f);
            if(previous!=(int)text.language) {
                if(previous>=0 && previous<=(int)MCSM_LANGUAGE_AUTO)current_options.language=text.language;
                pending_language=(int)text.language;
            }
        }
        current_options.fps=2;current_options.resolution=2;
        unsigned bits=options_bits(&current_options);
        atomic_store_explicit(&preference_state,bits,memory_order_relaxed);
        /* An older record version is rewritten even when nothing else changed. */
        atomic_store_explicit(&persisted_state,disk_options_valid && disk_options.version==3 && disk_options.language==current_options.language?bits:~bits,memory_order_relaxed);
        options_loaded=1;
    }
    options_from_state(options,atomic_load_explicit(&preference_state,memory_order_acquire));
    return have_options;
}
/* r320: the language of the loader's own texts (see ui_text.h). The game
 * language once the options are loaded; before that the system language, which
 * is also what a new installation picks. */
static int ui_preview=-1; /* Settings shows its own texts in the language being picked. */
static unsigned selected_language(void) {
    if(!options_loaded)return initial_system_language();
    return effective_language((atomic_load_explicit(&preference_state,memory_order_acquire)>>4)&7u);
}
unsigned mcsm_ui_language(void) {
    return ui_preview>=0?effective_language((unsigned)ui_preview):selected_language();
}
const char *mcsm_language_code(void) {
    return languages[selected_language()];
}
const char *mcsm_language_name(void) {
    return language_names[selected_language()];
}
const char *mcsm_language_name_at(unsigned language) {
    return language_names[language<7?language:0];
}
const char *mcsm_language_locale(void) {
    static const char *const locales[]={"en_US","fr_FR","de_DE","es_ES","pt_BR","ru_RU","zh_CN"};
    return locales[selected_language()];
}
/* The only persisted user options are this checksummed internal record. Old
 * editable files are migration inputs, never output. Atomic replacement retains
 * the existing interrupted-write recovery contract. */
static int persist_options(void) {
    if(atomic_flag_test_and_set_explicit(&save_busy,memory_order_acquire))return 0;
    unsigned state=atomic_load_explicit(&preference_state,memory_order_acquire);
    if(state==atomic_load_explicit(&persisted_state,memory_order_relaxed)) {
        atomic_flag_clear_explicit(&save_busy,memory_order_release);return 1;
    }
    McsmBootOptions r;options_from_state(&r,state);
    r.crc=(uint32_t)mz_crc32(0,(const unsigned char *)&r,offsetof(McsmBootOptions,crc));
    int ok=disk_options_valid && !memcmp(&r,&disk_options,sizeof(r));
    if(!ok)ok=file_mkpath(PREFERENCES,0777) && file_save_atomic(PREFERENCES,(const uint8_t *)&r,sizeof(r));
    if(ok) {
        disk_options=r;disk_options_valid=1;
        atomic_store_explicit(&have_options,1,memory_order_release);
        /* New requests during IO stay dirty. A later save cannot be overwritten
         * by a stale snapshot: all persistence owns this gate. */
        atomic_store_explicit(&persisted_state,state,memory_order_release);
    }
    atomic_flag_clear_explicit(&save_busy,memory_order_release);
    return ok;
}
int mcsm_boot_options_save(const McsmBootOptions *options) {
    if(!options || options->fps>=4 || options->resolution>=4 || options->language>7 || options->mods_enabled>=2)return 0;
    McsmBootOptions loaded;mcsm_boot_options_load(&loaded);
    request_options(options_bits(options),255u);
    return persist_options();
}
int mcsm_mods_enabled(void) {
    McsmBootOptions options;mcsm_boot_options_load(&options);return options.mods_enabled!=0;
}
int mcsm_game_language_save(unsigned language) {
    if(language>=7)return 0;
    McsmBootOptions loaded;mcsm_boot_options_load(&loaded);
    /* The game setting the language it was given (Automatic included) is not
     * a new choice: keep Automatic following the Vita. */
    if(effective_language(loaded.language)==language)return 1;
    request_options(language<<4,0x70u);
    const uint64_t start=mcsm_perf_begin(PERF_LANGUAGE);
    int ret=persist_options();mcsm_perf_end(PERF_LANGUAGE,start,0);return ret;
}
void mcsm_boot_settings_flush(void) {
    McsmBootOptions loaded;mcsm_boot_options_load(&loaded);
    (void)persist_options();
}
void mcsm_boot_settings_prepare(void) {
    McsmBootOptions options;mcsm_boot_options_load(&options);
    if(!mcsm_boot_options_save(&options)) {
        l_warn("SETTINGS: could not save preferences; legacy files preserved");return;
    }
    if(pending_language>=0) {
        uint8_t lang=(uint8_t)pending_language;
        if(file_save_atomic(LANGUAGE_MARKER,&lang,1))pending_language=-1;
    }
    /* The editable settings directory belongs to the player. Never relocate it. */
}
void mcsm_settings_button(int down) {
    /* SELECT is read directly by the startup owner. Runtime callers cannot
     * queue work, re-arm a watcher, or acquire the startup framebuffer. */
    (void)down;
}
int mcsm_settings_blocks_input(void) {
    return atomic_load_explicit(&menu_active,memory_order_acquire)!=0;
}
/* Only the startup owner calls this. Failed Apply must not publish a
 * pending request that a later background flush could persist. */
static int apply_boot_options(const McsmBootOptions *options) {
    if(!options || options->language>7 || options->mods_enabled>=2)return 0;
    if(atomic_flag_test_and_set_explicit(&save_busy,memory_order_acquire))return 0;
    unsigned old=atomic_load_explicit(&preference_state,memory_order_acquire);
    unsigned bits=options_bits(options);
    unsigned state=(old&~255u)|bits;
    if(bits!=(old&255u))state=((old+256u)&~255u)|bits;
    McsmBootOptions r;options_from_state(&r,state);
    r.crc=(uint32_t)mz_crc32(0,(const unsigned char *)&r,offsetof(McsmBootOptions,crc));
    int ok=disk_options_valid && !memcmp(&r,&disk_options,sizeof(r));
    if(!ok)ok=file_mkpath(PREFERENCES,0777) && file_save_atomic(PREFERENCES,(const uint8_t *)&r,sizeof(r));
    if(ok) {
        McsmBootOptions readback;FILE *f=fopen(PREFERENCES,"rb");
        ok=f && fread(&readback,1,sizeof(readback),f)==sizeof(readback) &&
            fgetc(f)==EOF && !ferror(f) && !memcmp(&readback,&r,sizeof(r));
        if(f && fclose(f)!=0)ok=0;
        /* Do not reboot or publish unverifiable edits. Restore the prior durable
         * record when a post-write readback fails; atomic-save keeps its backup. */
        if(!ok) {
            int restored=disk_options_valid &&
                file_save_atomic(PREFERENCES,(const uint8_t *)&disk_options,sizeof(disk_options));
            if(!restored) {
                /* The card may still contain the unverified draft. Keep the
                 * published options unchanged, but force the next flush to
                 * repair their durable copy after the IO fault clears. XOR a
                 * generation bit so it cannot equal the current snapshot. */
                disk_options_valid=0;
                atomic_store_explicit(&persisted_state,old^256u,memory_order_release);
            }
        }
    }
    if(ok) {
        disk_options=r;disk_options_valid=1;
        atomic_store_explicit(&preference_state,state,memory_order_release);
        atomic_store_explicit(&persisted_state,state,memory_order_release);
        atomic_store_explicit(&have_options,1,memory_order_release);
    }
    atomic_flag_clear_explicit(&save_busy,memory_order_release);return ok;
}

static unsigned menu_buttons(const SceCtrlData *pad) {
    unsigned held=pad->buttons&(SCE_CTRL_UP|SCE_CTRL_DOWN|SCE_CTRL_LEFT|SCE_CTRL_RIGHT|
        SCE_CTRL_CROSS|SCE_CTRL_CIRCLE|SCE_CTRL_START|SCE_CTRL_SELECT|SCE_CTRL_LTRIGGER|SCE_CTRL_RTRIGGER|SCE_CTRL_SQUARE|SCE_CTRL_TRIANGLE);
    if(pad->lx<72)held|=SCE_CTRL_LEFT;
    else if(pad->lx>184)held|=SCE_CTRL_RIGHT;
    if(pad->ly<72)held|=SCE_CTRL_UP;
    else if(pad->ly>184)held|=SCE_CTRL_DOWN;
    return held;
}
/* `edge` is the fresh presses without the stick or key repeat. */
typedef struct { unsigned old,raw,edge;int armed;uint64_t repeat_at; } MenuInput;
static unsigned menu_pressed(MenuInput *input) {
    SceCtrlData pad={0};
    input->edge=0;
    if(sceCtrlPeekBufferPositive(0,&pad,1)<=0)return 0;
    unsigned held=menu_buttons(&pad);
    if(!held)input->armed=1;
    if(input->armed)input->edge=pad.buttons&~input->raw;
    input->raw=pad.buttons;
    unsigned pressed=input->armed?(held&~input->old):0;
    uint64_t now=sceKernelGetSystemTimeWide();
    if(held!=input->old)input->repeat_at=now+350000;
    else if(input->armed && now>=input->repeat_at) {
        pressed=held&(SCE_CTRL_UP|SCE_CTRL_DOWN|SCE_CTRL_LEFT|SCE_CTRL_RIGHT);
        input->repeat_at=now+140000;
    }
    input->old=held;return pressed;
}
static void menu_idle(void) {
    sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
    sceKernelDelayThread(16000);
}
typedef struct {int armed,active,cancelled,id,x,y,last_x,last_y;} MenuTouch;
enum { TOUCH_NONE,TOUCH_TAP,TOUCH_UP,TOUCH_DOWN };
static unsigned menu_touch(MenuTouch *input,int *x,int *y) {
    SceTouchData touch={0};
    if(sceTouchPeek(SCE_TOUCH_PORT_FRONT,&touch,1)<=0) {
        /* A failed sample cannot release/activate a pressed control. */
        input->active=0;input->armed=0;return TOUCH_NONE;
    }
    if(!touch.reportNum) {
        unsigned action=TOUCH_NONE;
        if(input->active && !input->cancelled) {
            int dy=input->last_y-input->y,dx=input->last_x-input->x;
            if(dx>-48 && dx<48 && dy<=-36)action=TOUCH_UP;
            else if(dx>-48 && dx<48 && dy>=36)action=TOUCH_DOWN;
            else if(dx>-16 && dx<16 && dy>-16 && dy<16)action=TOUCH_TAP;
            *x=input->x;*y=input->y;
        }
        input->active=0;input->armed=1;return action;
    }
    if(touch.reportNum!=1) {input->cancelled=1;return TOUCH_NONE;}
    if(!input->armed)return TOUCH_NONE;
    if(!input->active) {
        input->active=1;input->cancelled=0;input->id=touch.report[0].id;
        input->x=touch.report[0].x/2;input->y=touch.report[0].y/2;
    }
    if(touch.report[0].id!=input->id)input->cancelled=1;
    input->last_x=touch.report[0].x/2;input->last_y=touch.report[0].y/2;
    return TOUCH_NONE;
}
/* ★ A DURABLE SAVE CLOSES THE GAME (2026-11-01).
 *
 * Settings are read during startup, and some of them -- the mod set above all --
 * are consumed by work that has ALREADY begun by the time the menu closes.
 * Rather than reason about which of them can still be applied safely part-way
 * through a startup, anything durable ends the process: the next launch reads
 * one consistent record from the first line of main(). Nothing is lost, because
 * the record was committed and verified before this point.
 *
 * Only a DURABLE write triggers it. "Discard & play" changes nothing and
 * continues into the game, and so does opening the menu and backing out. Mod
 * folder switches are durable the moment they are toggled, so they count even
 * if the user never presses Save. */
static void settings_saved_exit(void) {
    /* NOT on a first run. The menu opens before installation, so closing here
     * would make the one-time setup screen appear on the NEXT launch instead of
     * this one -- the user would see it after an apparent crash, and the first
     * run would need two launches. Nothing has been consumed yet at this point,
     * so a first-run save applies cleanly by just carrying on. */
    if (!mcsm_setup_is_complete()) return;
    /* Hold the confirmation only if it is actually on screen. If the
     * framebuffer could not be acquired there is nothing to read, and a silent
     * pause before closing would look exactly like a hang. */
    const uint64_t until=mcsm_setup_draw_saved()?sceKernelGetSystemTimeWide()+1500000u:0;
    while(sceKernelGetSystemTimeWide()<until) {
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
        sceKernelDelayThread(50000);
    }
    mcsm_setup_screen_close();
    sceKernelExitProcess(0);
}

/* ☠ A TAP USED TO CHANGE A VALUE FROM ANYWHERE ON THE CARD. The General page
 * treated its whole 120..252 card as one band split at x<592, so tapping the
 * "Game language" heading -- or any blank pixel beside it -- changed the
 * language, and which way depended on which half of the card was hit. Hit what
 * was actually drawn instead: the two arrow buttons, and the value box between
 * them (which advances, exactly as tapping a mod row toggles it). Anything else
 * selects the row without changing it. */
static unsigned arrow_from_x(int x) {
    if(x>=MCSM_UI_ARROW_L && x<MCSM_UI_ARROW_L+MCSM_UI_ARROW_W)return SCE_CTRL_LEFT;
    if(x>=MCSM_UI_ARROW_R && x<MCSM_UI_ARROW_R+MCSM_UI_ARROW_W)return SCE_CTRL_RIGHT;
    if(x>=MCSM_UI_VALUE_X && x<MCSM_UI_VALUE_X+MCSM_UI_VALUE_W)return SCE_CTRL_RIGHT;
    return 0;
}
static int in_row(int y,int top) { return y>=top && y<top+MCSM_UI_ROW_H; }

/* A General draft is committed only by Save. Folder switches are durable
 * immediately and say so in the Mods section. No loaded resources exist here. */
static int controls_same(const McsmControls *a,const McsmControls *b) {
    return !memcmp(a,b,sizeof(*a));
}
/* One step through the actions, in the picker's order. */
static unsigned choice_index(unsigned action) {
    const unsigned count=mcsm_binding_choice_count();
    for(unsigned i=0;i<count;i++)if(mcsm_binding_choice(i)==action)return i;
    return 0;
}
/* Changes one Controls row. `delta` is -1 or 1, `enter` a press rather than a
 * direction. Returns the line to show, or NULL when the row has nothing to change. */
static const char *change_control(McsmControls *c,unsigned row,int delta,int enter) {
    if(row==MCSM_CTRL_ROW_LAYOUT) {
        /* A custom layout is not in the list, so the first press lands on an end of it. */
        const unsigned now=mcsm_bindings_match(c);
        mcsm_bindings_preset(now>=MCSM_LAYOUT_COUNT?(delta>0?0u:MCSM_LAYOUT_COUNT-1u):
            (unsigned)((int)(now+MCSM_LAYOUT_COUNT)+delta)%MCSM_LAYOUT_COUNT,c);
    } else if(row==MCSM_CTRL_ROW_CONFIRM) {
        mcsm_bindings_set_confirm(c,mcsm_bindings_confirm(c)!=1);
    } else if(row==MCSM_CTRL_ROW_REAR) {
        c->back_touch=enter?!c->back_touch:delta>0;
    } else if(row==MCSM_CTRL_ROW_STICKS) {
        c->swap_sticks=enter?!c->swap_sticks:delta>0;
    } else if(row<MCSM_CTRL_ROW_RESET) {
        unsigned char *action=&c->actions[row-MCSM_CTRL_ROW_SOURCE];
        const unsigned count=mcsm_binding_choice_count();
        *action=(unsigned char)mcsm_binding_choice((unsigned)((int)(choice_index(*action)+count)+delta)%count);
    } else if(row==MCSM_CTRL_ROW_RESET && enter) {
        mcsm_bindings_defaults(c);return "Back to default. Not saved yet.";
    } else return NULL;
    return "Not saved yet. Press START when you are done.";
}
/* Which Controls row a button or rear-touch corner belongs to, or -1. */
static int pressed_source(const MenuInput *input) {
    static const struct { unsigned mask,source; } map[]={
        {SCE_CTRL_CROSS,MCSM_SRC_CROSS},{SCE_CTRL_CIRCLE,MCSM_SRC_CIRCLE},
        {SCE_CTRL_SQUARE,MCSM_SRC_SQUARE},{SCE_CTRL_TRIANGLE,MCSM_SRC_TRIANGLE},
        {SCE_CTRL_LTRIGGER,MCSM_SRC_L},{SCE_CTRL_RTRIGGER,MCSM_SRC_R},
        {SCE_CTRL_START,MCSM_SRC_START},{SCE_CTRL_SELECT,MCSM_SRC_SELECT},
        {SCE_CTRL_UP,MCSM_SRC_DPAD_UP},{SCE_CTRL_DOWN,MCSM_SRC_DPAD_DOWN},
        {SCE_CTRL_LEFT,MCSM_SRC_DPAD_LEFT},{SCE_CTRL_RIGHT,MCSM_SRC_DPAD_RIGHT}};
    for(unsigned i=0;i<sizeof(map)/sizeof(map[0]);i++)if(input->edge&map[i].mask)return (int)map[i].source;
    SceTouchData back={0};
    if(sceTouchPeek(SCE_TOUCH_PORT_BACK,&back,1)>0 && back.reportNum==1)
        return MCSM_SRC_BACK_UL+(back.report[0].x>=960?1:0)+(back.report[0].y>=544?2:0);
    return -1;
}
enum { TAB_GENERAL,TAB_CONTROLS,TAB_MODS,TAB_PLUGINS };
enum { MENU_MODS=128 };
typedef struct {
    McsmBootOptions options,options_saved;
    McsmControls ctrl,ctrl_saved;
    unsigned tab,row[MCSM_UI_TABS],start[MCSM_UI_TABS];
    int saved;                 /* something durable changed: leaving closes the game */
    int leave_warned,missing_warned;
    int picking;unsigned pick,pick_start;
    uint64_t finding;          /* deadline while waiting for a button to find */
    unsigned count;int catalog_loaded;
    McsmModRow list[MENU_MODS];
    McsmPluginRow plugins[MCSM_PLUGIN_ROWS];unsigned plugin_count;
    const char *status;
} Menu;
/* Language order on the page: Automatic, then English ... Chinese. */
static unsigned language_step(unsigned language,int delta) {
    const unsigned at=language==MCSM_LANGUAGE_AUTO?0u:language+1u;
    const unsigned next=(at+(delta<0?7u:1u))%8u;
    return next?next-1u:MCSM_LANGUAGE_AUTO;
}
static int menu_dirty(const Menu *m) {
    return m->options.language!=m->options_saved.language || m->options.mods_enabled!=m->options_saved.mods_enabled ||
        !controls_same(&m->ctrl,&m->ctrl_saved);
}
static unsigned menu_rows(const Menu *m) {
    return m->tab==TAB_GENERAL?3u:m->tab==TAB_CONTROLS?MCSM_CTRL_ROWS:m->tab==TAB_PLUGINS?m->plugin_count:m->count+2u;
}
static void menu_list_mods(Menu *m) {
    mcsm_mods_inspect();
    m->count=mcsm_mod_count();if(m->count>MENU_MODS)m->count=MENU_MODS;
    for(unsigned i=0;i<m->count;i++)
        m->list[i]=(McsmModRow){mcsm_mod_title(i),mcsm_mod_description(i),mcsm_mod_detail(i),mcsm_mod_problem(i),mcsm_mod_enabled(i)};
    if(m->row[TAB_MODS]>m->count+1)m->row[TAB_MODS]=m->count+1;
}
static int menu_draw(Menu *m) {
    const int dirty=menu_dirty(m);
    const unsigned row=m->row[m->tab];
    if(m->picking) {
        const unsigned source=m->row[TAB_CONTROLS]-MCSM_CTRL_ROW_SOURCE;
        m->pick_start=mcsm_ui_scroll(m->pick_start,m->pick,mcsm_binding_choice_count());
        return mcsm_setup_draw_picker(source,m->pick,m->pick_start,m->ctrl.actions[source],dirty,"");
    }
    if(m->tab==TAB_GENERAL)return mcsm_setup_draw_options(row,m->options.language,m->options.mods_enabled,dirty,m->status);
    if(m->tab==TAB_PLUGINS)return mcsm_setup_draw_plugins(row,m->plugin_count,m->plugins,dirty,m->status);
    const unsigned start=m->start[m->tab]=mcsm_ui_scroll(m->start[m->tab],row,menu_rows(m));
    return m->tab==TAB_CONTROLS?mcsm_setup_draw_controls(row,start,&m->ctrl,dirty,m->status):
        mcsm_setup_draw_mods(row,start,m->count,m->list,m->options.mods_enabled,dirty,m->status);
}
/* Saves every page at once. Returns 0 while the menu must stay open. */
static int menu_save(Menu *m) {
    const unsigned missing=mcsm_bindings_missing(&m->ctrl);
    if(missing!=MCSM_ACT_NONE && !m->missing_warned && !controls_same(&m->ctrl,&m->ctrl_saved)) {
        static char line[192];
        snprintf(line,sizeof(line),mcsm_tr("Nothing does \"%s\". Save again to keep it."),mcsm_tr(mcsm_binding_action_name(missing)));
        m->status=line;m->missing_warned=1;return 0;
    }
    if(!controls_same(&m->ctrl,&m->ctrl_saved)) {
        if(!mcsm_bindings_save(&m->ctrl)) {
            m->status="Could not save the controls. Check free space and retry.";return 0;
        }
        m->ctrl_saved=m->ctrl;m->saved=1;
    }
    if(apply_boot_options(&m->options))return 1;
    m->status="Could not save and verify. Please retry.";return 0;
}
/* A mod switch or a new order is stored at once. */
static void menu_mod(Menu *m,unsigned pressed,int delta) {
    const unsigned row=m->row[TAB_MODS];
    if(!row) {
        if(delta)m->options.mods_enabled=(pressed&SCE_CTRL_LEFT)?0:(pressed&SCE_CTRL_RIGHT)?1:!m->options.mods_enabled;
        return;
    }
    if(row>m->count)return;
    const unsigned i=row-1;
    const int move=(pressed&SCE_CTRL_SQUARE)?-1:(pressed&SCE_CTRL_TRIANGLE)?1:0;
    if(move) {
        if((move<0 && !i) || (move>0 && i+1>=m->count))return;
        if(!mcsm_mod_move(i,move)){m->status="Could not save the order. Check free space and retry.";return;}
        m->row[TAB_MODS]=(unsigned)((int)row+move);
    } else if(delta) {
        const int next=(pressed&SCE_CTRL_LEFT)?0:(pressed&SCE_CTRL_RIGHT)?1:!m->list[i].enabled;
        if(next==m->list[i].enabled)return;
        if(!mcsm_mod_set_enabled(i,next)){m->status="Could not save mod. Check free space and retry.";return;}
    } else return;
    m->saved=1;m->status="Saved. The game closes when you leave these settings.";
    menu_list_mods(m);
}
/* A tap becomes the same button press the pad would send. Selecting a row and
 * changing it are separate, so browsing never rebinds or enables by accident. */
static unsigned menu_tap(Menu *m,int x,int y) {
    if(x>=16 && x<208 && y>=MCSM_UI_TAB_TOP && y<MCSM_UI_TAB_TOP+MCSM_UI_TAB_STEP*MCSM_UI_TABS) {
        m->picking=0;m->tab=(unsigned)(y-MCSM_UI_TAB_TOP)/MCSM_UI_TAB_STEP;return 0;
    }
    if(x<248 || x>=936)return 0;
    if(m->tab==TAB_GENERAL) {
        unsigned *row=&m->row[TAB_GENERAL];
        if(in_row(y,MCSM_UI_OPT_ROW_Y)){*row=0;return arrow_from_x(x);}
        if(in_row(y,MCSM_UI_SAVE_Y)){*row=1;return SCE_CTRL_CROSS;}
        if(in_row(y,MCSM_UI_CANCEL_Y)){*row=2;return SCE_CTRL_CROSS;}
        return 0;
    }
    if(y<MCSM_UI_LIST_TOP || y>=MCSM_UI_LIST_TOP+MCSM_UI_LIST_ROWS*MCSM_UI_LIST_STEP)return 0;
    const unsigned line=(unsigned)(y-MCSM_UI_LIST_TOP)/MCSM_UI_LIST_STEP;
    if(m->picking) {
        if(m->pick_start+line>=mcsm_binding_choice_count())return 0;
        m->pick=m->pick_start+line;return SCE_CTRL_CROSS;
    }
    const unsigned next=m->start[m->tab]+line;
    if(next>=menu_rows(m))return 0;
    const int again=next==m->row[m->tab];
    m->row[m->tab]=next;
    return again || x>=(m->tab==TAB_CONTROLS?MCSM_UI_CTRL_VALUE_X:MCSM_UI_MOD_TOGGLE_X)?SCE_CTRL_CROSS:0;
}
static void move_row(unsigned *row,unsigned rows,int by) {
    const int next=(int)*row+by;
    *row=next<0?0:next>=(int)rows?rows-1:(unsigned)next;
}
/* ☠ CROSS ON A BUTTON ROW OPENS THE PICKER ONLY FROM THE PAD OR A VALUE TAP, and
 * the control it edits is the row, never the button that was pressed. "Find a
 * button" is the one place where the pressed button itself is the answer. */
static void show_menu_loop(int mods_failed) {
    static Menu menu;Menu *m=&menu;
    memset(m,0,sizeof(*m));
    mcsm_boot_options_load(&m->options);m->options_saved=m->options;
    mcsm_bindings_get(&m->ctrl);m->ctrl_saved=m->ctrl;
    m->status="Welcome. Nothing changes until you save.";
    if(mods_failed)m->tab=TAB_MODS;
    sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK,1);
    MenuInput input={.old=~0u,.raw=~0u};MenuTouch touch={0};
    static const char mods_hint[]="Mod switches are saved at once.";
    unsigned shown=m->tab,catalog_language=0;
    for(int redraw=1;;) {
        /* A message belongs to the page it appeared on. */
        if(m->tab!=shown) {
            shown=m->tab;
            m->status=shown==TAB_MODS?mods_hint:menu_dirty(m)?"Not saved yet. Press START when you are done.":"";
            /* Checked every time the page opens: a plugin may have just been added. */
            if(shown==TAB_PLUGINS) {
                m->plugin_count=mcsm_plugins_inspect(m->plugins);
                if(m->row[TAB_PLUGINS]>=m->plugin_count)m->row[TAB_PLUGINS]=0;
                m->status=mcsm_plugins_summary(m->plugins,m->plugin_count);
            }
        }
        if(m->tab==TAB_MODS && !m->catalog_loaded) {
            mcsm_mods_settings_prepare();
            m->status=*mcsm_mods_notice()?mcsm_mods_notice():mods_hint;
            if(mods_failed)m->status="Could not start the game twice. Try turning a mod off.";
            if(!mcsm_mods_catalog_refresh())m->status="Could not read mod folders. Restart to retry.";
            menu_list_mods(m);m->catalog_loaded=1;catalog_language=mcsm_ui_language();
            redraw=1;
        } else if(m->tab==TAB_MODS && redraw && catalog_language!=mcsm_ui_language()) {
            /* Refresh the display strings without running mod installation again. */
            menu_list_mods(m);catalog_language=mcsm_ui_language();
        }
        if(redraw)redraw=!menu_draw(m);
        unsigned pressed=menu_pressed(&input);
        if(m->finding) {
            const int source=pressed_source(&input);
            if(source<0 && sceKernelGetSystemTimeWide()<m->finding){menu_idle();continue;}
            m->finding=0;redraw=1;m->status="";
            /* Wait for that button to come up before it means anything else. */
            input.armed=0;touch.armed=0;touch.active=0;
            if(source>=0)m->row[TAB_CONTROLS]=MCSM_CTRL_ROW_SOURCE+(unsigned)source;
            continue;
        }
        int x=0,y=0;const unsigned gesture=menu_touch(&touch,&x,&y),tab=m->tab;
        if(gesture==TOUCH_TAP) {
            pressed|=menu_tap(m,x,y);redraw=1;
            if(m->tab!=tab)continue;
        } else if(gesture && m->tab!=TAB_GENERAL && x>=248 && y>=120 && y<372) {
            const int by=gesture==TOUCH_UP?3:-3;
            if(m->picking)move_row(&m->pick,mcsm_binding_choice_count(),by);
            else move_row(&m->row[m->tab],menu_rows(m),by);
            redraw=1;
        }
        if(!pressed){menu_idle();continue;}
        redraw=1;
        const int vertical=(pressed&SCE_CTRL_DOWN)?1:(pressed&SCE_CTRL_UP)?-1:0;
        const int enter=!vertical && (pressed&SCE_CTRL_CROSS);
        const int delta=vertical?0:(pressed&SCE_CTRL_LEFT)?-1:(pressed&(SCE_CTRL_RIGHT|SCE_CTRL_CROSS))?1:0;
        if(m->picking) {
            if(vertical)move_row(&m->pick,mcsm_binding_choice_count(),vertical);
            if(enter) {
                m->ctrl.actions[m->row[TAB_CONTROLS]-MCSM_CTRL_ROW_SOURCE]=(unsigned char)mcsm_binding_choice(m->pick);
                m->missing_warned=m->leave_warned=0;
                m->status=menu_dirty(m)?"Not saved yet. Press START when you are done.":"";
            }
            if(enter || (pressed&(SCE_CTRL_CIRCLE|SCE_CTRL_SELECT)))m->picking=0;
            continue;
        }
        unsigned *row=&m->row[m->tab];
        if(pressed&(SCE_CTRL_SELECT|SCE_CTRL_CIRCLE)) {
            if(m->tab!=TAB_GENERAL){m->tab=TAB_GENERAL;continue;}
            if(menu_dirty(m) && !m->leave_warned) {
                m->leave_warned=1;m->status="You have unsaved changes. Press again to discard them.";continue;
            }
            if(m->saved)settings_saved_exit();
            return;
        }
        if(pressed&(SCE_CTRL_LTRIGGER|SCE_CTRL_RTRIGGER)) {
            if((pressed&SCE_CTRL_LTRIGGER) && m->tab)m->tab--;
            else if((pressed&SCE_CTRL_RTRIGGER) && m->tab<MCSM_UI_TABS-1u)m->tab++;
            continue;
        }
        m->leave_warned=0;
        int save=(pressed&SCE_CTRL_START)!=0,play=0;
        if(vertical) {
            if(m->tab==TAB_GENERAL)*row=(*row+3u+(unsigned)vertical)%3u;
            else move_row(row,menu_rows(m),vertical);
        } else if(m->tab==TAB_GENERAL) {
            if(delta && !*row) {
                m->options.language=language_step(m->options.language,delta);
                ui_preview=(int)m->options.language;
                m->status=menu_dirty(m)?"Not saved yet. Press START when you are done.":"";
            }
            save|=enter && *row==1;play=enter && *row==2;
        } else if(m->tab==TAB_CONTROLS) {
            const int source=(int)*row-(int)MCSM_CTRL_ROW_SOURCE,button=source>=0 && *row<MCSM_CTRL_ROW_RESET;
            save|=enter && *row==MCSM_CTRL_ROW_SAVE;play=enter && *row==MCSM_CTRL_ROW_DISCARD;
            if(pressed&SCE_CTRL_TRIANGLE) {
                m->finding=sceKernelGetSystemTimeWide()+5000000u;m->status="Press the button you want to find.";
            } else if(button && enter) {
                m->picking=1;m->pick=choice_index(m->ctrl.actions[source]);m->pick_start=0;
            } else if(delta || (button && (pressed&SCE_CTRL_SQUARE))) {
                const char *said;
                if(pressed&SCE_CTRL_SQUARE) {
                    McsmControls shipped;mcsm_bindings_defaults(&shipped);
                    m->ctrl.actions[source]=shipped.actions[source];said="Back to its default. Not saved yet.";
                } else said=change_control(&m->ctrl,*row,delta,enter);
                if(said){m->missing_warned=0;m->status=menu_dirty(m)?said:"";}
            }
        } else if(m->tab==TAB_MODS) {
            save|=enter && *row==m->count+1;
            if(!save)menu_mod(m,pressed,delta);
        }
        if(play){if(m->saved)settings_saved_exit();return;}
        if(save && menu_save(m)){settings_saved_exit();return;}
    }
}
static void show_menu(int mods_failed) {
    ui_preview=-1;show_menu_loop(mods_failed);ui_preview=-1;
}
/* The LiveArea's Settings button starts the game with this argument. The same
 * event reaches a game that is already running, see mcsm_settings_livearea_poll. */
static int restarted_for_settings;
void mcsm_boot_settings_args(int argc,char *const argv[]) {
    for(int i=0;i<argc;i++)if(argv && argv[i] && !strcmp(argv[i],"-config"))restarted_for_settings=1;
}
static int livearea_wants_settings(void) {
    SceAppUtilAppEventParam event;memset(&event,0,sizeof(event));
    if(sceAppUtilReceiveAppEvent(&event)<0 || event.type!=0x05)return 0;
    char target[2048]={0};
    return sceAppUtilAppEventParseLiveArea(&event,target)>=0 && strstr(target,"-config")!=NULL;
}
static void restart_into_settings(void) {
    char *const argv[]={"-config",NULL};
    const int rc=sceAppMgrLoadExec("app0:/eboot.bin",argv,NULL);
    l_warn("SETTINGS: restart failed: 0x%08X",(unsigned)rc);
}
/* Settings are read while the game starts, so a running game has to restart to
 * open them. Ask first: that loses everything after the last save point. */
void mcsm_settings_livearea_poll(void) {
    if(!livearea_wants_settings())return;
    l_info("SETTINGS: opened from the LiveArea while the game is running");
    mcsm_ask(mcsm_tr("Settings open before the game starts.\n\n"
             "Restart the game and open Settings?\n"
             "Anything after your last save point is lost."),restart_into_settings);
}
void mcsm_boot_settings_start(void) {
    /* This call precedes data installation, module loading and worker startup.
     * It is the only path into settings, and it can run once per process. */
    if(atomic_exchange_explicit(&startup_entered,1,memory_order_acq_rel) ||
       atomic_load_explicit(&loading_started,memory_order_acquire))return;
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT,1);
    McsmBootOptions options;mcsm_boot_options_load(&options);
    /* Resolve on the startup thread after AppUtil init, even on a silent
     * launch. Keep the saved choice Automatic so the next boot follows Vita. */
    if(options.language==MCSM_LANGUAGE_AUTO)(void)initial_system_language();
    if(!mcsm_setup_is_complete() && !disk_options_valid)(void)persist_options();
    /* Normal startup never acquires scanout. Only SELECT or actual first-run
     * installation progress can display the loader's UI. */
    /* Brief automatic boot window; no launcher or confirmation on normal boots.
     * Holding SELECT while launching also works. No worker has started yet. */
    const uint64_t until=sceKernelGetSystemTimeWide()+800000u;
    unsigned held=0;
    const int mods_failed=mcsm_mods_enabled() && mcsm_mods_failed_starts()>=2;
    if(mods_failed)mcsm_mods_started();   /* offered once, not on every start after */
    if(livearea_wants_settings() || restarted_for_settings || mods_failed) {
        atomic_store_explicit(&menu_active,1,memory_order_release);
        show_menu(mods_failed);
    } else do {
        SceCtrlData pad={0};
        if(sceCtrlPeekBufferPositive(0,&pad,1)>0) {
            held=pad.buttons;
            if(held&SCE_CTRL_SELECT) {
                atomic_store_explicit(&menu_active,1,memory_order_release);
                show_menu(0);
                break;
            }
        }
        menu_idle();
    } while(sceKernelGetSystemTimeWide()<until);
    controls_latch_boot_buttons(held|SCE_CTRL_SELECT|SCE_CTRL_START|SCE_CTRL_CROSS|SCE_CTRL_CIRCLE);
    controls_latch_boot_touch();
    /* Lock before handing scanout to loading or returning to installation. None of the
     * compatibility callbacks can clear this latch or open a render-time menu. */
    atomic_store_explicit(&loading_started,1,memory_order_release);
    atomic_store_explicit(&menu_active,0,memory_order_release);
    mcsm_setup_screen_close();
}
void mcsm_boot_settings_check(void) {
    /* Compatibility only. Setup progress and installers never open settings. */
}
void mcsm_boot_settings_finish(void) {
    atomic_store_explicit(&loading_started,1,memory_order_release);
}
int mcsm_settings_present(void) {
    /* Kept for older render callers. Settings never own gameplay scanout. */
    return 0;
}
