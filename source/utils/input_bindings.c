/* Rebindable physical input -> engine action. See input_bindings.h. */
#include "utils/input_bindings.h"
#include "utils/logger.h"
#include "utils/utils.h"
#include "reimpl/controls.h"
#include "reimpl/miniz_zlib.h"
#include <stdio.h>
#include <stddef.h>
#include <string.h>
#include <stdatomic.h>

#define BINDINGS_PATH DATA_PATH "assets/runtime/controls.bin"
#define BINDINGS_MAGIC 0x444e4942u   /* 'BIND' */
#define BINDINGS_VERSION 3u

/* v2 adds the rear-touch flag. The stick swap later took one of its reserved
 * bytes, which were always written as zero, so older v2 files read as "off".
 * v1 files still load: they predate the switch, so
 * they take rear touch ON, which is what they were saved under.
 * v3 has the layout of v2. It marks files saved since the shipped layout stopped
 * using the rear pad; see new_defaults. */
typedef struct {
    uint32_t magic, version;
    unsigned char actions[MCSM_SRC_COUNT];
    uint32_t crc;
} BindingRecordV1;
typedef struct {
    uint32_t magic, version;
    unsigned char actions[MCSM_SRC_COUNT];
    unsigned char back_touch, swap_sticks, reserved[2];
    uint32_t crc;
} BindingRecord;
_Static_assert(MCSM_SRC_COUNT == 16, "binding record layout");
_Static_assert(sizeof(BindingRecordV1) == 28, "v1 on-disk size");
_Static_assert(sizeof(BindingRecord) == 32, "v2 and v3 on-disk size");

/* The shipped layout. Select is R3, the game's own shortcut for calling Reuben;
 * the game has no use for Select itself. The rear quadrants keep their upper =
 * triggers, lower = stick clicks arrangement for when the pad is switched on. */
#define MCSM_BINDING_DEFAULTS \
    [MCSM_SRC_CROSS]       = MCSM_ACT_A, \
    [MCSM_SRC_CIRCLE]      = MCSM_ACT_B, \
    [MCSM_SRC_SQUARE]      = MCSM_ACT_X, \
    [MCSM_SRC_TRIANGLE]    = MCSM_ACT_Y, \
    [MCSM_SRC_L]           = MCSM_ACT_L1, \
    [MCSM_SRC_R]           = MCSM_ACT_R1, \
    [MCSM_SRC_START]       = MCSM_ACT_START, \
    [MCSM_SRC_SELECT]      = MCSM_ACT_R3, \
    [MCSM_SRC_DPAD_UP]     = MCSM_ACT_UP, \
    [MCSM_SRC_DPAD_DOWN]   = MCSM_ACT_DOWN, \
    [MCSM_SRC_DPAD_LEFT]   = MCSM_ACT_LEFT, \
    [MCSM_SRC_DPAD_RIGHT]  = MCSM_ACT_RIGHT, \
    [MCSM_SRC_BACK_UL]     = MCSM_ACT_L2, \
    [MCSM_SRC_BACK_UR]     = MCSM_ACT_R2, \
    [MCSM_SRC_BACK_LL]     = MCSM_ACT_L3, \
    [MCSM_SRC_BACK_LR]     = MCSM_ACT_R3
static const unsigned char k_defaults[MCSM_SRC_COUNT] = { MCSM_BINDING_DEFAULTS };

/* One byte per source, published atomically enough for the input poll: a torn
 * read can only ever see an old or a new action for one control, never a value
 * that was never written, because each entry is a single byte.
 *
 * ☠ IT STARTS AS THE SHIPPED LAYOUT, NOT AS ZEROS. Zero is MCSM_ACT_NONE, so a
 * zeroed table means every control on the console is dead. That made the whole
 * input system depend on mcsm_bindings_load() having been reached first, which
 * is exactly the kind of ordering assumption that has broken input in this port
 * before. Now an unloaded module behaves identically to an untouched install. */
static unsigned char g_actions[MCSM_SRC_COUNT] = { MCSM_BINDING_DEFAULTS };
static atomic_int g_loaded;
/* Same reasoning as g_actions: an unloaded module must behave exactly like an
 * untouched install, and that install has rear touch off. */
static atomic_int g_back_touch;
static atomic_int g_swap_sticks;

static const char *const k_source_names[MCSM_SRC_COUNT] = {
    "Cross", "Circle", "Square", "Triangle",
    "L", "R", "Start", "Select",
    "D-pad up", "D-pad down", "D-pad left", "D-pad right",
    "Rear top left", "Rear top right",
    "Rear bottom left", "Rear bottom right",
};

/* Read off the game's own input maps: dialogue and quick-time prompts use the
 * four face buttons, Navigate uses L1/L2 for hotspots and R1/R2 to run, R3 calls
 * Reuben in Episode 1, and no script listens for Select or L3. */
static const struct { const char *name, *help; } k_action_text[MCSM_ACT_COUNT] = {
    [MCSM_ACT_NONE]   = { "Not used", "This control does nothing." },
    [MCSM_ACT_A]      = { "Cross: confirm", "Confirm, use, attack and the bottom choice." },
    [MCSM_ACT_B]      = { "Circle: back", "Go back and the right-hand choice." },
    [MCSM_ACT_X]      = { "Square", "The left-hand choice and square prompts." },
    [MCSM_ACT_Y]      = { "Triangle", "The top choice and triangle prompts." },
    [MCSM_ACT_L1]     = { "L1: look around", "Hold to show everything you can use." },
    [MCSM_ACT_R1]     = { "R1: run", "Hold to run. Also crafts a finished recipe." },
    [MCSM_ACT_L2]     = { "L2", "Trigger prompts. Also shows what you can use." },
    [MCSM_ACT_R2]     = { "R2", "Trigger prompts. Also runs." },
    [MCSM_ACT_L3]     = { "L3", "The game does not use this." },
    [MCSM_ACT_R3]     = { "R3: Reuben", "Calls Reuben in the woods of Episode 1." },
    [MCSM_ACT_START]  = { "Start: pause", "Open the pause menu." },
    [MCSM_ACT_SELECT] = { "Select", "The game does not use this." },
    [MCSM_ACT_UP]     = { "Up", "Move up in menus." },
    [MCSM_ACT_DOWN]   = { "Down", "Move down in menus." },
    [MCSM_ACT_LEFT]   = { "Left", "Move left in menus." },
    [MCSM_ACT_RIGHT]  = { "Right", "Move right in menus." },
};
static const unsigned char k_choices[] = {
    MCSM_ACT_A, MCSM_ACT_B, MCSM_ACT_X, MCSM_ACT_Y, MCSM_ACT_R1, MCSM_ACT_L1,
    MCSM_ACT_R2, MCSM_ACT_L2, MCSM_ACT_R3, MCSM_ACT_START,
    MCSM_ACT_UP, MCSM_ACT_DOWN, MCSM_ACT_LEFT, MCSM_ACT_RIGHT, MCSM_ACT_NONE,
};

static const int k_action_keycode[MCSM_ACT_COUNT] = {
    [MCSM_ACT_NONE]   = -1,
    [MCSM_ACT_A]      = AKEYCODE_BUTTON_A,
    [MCSM_ACT_B]      = AKEYCODE_BUTTON_B,
    [MCSM_ACT_X]      = AKEYCODE_BUTTON_X,
    [MCSM_ACT_Y]      = AKEYCODE_BUTTON_Y,
    [MCSM_ACT_L1]     = -1,
    [MCSM_ACT_R1]     = -1,
    [MCSM_ACT_L2]     = -1,
    [MCSM_ACT_R2]     = -1,
    [MCSM_ACT_L3]     = AKEYCODE_BUTTON_THUMBL,
    [MCSM_ACT_R3]     = AKEYCODE_BUTTON_THUMBR,
    [MCSM_ACT_START]  = AKEYCODE_BUTTON_START,
    [MCSM_ACT_SELECT] = AKEYCODE_BUTTON_SELECT,
    [MCSM_ACT_UP]     = AKEYCODE_DPAD_UP,
    [MCSM_ACT_DOWN]   = AKEYCODE_DPAD_DOWN,
    [MCSM_ACT_LEFT]   = AKEYCODE_DPAD_LEFT,
    [MCSM_ACT_RIGHT]  = AKEYCODE_DPAD_RIGHT,
};

/* The rear quadrants keep their assignments in every layout, so turning rear
 * touch back on restores a working pad instead of four dead corners. */
static const struct { unsigned char l, r; unsigned char back; const char *name; }
k_layouts[MCSM_LAYOUT_COUNT] = {
    [MCSM_LAYOUT_DEFAULT]  = { MCSM_ACT_L1, MCSM_ACT_R1, 0, "Default" },
    [MCSM_LAYOUT_REAR]     = { MCSM_ACT_L1, MCSM_ACT_R1, 1, "With rear touch" },
    [MCSM_LAYOUT_TRIGGERS] = { MCSM_ACT_L2, MCSM_ACT_R2, 0, "L / R as triggers" },
};

unsigned mcsm_bindings_confirm(const McsmControls *c) {
    const unsigned x = c->actions[MCSM_SRC_CROSS], o = c->actions[MCSM_SRC_CIRCLE];
    if (x == MCSM_ACT_A && o == MCSM_ACT_B) return 0;
    if (x == MCSM_ACT_B && o == MCSM_ACT_A) return 1;
    return 2;
}

void mcsm_bindings_set_confirm(McsmControls *c, unsigned circle) {
    c->actions[MCSM_SRC_CROSS]  = circle ? MCSM_ACT_B : MCSM_ACT_A;
    c->actions[MCSM_SRC_CIRCLE] = circle ? MCSM_ACT_A : MCSM_ACT_B;
}

void mcsm_bindings_preset(unsigned layout, McsmControls *c) {
    if (!c) return;
    if (layout >= MCSM_LAYOUT_COUNT) layout = MCSM_LAYOUT_DEFAULT;
    const unsigned circle = mcsm_bindings_confirm(c) == 1;
    memcpy(c->actions, k_defaults, MCSM_SRC_COUNT);
    c->actions[MCSM_SRC_L] = k_layouts[layout].l;
    c->actions[MCSM_SRC_R] = k_layouts[layout].r;
    c->back_touch = k_layouts[layout].back;
    if (circle) mcsm_bindings_set_confirm(c, 1);
}

const char *mcsm_bindings_layout_name(unsigned layout) {
    return layout < MCSM_LAYOUT_COUNT ? k_layouts[layout].name : "Custom";
}

unsigned mcsm_bindings_match(const McsmControls *c) {
    if (!c) return MCSM_LAYOUT_COUNT;
    for (unsigned i = 0; i < MCSM_LAYOUT_COUNT; ++i) {
        McsmControls candidate = *c;
        mcsm_bindings_preset(i, &candidate);
        if (!memcmp(&candidate, c, sizeof(*c))) return i;
    }
    return MCSM_LAYOUT_COUNT;
}

unsigned mcsm_bindings_missing(const McsmControls *c) {
    /* The four choices, and the only way into the pause menu. */
    static const unsigned char needed[] = { MCSM_ACT_A, MCSM_ACT_B, MCSM_ACT_X, MCSM_ACT_Y, MCSM_ACT_START };
    for (unsigned n = 0; n < sizeof(needed); ++n) {
        unsigned src = 0;
        const unsigned count = c->back_touch ? MCSM_SRC_COUNT : MCSM_SRC_BACK_UL;
        while (src < count && c->actions[src] != needed[n]) src++;
        if (src == count) return needed[n];
    }
    return MCSM_ACT_NONE;
}

int mcsm_bindings_back_touch(void) {
    if (!atomic_load_explicit(&g_loaded, memory_order_acquire)) mcsm_bindings_load();
    return atomic_load_explicit(&g_back_touch, memory_order_relaxed);
}

int mcsm_bindings_swap_sticks(void) {
    return atomic_load_explicit(&g_swap_sticks, memory_order_relaxed);
}

static int record_valid(const BindingRecord *r) {
    if (r->magic != BINDINGS_MAGIC || r->version < 2u || r->version > BINDINGS_VERSION) return 0;
    if (r->crc != (uint32_t)mz_crc32(0, (const unsigned char *)r,
                                     offsetof(BindingRecord, crc))) return 0;
    for (unsigned i = 0; i < MCSM_SRC_COUNT; ++i)
        if (r->actions[i] >= MCSM_ACT_COUNT) return 0;
    if (r->back_touch > 1u || r->swap_sticks > 1u || r->reserved[0] || r->reserved[1]) return 0;
    return 1;
}

/* Files from before v3 hold the old shipped choices whether the player made them
 * or not. Select did nothing then, so it takes its new use. The rear pad is
 * switched off only where the shoulders and all four quadrants are as shipped:
 * anything else is a layout somebody made. */
static void new_defaults(BindingRecord *r) {
    if (r->actions[MCSM_SRC_SELECT] == MCSM_ACT_SELECT) r->actions[MCSM_SRC_SELECT] = MCSM_ACT_R3;
    static const unsigned char kept[] = { MCSM_SRC_L, MCSM_SRC_R,
        MCSM_SRC_BACK_UL, MCSM_SRC_BACK_UR, MCSM_SRC_BACK_LL, MCSM_SRC_BACK_LR };
    for (unsigned i = 0; i < sizeof(kept); ++i)
        if (r->actions[kept[i]] != k_defaults[kept[i]]) return;
    r->back_touch = 0;
}

void mcsm_bindings_load(void) {
    if (atomic_exchange_explicit(&g_loaded, 1, memory_order_acq_rel)) return;
    memcpy(g_actions, k_defaults, sizeof(g_actions));
    atomic_store_explicit(&g_back_touch, 0, memory_order_relaxed);
    atomic_store_explicit(&g_swap_sticks, 0, memory_order_relaxed);
    FILE *f = fopen(BINDINGS_PATH, "rb");
    if (!f) { l_info("CONTROLS: no saved bindings; shipped layout in use"); return; }
    /* Read the whole file and size-dispatch, rather than reading sizeof(v2) and
     * calling a v1 file truncated. A v1 record is a complete, valid save. */
    unsigned char raw[sizeof(BindingRecord)];
    const size_t got = fread(raw, 1, sizeof(raw), f);
    const int clean = fgetc(f) == EOF && !ferror(f);
    fclose(f);
    BindingRecord r;
    memset(&r, 0, sizeof(r));
    int ok = 0;
    if (clean && got == sizeof(BindingRecord)) {
        memcpy(&r, raw, sizeof(r));
        ok = record_valid(&r);
    } else if (clean && got == sizeof(BindingRecordV1)) {
        BindingRecordV1 v1;
        memcpy(&v1, raw, sizeof(v1));
        if (v1.magic == BINDINGS_MAGIC && v1.version == 1u &&
            v1.crc == (uint32_t)mz_crc32(0, (const unsigned char *)&v1,
                                         offsetof(BindingRecordV1, crc))) {
            r.magic = v1.magic; r.version = 2u;
            memcpy(r.actions, v1.actions, sizeof(r.actions));
            r.back_touch = 1;   /* v1 predates the switch and ran with it on */
            r.crc = (uint32_t)mz_crc32(0, (const unsigned char *)&r, offsetof(BindingRecord, crc));
            ok = record_valid(&r);
        }
    }
    if (!ok) {
        l_warn("CONTROLS: saved bindings are unreadable or corrupt; shipped layout in use");
        return;
    }
    if (r.version < BINDINGS_VERSION) new_defaults(&r);
    memcpy(g_actions, r.actions, sizeof(g_actions));
    atomic_store_explicit(&g_back_touch, r.back_touch, memory_order_relaxed);
    atomic_store_explicit(&g_swap_sticks, r.swap_sticks, memory_order_relaxed);
    McsmControls live;
    mcsm_bindings_get(&live);
    l_info("CONTROLS: %s layout loaded; rear touch %s; sticks %s",
           mcsm_bindings_layout_name(mcsm_bindings_match(&live)),
           r.back_touch ? "on" : "off", r.swap_sticks ? "swapped" : "normal");
}

int mcsm_bindings_save(const McsmControls *c) {
    if (!c) return 0;
    BindingRecord r;
    memset(&r, 0, sizeof(r));
    r.magic = BINDINGS_MAGIC;
    r.version = BINDINGS_VERSION;
    for (unsigned i = 0; i < MCSM_SRC_COUNT; ++i) {
        if (c->actions[i] >= MCSM_ACT_COUNT) return 0;
        r.actions[i] = c->actions[i];
    }
    r.back_touch = c->back_touch ? 1 : 0;
    r.swap_sticks = c->swap_sticks ? 1 : 0;
    r.crc = (uint32_t)mz_crc32(0, (const unsigned char *)&r, offsetof(BindingRecord, crc));
    /* Publish only what survived a readback, exactly as the preference record
     * does: a half-written file must not become the live layout. */
    if (!file_mkpath(BINDINGS_PATH, 0777)) return 0;
    if (!file_save_atomic(BINDINGS_PATH, (const uint8_t *)&r, sizeof(r))) return 0;
    BindingRecord back;
    FILE *f = fopen(BINDINGS_PATH, "rb");
    int ok = f && fread(&back, 1, sizeof(back), f) == sizeof(back) &&
             fgetc(f) == EOF && !ferror(f) && !memcmp(&back, &r, sizeof(r));
    if (f && fclose(f) != 0) ok = 0;
    if (!ok) { l_warn("CONTROLS: bindings did not read back; keeping the old layout"); return 0; }
    memcpy(g_actions, r.actions, sizeof(g_actions));
    atomic_store_explicit(&g_back_touch, r.back_touch, memory_order_relaxed);
    atomic_store_explicit(&g_swap_sticks, r.swap_sticks, memory_order_relaxed);
    atomic_store_explicit(&g_loaded, 1, memory_order_release);
    return 1;
}

void mcsm_bindings_get(McsmControls *out) {
    if (!out) return;
    if (!atomic_load_explicit(&g_loaded, memory_order_acquire)) mcsm_bindings_load();
    memcpy(out->actions, g_actions, MCSM_SRC_COUNT);
    out->back_touch = (unsigned char)atomic_load_explicit(&g_back_touch, memory_order_relaxed);
    out->swap_sticks = (unsigned char)atomic_load_explicit(&g_swap_sticks, memory_order_relaxed);
}

void mcsm_bindings_defaults(McsmControls *out) {
    if (!out) return;
    memcpy(out->actions, k_defaults, MCSM_SRC_COUNT);
    out->back_touch = 0;
    out->swap_sticks = 0;
}

int mcsm_binding_action(unsigned source) {
    if (source >= MCSM_SRC_COUNT) return MCSM_ACT_NONE;
    const unsigned char a = g_actions[source];
    return a < MCSM_ACT_COUNT ? a : MCSM_ACT_NONE;
}

int mcsm_action_keycode(unsigned action) {
    return action < MCSM_ACT_COUNT ? k_action_keycode[action] : -1;
}

const char *mcsm_binding_source_name(unsigned source) {
    return source < MCSM_SRC_COUNT ? k_source_names[source] : "?";
}

const char *mcsm_binding_action_name(unsigned action) {
    return action < MCSM_ACT_COUNT ? k_action_text[action].name : "?";
}

const char *mcsm_binding_action_help(unsigned action) {
    return action < MCSM_ACT_COUNT ? k_action_text[action].help : "";
}

unsigned mcsm_binding_choice_count(void) { return sizeof(k_choices); }

unsigned mcsm_binding_choice(unsigned index) {
    return index < sizeof(k_choices) ? k_choices[index] : MCSM_ACT_COUNT;
}
