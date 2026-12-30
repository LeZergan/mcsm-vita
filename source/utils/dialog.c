/*
 * Copyright (C) 2021 Andy Nguyen
 * Copyright (C) 2021 Rinnegatamante
 * Copyright (C) 2022-2024 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "utils/dialog.h"
#include "utils/logger.h"
#include "utils/setup_screen.h"
#include "utils/ui_text.h"
#include "utils/telemetry.h"

#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <psp2/appmgr.h>
#include <psp2/common_dialog.h>
#include <psp2/ime_dialog.h>
#include <psp2/io/fcntl.h>
#include <psp2/message_dialog.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>

#ifdef USE_PVR_PSP2
#include <EGL/egl.h>
#else
#include <vitaGL.h>
#endif

/* Frames to keep telling the presenter a common dialog is up AFTER sceImeDialogTerm().
 * See get_ime_dialog_result(). Declared here because init/teardown live above the IME
 * state block below. */
static int g_ime_compositing_grace = 0;
enum { IME_IDLE, IME_STAGING, IME_QUEUED, IME_ACTIVE, IME_FINISHED };
static int g_ime_state;
/* A yes/no question over the running game. Same owner rules as the keyboard:
 * any thread may ask, only the presenter touches Sony's dialog. */
enum { ASK_IDLE, ASK_STAGING, ASK_QUEUED, ASK_ACTIVE };
static int g_ask_state;
static const char *g_ask_text;
static void (*g_ask_yes)(void);
static char g_ime_request_title[SCE_IME_DIALOG_MAX_TITLE_LENGTH * 4 + 1];
static char g_ime_request_initial[SCE_IME_DIALOG_MAX_TEXT_LENGTH * 4 + 1];

static uint16_t ime_title_utf16[SCE_IME_DIALOG_MAX_TITLE_LENGTH];
static uint16_t ime_initial_text_utf16[SCE_IME_DIALOG_MAX_TEXT_LENGTH];
static uint16_t ime_input_text_utf16[SCE_IME_DIALOG_MAX_TEXT_LENGTH + 1];
/* Leave room for any language supported by the system keyboard. */
static uint8_t ime_input_text_utf8[SCE_IME_DIALOG_MAX_TEXT_LENGTH * 4 + 1];

static int msg_dialog_open(const char *msg, int buttons) {
    SceMsgDialogParam param;
    sceMsgDialogParamInit(&param);
    param.mode = SCE_MSG_DIALOG_MODE_USER_MSG;
    SceMsgDialogUserMessageParam user_msg;
    memset(&user_msg, 0, sizeof(user_msg));
    user_msg.msg = (SceChar8 *)msg;
    user_msg.buttonType = buttons;
    param.userMsgParam = &user_msg;
    return sceMsgDialogInit(&param);
}

/* Capacity includes NUL. Never split a character or emit an isolated surrogate. */
void _utf16_to_utf8_n(const uint16_t *src, uint8_t *dst, int cap) {
    if (!dst || cap <= 0) return;
    unsigned used = 0;
    for (unsigned i = 0; src && src[i]; ++i) {
        uint32_t cp = src[i];
        if (cp >= 0xd800 && cp <= 0xdbff && src[i+1] >= 0xdc00 && src[i+1] <= 0xdfff)
            cp = 0x10000 + ((cp-0xd800)<<10) + (src[++i]-0xdc00);
        else if (cp >= 0xd800 && cp <= 0xdfff) cp = 0xfffd;
        unsigned n = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        if (used + n >= (unsigned)cap) break;
        if (n == 1) dst[used++] = cp;
        else {
            dst[used++] = (n == 2 ? 0xc0 : n == 3 ? 0xe0 : 0xf0) | (cp >> (6*(n-1)));
            for (unsigned j=n-1; j; --j) dst[used++] = 0x80 | ((cp >> (6*(j-1))) & 63);
        }
    }
    dst[used] = 0;
}

/* Decode UTF-8 titles and saved names into the IME's UTF-16 buffers. */
static void utf8_to_utf16_bounded(const char *src, uint16_t *dst, int cap) {
    if (!dst || cap <= 0) return;
    int used = 0;
    const unsigned char *p = (const unsigned char *)(src ? src : "");
    while (*p && used < cap - 1) {
        uint32_t cp = *p++;
        unsigned extra = 0;
        uint32_t minimum = 0;
        if (cp >= 0xc2 && cp <= 0xdf) { cp &= 31; extra = 1; minimum = 0x80; }
        else if (cp >= 0xe0 && cp <= 0xef) { cp &= 15; extra = 2; minimum = 0x800; }
        else if (cp >= 0xf0 && cp <= 0xf4) { cp &= 7; extra = 3; minimum = 0x10000; }
        else if (cp >= 0x80) cp = 0xfffd;
        unsigned got = 0;
        while (got < extra && (*p & 0xc0) == 0x80) {
            cp = (cp << 6) | (*p++ & 63); ++got;
        }
        if (got != extra || cp < minimum || cp > 0x10ffff ||
            (cp >= 0xd800 && cp <= 0xdfff)) cp = 0xfffd;
        if (cp >= 0x10000) {
            if (used + 2 >= cap) break;
            cp -= 0x10000;
            dst[used++] = 0xd800 | (cp >> 10);
            dst[used++] = 0xdc00 | (cp & 1023);
        } else dst[used++] = (uint16_t)cp;
    }
    dst[used] = 0;
}

static int g_ime_request_account;
int init_ime_dialog(const char *title, const char *initial_text) {
    utf8_to_utf16_bounded(title, ime_title_utf16, SCE_IME_DIALOG_MAX_TITLE_LENGTH);
    utf8_to_utf16_bounded(initial_text, ime_initial_text_utf16, SCE_IME_DIALOG_MAX_TEXT_LENGTH);

    /* Each dialog owns fresh text; shorter names must not retain old glyphs. */
    memset(ime_input_text_utf16, 0, sizeof(ime_input_text_utf16));
    /* Seed it with the text the dialog opens on, so the buffer and initialText agree
     * from the first frame instead of during whatever the IME does on its own. */
    for (int i = 0; i < SCE_IME_DIALOG_MAX_TEXT_LENGTH && ime_initial_text_utf16[i]; i++) {
        ime_input_text_utf16[i] = ime_initial_text_utf16[i];
    }

    SceImeDialogParam param;
    sceImeDialogParamInit(&param);

    param.supportedLanguages = 0x000FFFFFULL; /* All 20 SDK keyboard languages. */
    param.languagesForced = SCE_FALSE;
    /* An address or a code is typed exactly as it is, in Latin letters whatever
     * language the console uses. */
    param.type = g_ime_request_account ? SCE_IME_TYPE_BASIC_LATIN : SCE_IME_TYPE_DEFAULT;
    param.option = g_ime_request_account ?
        SCE_IME_OPTION_NO_AUTO_CAPITALIZATION | SCE_IME_OPTION_NO_ASSISTANCE : 0;
    param.title = ime_title_utf16;
    param.maxTextLength = SCE_IME_DIALOG_MAX_TEXT_LENGTH;
    param.initialText = ime_initial_text_utf16;
    param.inputTextBuffer = ime_input_text_utf16;

    return sceImeDialogInit(&param);
}

char *get_ime_dialog_result(void) {
    if (sceImeDialogGetStatus() != SCE_COMMON_DIALOG_STATUS_FINISHED)
        return NULL;
    /* ☠ MUST BE ZEROED. SceImeDialogResult carries `SceChar8 reserved[28]`, and this
     * was passed straight off the stack with those 28 bytes holding whatever garbage
     * was there. The IME then came up exactly ONCE per boot and every later
     * sceImeDialogInit returned 0x8002047F = SCE_COMMON_DIALOG_ERROR_UNEXPECTED_FATAL
     * -- the common-dialog subsystem is knocked into a fatal state it never leaves,
     * so this poisons every dialog in the process, not just the keyboard.
     * Sony's own sceImeDialogParamInit() memsets its struct for exactly this reason;
     * the result struct needs the same treatment and never got it. */
    SceImeDialogResult res;
    memset(&res, 0, sizeof(res));
    const int result_rc = sceImeDialogGetResult(&res);
    const int entered = result_rc >= 0 && res.button == SCE_IME_DIALOG_BUTTON_ENTER;
    if (entered) _utf16_to_utf8_n(ime_input_text_utf16, ime_input_text_utf8,
                                  (int)sizeof(ime_input_text_utf8));
    const int term_rc = sceImeDialogTerm();
    _log_print(LT_INFO, "KEYBOARD: finished entered=%d result=0x%08X term=0x%08X",
               entered, (unsigned)result_rc, (unsigned)term_rc);
    /* Hold the presenter's has_commondialog flag on for a few more frames: Term is a
     * request, and the compositor still has teardown to do on subsequent presents.
     * Dropping it the instant Term is called is the other way to corrupt this state. */
    __atomic_store_n(&g_ime_compositing_grace, 8, __ATOMIC_RELEASE);
    return entered ? (char *)ime_input_text_utf8 : NULL;
}

/* SAVE-RENAME KEYBOARD (2026-07-18): non-blocking IME driven from the render
 * loop. The game calls luaPlatformShowKeyboard (hooked in patch.c) -> mcsm_ime_begin;
 * gl_swap calls mcsm_ime_poll every frame (the Vita common dialog draws itself
 * during vglSwapBuffers), and on ENTER the typed UTF8 is fed back to the engine. */

/* VIRTUAL-KEYBOARD (2026-07-20): the engine's TTPlatform::{Open,IsFinished,GetResult}
 * VirtualKeyboard are vtable stubs (Open=nop, IsFinished=return 1, GetResult=nop) —
 * so the rename flow "instantly finishes" with an empty name. Hooking them (patch.c)
 * to drive this same Vita IME makes rename work. This mode captures the result HERE
 * (instead of the SELECT-button key-injection path) so GetVirtualKeyboardResult can
 * hand it back. */
static int  g_vkbd_mode = 0;        /* IME was raised via the engine vkbd hook */
static int  g_vkbd_finished = 0;    /* set by mcsm_ime_poll (render thread) on finish */
static int  g_vkbd_cancelled = 0;
static char g_vkbd_result[128];

/* ☠ CROSS-THREAD. mcsm_ime_poll runs on the RENDER thread and publishes the typed name;
 * the engine reads it from the SIM thread via the JNI text-dialog methods. The writes
 * must not become visible out of order, or the engine can observe finished=1 while
 * g_vkbd_result still holds the previous name (or an empty string) -- a silent
 * wrong-name rename, not a crash, so nothing would ever flag it. Publish with a release
 * barrier, consume with an acquire one. */
static void ime_request(const char *title, const char *initial, int vkbd, int account) {
    int expected = IME_IDLE;
    if (!__atomic_compare_exchange_n(&g_ime_state, &expected, IME_STAGING, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    /* The simulation thread copies the request; only the presenter touches
     * Sony's dialog lifecycle. Never reset a result for a duplicate open. */
    snprintf(g_ime_request_title, sizeof(g_ime_request_title), "%s",
             title && title[0] ? title : "Enter name");
    snprintf(g_ime_request_initial, sizeof(g_ime_request_initial), "%s", initial ? initial : "");
    g_vkbd_cancelled = 0; memset(g_vkbd_result, 0, sizeof(g_vkbd_result));
    g_ime_request_account = account;
    __atomic_store_n(&g_vkbd_finished, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_vkbd_mode, vkbd, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ime_state, IME_QUEUED, __ATOMIC_RELEASE);
}

void mcsm_ime_begin_vkbd(const char *title, const char *initial) {
    ime_request(title, initial, 1, 0);
}
void mcsm_ime_begin_account(const char *title) { ime_request(title, "", 1, 1); }

/* ☠ MUST report "finished" when no IME was ever raised, or the engine waits forever.
 * The original engine stub unconditionally returned 1, so every caller is written
 * expecting a keyboard that finishes; returning a bare 0 here means a rename screen
 * that never exits. That was live: the inline hook on IsVirtualKeyboardFinished
 * installs (8-byte function) while the one on OpenVirtualKeyboard does NOT (4 bytes,
 * below INLINE_HOOK_BYTES), so the engine polled a keyboard that had never been
 * opened and got 0 on every call. Only claim "not finished" while an IME is actually
 * up -- outside vkbd mode, answer exactly what the stub answered. */
int mcsm_vkbd_finished(void) {
    if (!__atomic_load_n(&g_vkbd_mode, __ATOMIC_ACQUIRE)) return 1;
    return __atomic_load_n(&g_vkbd_finished, __ATOMIC_ACQUIRE);
}
const char *mcsm_vkbd_result(int *cancelled) {
    /* Cancelled may be polled before Finished. Do not read the render thread's
     * result until its release publication, even if that getter is called first. */
    if (!__atomic_load_n(&g_vkbd_finished, __ATOMIC_ACQUIRE)) {
        if (cancelled) *cancelled = 0;
        return "";
    }
    if (cancelled) *cancelled = g_vkbd_cancelled;
    return g_vkbd_result;
}
void mcsm_vkbd_reset(void) {
    /* Result storage stays immutable until the next accepted request. */
    if (!__atomic_load_n(&g_vkbd_finished, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g_ime_state, __ATOMIC_ACQUIRE) != IME_FINISHED) return;
    __atomic_store_n(&g_vkbd_mode, 0, __ATOMIC_RELEASE);
    int expected = IME_FINISHED;
    __atomic_compare_exchange_n(&g_ime_state, &expected, IME_IDLE, 0,
                                __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

/* ALWAYS log the init result. A failed sceImeDialogInit was previously silent, so
 * "the keyboard doesn't show up" could not be told apart from "nothing ever asked for
 * one" -- and those have completely different causes. The rc is the whole diagnosis:
 * absent line = nothing called us; rc<0 = the Vita refused the dialog (0x80100906 =
 * ANOTHER common dialog is already up, which is the usual one). */
void mcsm_ime_begin_titled(const char *title, const char *initial) {
    ime_request(title, initial, 0, 0);
}

void mcsm_ime_begin(const char *initial) { mcsm_ime_begin_titled(NULL, initial); }

int mcsm_ime_is_active(void) {
    const int state = __atomic_load_n(&g_ime_state, __ATOMIC_ACQUIRE);
    return state != IME_IDLE && state != IME_FINISHED;
}
int mcsm_ime_blocks_input(void) {
    return mcsm_ime_is_active() || __atomic_load_n(&g_ask_state, __ATOMIC_ACQUIRE) == ASK_ACTIVE ||
        __atomic_load_n(&g_ime_compositing_grace, __ATOMIC_ACQUIRE) > 0;
}

/* What the PRESENTER must ask, rather than mcsm_ime_is_active(): true while the dialog
 * is up AND for a short grace period after Term, so the compositor can finish tearing
 * it down. Consumes one grace frame per call, so call it exactly once per present. */
int mcsm_ime_needs_compositing(void) {
    if (__atomic_load_n(&g_ime_state, __ATOMIC_ACQUIRE) == IME_ACTIVE ||
        __atomic_load_n(&g_ask_state, __ATOMIC_ACQUIRE) == ASK_ACTIVE) return 1;
    if (__atomic_load_n(&g_ime_compositing_grace, __ATOMIC_RELAXED) > 0) {
        __atomic_fetch_sub(&g_ime_compositing_grace, 1, __ATOMIC_RELEASE); return 1;
    }
    return 0;
}

/* `text` must stay valid. A second question while one is open is ignored. */
void mcsm_ask(const char *text, void (*on_yes)(void)) {
    int expected = ASK_IDLE;
    if (!__atomic_compare_exchange_n(&g_ask_state, &expected, ASK_STAGING, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    g_ask_text = text; g_ask_yes = on_yes;
    __atomic_store_n(&g_ask_state, ASK_QUEUED, __ATOMIC_RELEASE);
}

static void ask_poll(void) {
    const int state = __atomic_load_n(&g_ask_state, __ATOMIC_ACQUIRE);
    if (state == ASK_QUEUED) {
        /* One common dialog at a time, and never during another one's teardown. */
        if (__atomic_load_n(&g_ime_state, __ATOMIC_ACQUIRE) == IME_ACTIVE ||
            __atomic_load_n(&g_ime_compositing_grace, __ATOMIC_RELAXED)) return;
        const int rc = msg_dialog_open(g_ask_text, SCE_MSG_DIALOG_BUTTON_TYPE_YESNO);
        if (rc < 0) l_warn("ASK: the question could not be shown: 0x%08X", (unsigned)rc);
        __atomic_store_n(&g_ask_state, rc < 0 ? ASK_IDLE : ASK_ACTIVE, __ATOMIC_RELEASE);
    } else if (state == ASK_ACTIVE &&
               sceMsgDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_FINISHED) {
        SceMsgDialogResult res;
        memset(&res, 0, sizeof(res));   /* see get_ime_dialog_result() */
        const int yes = sceMsgDialogGetResult(&res) >= 0 &&
                        res.buttonId == SCE_MSG_DIALOG_BUTTON_ID_YES;
        sceMsgDialogTerm();
        __atomic_store_n(&g_ime_compositing_grace, 8, __ATOMIC_RELEASE);
        __atomic_store_n(&g_ask_state, ASK_IDLE, __ATOMIC_RELEASE);
        if (yes && g_ask_yes) g_ask_yes();
    }
}

/* Non-blocking. Returns 1 exactly once when the dialog finishes, with *out = the
 * entered UTF8 string (or NULL if the user cancelled); 0 while running/inactive. */
int mcsm_ime_poll(char **out) {
    ask_poll();
    const int state = __atomic_load_n(&g_ime_state, __ATOMIC_ACQUIRE);
    if (state == IME_QUEUED) {
        if (__atomic_load_n(&g_ask_state, __ATOMIC_ACQUIRE) == ASK_ACTIVE) return 0;
        if (__atomic_load_n(&g_ime_compositing_grace, __ATOMIC_RELAXED)) return 0;
        int rc = init_ime_dialog(g_ime_request_title, g_ime_request_initial);
        _log_print(LT_INFO, "KEYBOARD: render-thread init=0x%08X", (unsigned)rc);
        if (rc >= 0) {
            __atomic_store_n(&g_ime_state, IME_ACTIVE, __ATOMIC_RELEASE);
        } else {
            g_vkbd_cancelled = 1;
            const int vkbd = __atomic_load_n(&g_vkbd_mode, __ATOMIC_ACQUIRE);
            __atomic_store_n(&g_ime_state, vkbd ? IME_FINISHED : IME_IDLE, __ATOMIC_RELEASE);
            __atomic_store_n(&g_vkbd_finished, 1, __ATOMIC_RELEASE);
        }
        return 0;
    }
    if (state != IME_ACTIVE) return 0;
    if (sceImeDialogGetStatus() != SCE_COMMON_DIALOG_STATUS_FINISHED) return 0;
    char *res = get_ime_dialog_result();   /* terminates the dialog */
    if (__atomic_load_n(&g_vkbd_mode, __ATOMIC_ACQUIRE)) {
        /* engine-vkbd path: stash the result for GetVirtualKeyboardResult and
         * DON'T feed keys (return 0 so the gl_swap key-injection path is skipped). */
        if (res) {
            size_t n = strlen(res);
            if (n >= sizeof(g_vkbd_result)) {
                n = sizeof(g_vkbd_result) - 1;
                /* Truncate at a codepoint boundary, never inside Russian text. */
                while (n && ((unsigned char)res[n] & 0xc0) == 0x80) --n;
            }
            memcpy(g_vkbd_result, res, n);
            g_vkbd_result[n] = '\0';
            g_vkbd_cancelled = 0;
        }
        else { g_vkbd_result[0] = '\0'; g_vkbd_cancelled = 1; }
        /* RELEASE: the name and the cancelled flag must be visible BEFORE `finished`
         * flips, or the sim thread can see "done" and then read the previous name. */
        __atomic_store_n(&g_ime_state, IME_FINISHED, __ATOMIC_RELEASE);
        __atomic_store_n(&g_vkbd_finished, 1, __ATOMIC_RELEASE);
        return 0;
    }
    if (out) *out = res;
    __atomic_store_n(&g_ime_state, IME_IDLE, __ATOMIC_RELEASE);
    return 1;
}

/* Loader initialization runs before run_game/presenter workers. gl_init's own
 * allocation failures also occur before that owner can present a game frame.
 * Keep these errors independent of shader/compiler/GXM/common-dialog startup.
 * Watchdog/runtime fatal_error callers retain their separate platform route. */
void fatal_loader_error(const char *fmt, ...) {
    va_list list, copy;
    char message[512] = {0};
    static char localized[1024];
    va_start(list, fmt);
    va_copy(copy, list);
    int format_result = vsnprintf(message, sizeof(message), fmt, list);
    /* r320: the same message in the player's language (ui_text.h). */
    const char *translated = mcsm_tr(fmt);
    if (translated != fmt && vsnprintf(localized, sizeof(localized), translated, copy) < 0) localized[0] = 0;
    else if (translated == fmt) localized[0] = 0;
    va_end(copy);
    va_end(list);
    if (format_result < 0) {
        static const char fallback[] =
            "The loader could not format its error details.\nCheck loader.log.";
        memcpy(message, fallback, sizeof(fallback));
    }
    message[sizeof(message) - 1] = '\0';
    telemetry_log("FATAL", "%s", message);
    mcsm_setup_error_text(message, localized[0] ? localized : message);
}

int init_msg_dialog(const char *msg) {
    return msg_dialog_open(msg, SCE_MSG_DIALOG_BUTTON_TYPE_OK);
}

int get_msg_dialog_result(void) {
    if (sceMsgDialogGetStatus() != SCE_COMMON_DIALOG_STATUS_FINISHED)
        return 0;
    sceMsgDialogTerm();
    return 1;
}

void fatal_error(const char *fmt, ...) {
    va_list list;
    char string[512];

    va_start(list, fmt);
    sceClibVsnprintf(string, sizeof(string), fmt, list);
    va_end(list);

    telemetry_log("FATAL", "%s", string);

#ifdef USE_PVR_PSP2
    /* PVR display already initialized by gl_init(); rely on
     * the global EGL display/surface set by pvr_init_gl. */
    extern void *g_pvr_egl_display;
    extern void *g_pvr_egl_surface;
#else
    vglInit(0);
#endif

    init_msg_dialog(string);

    while (!get_msg_dialog_result())
#ifdef USE_PVR_PSP2
        eglSwapBuffers(g_pvr_egl_display, g_pvr_egl_surface);
#else
        vglSwapBuffers(GL_TRUE);
#endif

    sceKernelExitProcess(0);

    sceKernelExitProcess(0);
    while (1);
}
