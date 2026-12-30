/* Setup progress and setup errors in the Vita's own message dialog.
 *
 * Before the renderer starts nothing owns GXM, so this file brings up the
 * smallest GXM a common dialog needs: two display buffers, a depth buffer and a
 * display queue. No context, no shaders. Behind the dialog sits the LiveArea
 * picture (app0:setup/background.bin, made from sce_sys/pic0.png), dimmed.
 *
 * One thread owns GXM and the dialog from start to end. The game's setup code
 * runs on the main thread and only posts text and a percentage, so the dialog
 * keeps animating while the main thread hashes an 800 MB OBB.
 *
 * mcsm_sysdlg_close() must run before the renderer calls sceGxmInitialize;
 * game_data.c closes the setup screen at the end of preparation, well before. */
#include "utils/system_dialog.h"
#include "utils/logger.h"
#include <psp2/common_dialog.h>
#include <psp2/apputil.h>
#include <psp2/system_param.h>
#include <psp2/message_dialog.h>
#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 960
#define H 544
#define COLOR_BYTES (W * H * 4)
#define COLOR_BLOCK (4u * 1024u * 1024u)          /* two buffers, CDRAM granularity */
#define DEPTH_BLOCK ((COLOR_BYTES + 0xfffu) & ~0xfffu)
#define BACKGROUND "app0:setup/background.bin"
#define TEXT_CAP 512

enum { MODE_NONE, MODE_PROGRESS, MODE_MESSAGE };
enum { START_NO, START_RUNNING, START_READY, START_FAILED };

static SceUID thread = -1;
static SceKernelLwMutexWork lock;
static int lock_made;
static volatile int start_state = START_NO, quit, message_done;
static volatile int want_mode, want_percent;
static volatile unsigned want_seq;
static char want_text[TEXT_CAP];

typedef struct { void *address; } DisplayData;
static void on_display(const void *data) {
    const DisplayData *d = data;
    SceDisplayFrameBuf fb = { sizeof(fb), d->address, W, SCE_DISPLAY_PIXELFORMAT_A8B8G8R8, W, H };
    sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
    sceDisplayWaitVblankStart();
}

/* ---- the dialog thread's own state --------------------------------------- */
static SceUID color_block = -1, depth_block = -1;
static uint8_t *color, *depth;
static SceGxmSyncObject *sync[2];
static uint32_t *backdrop;
static int front, gxm_up;

static void load_backdrop(void) {
    backdrop = malloc(COLOR_BYTES);
    if (!backdrop) return;
    uint8_t *raw = malloc(8 + 1024 + W * H);
    FILE *f = raw ? fopen(BACKGROUND, "rb") : NULL;
#ifdef DEBUG_SOLOADER
    /* Device tests swap only the eboot; the test copy sits in the data folder. */
    if (raw && !f) f = fopen("ux0:data/mcsm/logging/stage_setup/background.bin", "rb");
#endif
    int ok = f && fread(raw, 1, 8 + 1024 + W * H, f) == 8 + 1024 + W * H && !memcmp(raw, "MCSMBG1", 8);
    if (f) fclose(f);
    if (ok) {
        const uint32_t *palette = (const uint32_t *)(raw + 8);
        const uint8_t *index = raw + 8 + 1024;
        for (unsigned i = 0; i < W * H; ++i) backdrop[i] = palette[index[i]];
    } else {
        for (unsigned i = 0; i < W * H; ++i) backdrop[i] = 0xff1a1c1du;
    }
    free(raw);
}

static int gxm_start(void) {
    SceGxmInitializeParams p;
    memset(&p, 0, sizeof(p));
    p.displayQueueMaxPendingCount = 2;
    p.displayQueueCallback = on_display;
    p.displayQueueCallbackDataSize = sizeof(DisplayData);
    p.parameterBufferSize = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;
    if (sceGxmInitialize(&p) < 0) return 0;   /* the renderer already owns GXM */
    gxm_up = 1;
    /* Without this the dialog takes Circle as Enter, whatever the console says
     * (device 2026-12-16: Cross only moved the focus). main() set up AppUtil. */
    SceCommonDialogConfigParam config;
    sceCommonDialogConfigParamInit(&config);
    int value;
    if (sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, &value) >= 0) config.language = (SceSystemParamLang)value;
    if (sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_ENTER_BUTTON, &value) >= 0)
        config.enterButtonAssign = (SceSystemParamEnterButtonAssign)value;
    sceCommonDialogSetConfigParam(&config);
    color_block = sceKernelAllocMemBlock("mcsm_dialog", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, COLOR_BLOCK, NULL);
    depth_block = sceKernelAllocMemBlock("mcsm_dialog_z", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, DEPTH_BLOCK, NULL);
    if (color_block < 0 || depth_block < 0 ||
        sceKernelGetMemBlockBase(color_block, (void **)&color) < 0 ||
        sceKernelGetMemBlockBase(depth_block, (void **)&depth) < 0 ||
        sceGxmMapMemory(color, COLOR_BLOCK, SCE_GXM_MEMORY_ATTRIB_RW) < 0) { color = NULL; return 0; }
    if (sceGxmMapMemory(depth, DEPTH_BLOCK, SCE_GXM_MEMORY_ATTRIB_RW) < 0) { depth = NULL; return 0; }
    for (int i = 0; i < 2; ++i) if (sceGxmSyncObjectCreate(&sync[i]) < 0) return 0;
    return 1;
}
static void gxm_stop(void) {
    if (gxm_up) sceGxmDisplayQueueFinish();
    /* Black panel, then nothing of ours is scanned out any more. */
    sceDisplaySetFrameBuf(NULL, SCE_DISPLAY_SETBUF_NEXTFRAME);
    sceDisplayWaitVblankStart(); sceDisplayWaitVblankStart();
    for (int i = 0; i < 2; ++i) if (sync[i]) { sceGxmSyncObjectDestroy(sync[i]); sync[i] = NULL; }
    if (color) { sceGxmUnmapMemory(color); color = NULL; }
    if (depth) { sceGxmUnmapMemory(depth); depth = NULL; }
    if (color_block >= 0) { sceKernelFreeMemBlock(color_block); color_block = -1; }
    if (depth_block >= 0) { sceKernelFreeMemBlock(depth_block); depth_block = -1; }
    if (gxm_up) { sceGxmTerminate(); gxm_up = 0; }
    free(backdrop); backdrop = NULL;
}
static void frame(void) {
    const int back = front ^ 1;
    uint8_t *target = color + (size_t)back * (COLOR_BLOCK / 2);
    /* The buffer was on screen one flip ago; wait until it is not. */
    sceGxmDisplayQueueFinish();
    if (backdrop) memcpy(target, backdrop, COLOR_BYTES);
    SceCommonDialogUpdateParam u;
    memset(&u, 0, sizeof(u));
    u.renderTarget.colorFormat = SCE_GXM_COLOR_FORMAT_A8B8G8R8;
    u.renderTarget.surfaceType = SCE_GXM_COLOR_SURFACE_LINEAR;
    u.renderTarget.width = W;
    u.renderTarget.height = H;
    u.renderTarget.strideInPixels = W;
    u.renderTarget.colorSurfaceData = target;
    u.renderTarget.depthSurfaceData = depth;
    u.displaySyncObject = sync[back];
    sceCommonDialogUpdate(&u);
    DisplayData d = { target };
    sceGxmDisplayQueueAddEntry(sync[front], sync[back], &d);
    front = back;
}

static void dialog_end(int *mode) {
    if (*mode == MODE_NONE) return;
    if (sceMsgDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_RUNNING) sceMsgDialogClose();
    for (int n = 0; n < 120 && sceMsgDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_RUNNING; ++n) frame();
    sceMsgDialogTerm();
    *mode = MODE_NONE;
}
static int dialog_begin(int mode, const char *text) {
    SceMsgDialogParam param;
    sceMsgDialogParamInit(&param);
    SceMsgDialogProgressBarParam bar;
    SceMsgDialogUserMessageParam user;
    memset(&bar, 0, sizeof(bar));
    memset(&user, 0, sizeof(user));
    if (mode == MODE_PROGRESS) {
        param.mode = SCE_MSG_DIALOG_MODE_PROGRESS_BAR;
        bar.barType = SCE_MSG_DIALOG_PROGRESSBAR_TYPE_PERCENTAGE;
        bar.msg = (const SceChar8 *)text;
        param.progBarParam = &bar;
    } else {
        param.mode = SCE_MSG_DIALOG_MODE_USER_MSG;
        user.buttonType = SCE_MSG_DIALOG_BUTTON_TYPE_OK;
        user.msg = (SceChar8 *)text;
        param.userMsgParam = &user;
    }
    return sceMsgDialogInit(&param) >= 0;
}

static int dialog_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    load_backdrop();
    if (!gxm_start()) {
        gxm_stop();
        start_state = START_FAILED;
        return 0;
    }
    start_state = START_READY;
    int mode = MODE_NONE, percent = -1;
    unsigned seq = 0;
    char text[TEXT_CAP];
    while (!quit) {
        sceKernelLockLwMutex(&lock, 1, NULL);
        const int want = want_mode, wanted_percent = want_percent;
        const unsigned wanted_seq = want_seq;
        if (wanted_seq != seq) memcpy(text, want_text, sizeof(text));
        sceKernelUnlockLwMutex(&lock, 1);
        if (want != mode && !(mode == MODE_NONE && want == MODE_MESSAGE && message_done)) {
            dialog_end(&mode);
            if (want != MODE_NONE && dialog_begin(want, text)) { mode = want; percent = -1; seq = wanted_seq; }
            else if (want == MODE_MESSAGE) message_done = 1;    /* could not show: do not hang */
        }
        if (mode == MODE_PROGRESS) {
            if (wanted_seq != seq) {
                sceMsgDialogProgressBarSetMsg(SCE_MSG_DIALOG_PROGRESSBAR_TARGET_BAR_DEFAULT, (const SceChar8 *)text);
                seq = wanted_seq;
            }
            if (wanted_percent >= 0 && wanted_percent != percent) {
                percent = wanted_percent;
                sceMsgDialogProgressBarSetValue(SCE_MSG_DIALOG_PROGRESSBAR_TARGET_BAR_DEFAULT, (SceUInt32)percent);
            }
        } else if (mode == MODE_MESSAGE && sceMsgDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_FINISHED) {
            sceMsgDialogTerm();
            mode = MODE_NONE;
            message_done = 1;
        }
        frame();
    }
    dialog_end(&mode);
    gxm_stop();
    return 0;
}

/* Returns 1 once the thread owns a working dialog surface. */
static int ensure_started(void) {
    if (start_state == START_READY) return 1;
    if (start_state == START_FAILED) return 0;
    if (start_state == START_NO) {
        if (!lock_made) lock_made = sceKernelCreateLwMutex(&lock, "mcsm_dialog", 0, 0, NULL) >= 0;
        if (!lock_made) { start_state = START_FAILED; return 0; }
        quit = 0;
        start_state = START_RUNNING;
        /* Above the main thread, which is busy reading and hashing during setup. */
        thread = sceKernelCreateThread("mcsm_dialog", dialog_thread, 0x40, 256 * 1024, 0, 0, NULL);
        if (thread < 0 || sceKernelStartThread(thread, 0, NULL) < 0) {
            if (thread >= 0) sceKernelDeleteThread(thread);
            thread = -1;
            start_state = START_FAILED;
            return 0;
        }
    }
    for (int n = 0; n < 3000 && start_state == START_RUNNING; ++n) sceKernelDelayThread(1000);
    if (start_state != START_READY) {
        quit = 1; /* it may only be slow: then it ends as soon as it is ready */
        if (thread >= 0) { sceKernelWaitThreadEnd(thread, NULL, NULL); sceKernelDeleteThread(thread); thread = -1; }
        start_state = START_FAILED;
        return 0;
    }
    return 1;
}
static void post(int mode, const char *text, int percent) {
    sceKernelLockLwMutex(&lock, 1, NULL);
    if (text && strncmp(want_text, text, TEXT_CAP - 1)) {
        snprintf(want_text, sizeof(want_text), "%s", text);
        /* r320: the dialog takes 512 bytes; never end inside a Russian or
         * Chinese letter when a text is cut. */
        size_t n = strlen(want_text);
        if (n == sizeof(want_text) - 1 && strlen(text) > n) {
            size_t start = n;
            while (start && ((unsigned char)want_text[start - 1] & 0xC0) == 0x80) --start;
            if (start && (unsigned char)want_text[start - 1] >= 0xC0) want_text[start - 1] = 0;
        }
        ++want_seq;
    }
    if (percent >= 0) want_percent = percent > 100 ? 100 : percent;
    want_mode = mode;
    sceKernelUnlockLwMutex(&lock, 1);
}

int mcsm_sysdlg_active(void) { return start_state == START_READY; }

int mcsm_sysdlg_progress(const char *text, int percent) {
    if (!ensure_started()) return 0;
    if (want_mode != MODE_PROGRESS) want_percent = 0;
    post(MODE_PROGRESS, text, percent);
    return 1;
}

int mcsm_sysdlg_message(const char *text) {
    if (!ensure_started()) return 0;
    message_done = 0;
    post(MODE_MESSAGE, text, -1);
    while (!message_done) sceKernelDelayThread(20000);
    post(MODE_NONE, NULL, -1);
    return 1;
}

void mcsm_sysdlg_close(void) {
    if (thread < 0) return;
    post(MODE_NONE, NULL, -1);
    quit = 1;
    sceKernelWaitThreadEnd(thread, NULL, NULL);
    sceKernelDeleteThread(thread);
    thread = -1;
    /* GXM is free again; a later setup step may open a new dialog. */
    start_state = START_NO;
    want_mode = MODE_NONE;
    want_text[0] = 0;
}

/* ---- ALL-CAPS loader text as a sentence ---------------------------------- */
static const char *const kept[] = { "APK", "OBB", "MB", "GB", "KB", "ZIP", "PC", "ID", "CRC",
    "USB", "FTP", "DLC", "OK", "VPK", "PS", "SD", "LCD", "SHA256", "JSON", "RAR", "7Z", "UI" };
static const char *const named[][2] = { { "POWERVR", "PowerVR" }, { "OBBS", "OBBs" }, { "APKS", "APKs" }, { "ANDROID", "Android" }, { "VITA", "Vita" },
    { "VITASHELL", "VitaShell" }, { "MINECRAFT", "Minecraft" }, { "TELLTALE", "Telltale" }, { "WI-FI", "Wi-Fi" },
    { "MCSM", "MCSM" }, { "KUBRIDGE", "kubridge" }, { "FDFIX", "FdFix" } };

static void sentence_line(const char *in, size_t n, char *out, unsigned cap, unsigned *at, int *start) {
    int lower = 0;
    for (size_t i = 0; i < n; ++i) if (in[i] >= 'a' && in[i] <= 'z') { lower = 1; break; }
    size_t i = 0;
    while (i < n && *at + 1 < cap) {
        if (lower || !isalnum((unsigned char)in[i])) {
            const char c = in[i++];
            out[(*at)++] = c;
            if (c == '.' || c == '!' || c == '?') *start = 1;
            else if (isalnum((unsigned char)c)) *start = 0;
            continue;
        }
        size_t end = i;
        while (end < n && (isalnum((unsigned char)in[end]) || (in[end] == '-' && end + 1 < n && isalnum((unsigned char)in[end + 1])))) ++end;
        char word[64];
        const size_t len = end - i < sizeof(word) - 1 ? end - i : sizeof(word) - 1;
        memcpy(word, in + i, len); word[len] = 0;
        /* r320: a word glued to a dot (runtime.pack, auto-sort.txt) is a file
         * extension, not a new sentence. */
        const int path = (i && (in[i - 1] == ':' || in[i - 1] == '/' || in[i - 1] == '\\')) ||
                         (i >= 2 && in[i - 1] == '.' && isalnum((unsigned char)in[i - 2])) ||
                         (end < n && (in[end] == ':' || in[end] == '/') && end + 1 < n && in[end + 1] != ' ' && in[end + 1] != '\n');
        const char *as = NULL;
        if (!path) {
            for (unsigned k = 0; k < sizeof(named) / sizeof(named[0]) && !as; ++k) if (!strcmp(word, named[k][0])) as = named[k][1];
            for (unsigned k = 0; k < sizeof(kept) / sizeof(kept[0]) && !as; ++k) if (!strcmp(word, kept[k])) as = word;
        }
        for (size_t k = 0; k < len && *at + 1 < cap; ++k) {
            char c = as ? as[k] : (char)tolower((unsigned char)word[k]);
            if (!as && k == 0 && *start && !path) c = (char)toupper((unsigned char)c);
            out[(*at)++] = c;
        }
        *start = 0;
        i = end;
    }
}
void mcsm_sysdlg_sentence(const char *in, char *out, unsigned cap) {
    unsigned at = 0;
    int start = 1;
    if (!cap) return;
    while (in && *in && at + 1 < cap) {
        const char *nl = strchr(in, '\n');
        const size_t n = nl ? (size_t)(nl - in) : strlen(in);
        sentence_line(in, n, out, cap, &at, &start);
        if (!nl) break;
        /* Lines were broken for the old pixel font. The system dialog wraps by
         * itself, so a line that does not end a sentence runs on. */
        const char last = n ? in[n - 1] : 0;
        const int runs_on = n && nl[1] && nl[1] != '\n' && last != '.' && last != '!' && last != '?' && last != ':';
        if (at + 1 < cap) out[at++] = runs_on ? ' ' : '\n';
        if (!runs_on) start = 1;
        in = nl + 1;
    }
    out[at] = 0;
}
