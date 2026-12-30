#ifndef MCSM_SETUP_SCREEN_H
#define MCSM_SETUP_SCREEN_H
#include <stdint.h>
/* MCSM_SRC_COUNT, for the Controls row constants below. Guarded rather than
 * included outright because the host gates build this header by concatenating
 * it after input_bindings.h, with no include path to resolve a real #include. */
#ifndef MCSM_INPUT_BINDINGS_H
#include "utils/input_bindings.h"
#endif
/* Shared render/hit-test geometry, in native 960x544 screen coordinates.
 *
 * The value row and its arrows live here rather than as literals inside the
 * drawing code, because the touch hit-test in boot_settings.c has to land on
 * exactly the control that was drawn. It used to treat the WHOLE settings card
 * (y 120..252) as one left/right band split at x=592, so a tap on the "Game
 * language" heading, or on any blank pixel beside it, silently changed the
 * language -- and the left half of the card decremented it. */
#define MCSM_UI_LIST_TOP 130
#define MCSM_UI_LIST_STEP 48
#define MCSM_UI_LIST_ROWS 5
#define MCSM_UI_SAVE_Y 286
#define MCSM_UI_CANCEL_Y 354
#define MCSM_UI_ROW_H 48
#define MCSM_UI_ARROW_L 272
#define MCSM_UI_ARROW_R 848
#define MCSM_UI_ARROW_W 64
#define MCSM_UI_VALUE_X 352
#define MCSM_UI_VALUE_W 480
#define MCSM_UI_OPT_ROW_Y 194
/* Sidebar tabs: items 58px apart, each box 46 high starting at y-13. */
#define MCSM_UI_TAB_TOP 147
#define MCSM_UI_TAB_STEP 58
#define MCSM_UI_TABS 4
/* Controls page rows: four choices that set several things at once, then one row
 * per physical control, then Reset / Save / Discard. Named here because the
 * touch hit-test and the key handler in boot_settings.c must agree with the
 * drawing code about which row is which. */
#define MCSM_CTRL_ROW_LAYOUT  0u
#define MCSM_CTRL_ROW_CONFIRM 1u
#define MCSM_CTRL_ROW_REAR    2u
#define MCSM_CTRL_ROW_STICKS  3u
#define MCSM_CTRL_ROW_SOURCE  4u
#define MCSM_CTRL_ROWS (MCSM_CTRL_ROW_SOURCE + MCSM_SRC_COUNT + 3u)
#define MCSM_CTRL_ROW_RESET   (MCSM_CTRL_ROW_SOURCE + MCSM_SRC_COUNT)
#define MCSM_CTRL_ROW_SAVE    (MCSM_CTRL_ROW_RESET + 1u)
#define MCSM_CTRL_ROW_DISCARD (MCSM_CTRL_ROW_RESET + 2u)
/* Tapping this side of a row changes it; the rest of the row only selects it. */
#define MCSM_UI_CTRL_VALUE_X 620
#define MCSM_UI_MOD_TOGGLE_X 844
/* The first list row to draw so that `row` is visible, keeping `start` if it can. */
static inline unsigned mcsm_ui_scroll(unsigned start,unsigned row,unsigned rows) {
    if(rows<=MCSM_UI_LIST_ROWS)return 0;
    if(row<start)start=row;
    if(row>=start+MCSM_UI_LIST_ROWS)start=row-(MCSM_UI_LIST_ROWS-1);
    return start>rows-MCSM_UI_LIST_ROWS?rows-MCSM_UI_LIST_ROWS:start;
}

void mcsm_setup_progress(const char *stage, uint64_t done, uint64_t total);
/* Progress for work that can also happen after the first setup. */
void mcsm_setup_task(const char *stage, uint64_t done, uint64_t total);
void mcsm_setup_error(const char *message) __attribute__((noreturn));
/* r320: a formatted setup error. The format is the English key of the
 * translation table (ui_text.h); English and the translation are both kept so
 * the CPU fallback page can still draw English when its font lacks the script. */
void mcsm_setup_errorf(const char *format, ...) __attribute__((noreturn, format(printf, 1, 2)));
/* An error already formatted in English and in the player's language. */
void mcsm_setup_error_text(const char *english, const char *localized) __attribute__((noreturn));
/* r322: the first-start guide. Page one (what is missing) in English and in the
 * player's language, then page two (an English key: how to copy), then closes. */
void mcsm_setup_guide(const char *english, const char *localized, const char *how) __attribute__((noreturn));
/* A message the game starts after; skipped when the system dialog is not usable. */
void mcsm_setup_notice(const char *localized);
void mcsm_setup_screen_close(void);
void mcsm_setup_release_after_present(void);
int mcsm_setup_screen_open(void);
/* A durable successful setup, independent of preferences saved before install. */
int mcsm_setup_is_complete(void);
void mcsm_setup_complete(void);
int mcsm_setup_draw_boot(void);
int mcsm_setup_draw_launcher(unsigned row,const char *status);
/* The Vita's language as a game language (boot_settings.c). */
unsigned mcsm_vita_language(void);
/* 1 when the game has no such language and English is used instead. */
int mcsm_vita_language_missing(void);
int mcsm_setup_draw_options(unsigned row,unsigned language,unsigned mods,int dirty,const char *status);
/* Shown for a moment after a durable save, before the app closes itself. */
int mcsm_setup_draw_saved(void);
/* `start` is the first visible list row, from mcsm_ui_scroll. */
int mcsm_setup_draw_controls(unsigned row,unsigned start,const McsmControls *controls,int dirty,const char *status);
/* The list of actions for one control. `index` counts mcsm_binding_choice. */
int mcsm_setup_draw_picker(unsigned source,unsigned index,unsigned start,unsigned current,int dirty,const char *status);
typedef struct { const char *title,*description,*detail,*problem; int enabled; } McsmModRow;
int mcsm_setup_draw_mods(unsigned row,unsigned start,unsigned count,const McsmModRow *list,unsigned mods,int dirty,const char *status);
/* r320: Settings -> Plugins (plugins.c). Texts are English keys of the table. */
typedef struct { const char *name,*state,*about,*fix; int ok,required; } McsmPluginRow;
int mcsm_setup_draw_plugins(unsigned row,unsigned count,const McsmPluginRow *list,int dirty,const char *status);
#endif
