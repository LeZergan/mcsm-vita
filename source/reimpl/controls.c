/*
 * Copyright (C) 2025 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "reimpl/controls.h"
#include "utils/logger.h"
#include "utils/dialog.h"
#include "utils/boot_settings.h"

#include <math.h>
#include <string.h>
#include <pthread.h>
#include <psp2/ctrl.h>
#include <psp2/motion.h>
#include <psp2/touch.h>
#include "utils/input_bindings.h"
#include "utils/config.h"
#include <psp2/kernel/clib.h>

static pthread_mutex_t g_controls_mutex = PTHREAD_MUTEX_INITIALIZER;
static int g_dialog_owns_input; /* one snapshot per poll, under the input lock */
static uint32_t dialog_held;
static int boot_touch_wait;
void controls_latch_boot_touch(void) {boot_touch_wait=1;}

void controls_latch_boot_buttons(uint32_t buttons) {
    /* Synchronous launcher only, before any controls worker. Reuse the same
     * per-button release gate; scene changes and controls_init never re-arm it. */
    dialog_held |= buttons;
}

typedef struct AnalogRuntimeState {
    int active;
    float last_x;
    float last_y;
    unsigned polls_since_emit;
} AnalogRuntimeState;

#define ANALOG_MOVE_EPSILON 0.035f
#define ANALOG_MOVE_MAX_SKIP_POLLS 2U
#define ANALOG_ACTIVE_EPSILON 0.050f

static AnalogRuntimeState g_analog_state[2];
static int rear_mid_x = 960, rear_mid_y = 544;

static float clamp_float(float value, float min_value, float max_value) {
    if (value < min_value) {
        return min_value;
    }
    if (value > max_value) {
        return max_value;
    }
    return value;
}

void coord_normalize(float * x, float * y, float deadzone) {
    float magnitude = sqrtf((*x * *x) + (*y * *y));
    if (deadzone < 0.0f) {
        deadzone = 0.0f;
    } else if (deadzone >= 1.0f) {
        deadzone = 0.999f;
    }

    if (!(magnitude > deadzone)) {
        *x = 0;
        *y = 0;
        return;
    }

    const float nx = *x / magnitude;
    const float ny = *y / magnitude;

    if (magnitude > 1.0f) {
        magnitude = 1.0f;
    }

    const float multiplier = ((magnitude - deadzone) / (1.0f - deadzone));
    *x = clamp_float(nx * multiplier, -1.0f, 1.0f);
    *y = clamp_float(ny * multiplier, -1.0f, 1.0f);
}

static void analog_suppress_center_noise(float *x, float *y) {
    const float magnitude = sqrtf((*x * *x) + (*y * *y));
    if (magnitude < ANALOG_ACTIVE_EPSILON) {
        *x = 0.0f;
        *y = 0.0f;
    }
}

void controls_init() {
    // Enable analog sticks and touchscreen
    sceCtrlSetSamplingModeExt(SCE_CTRL_MODE_ANALOG_WIDE);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, 1);
    /* REAR panel drives the stick clicks the Vita has no buttons for (L3/R3).
     * The front panel is gameplay input, so it cannot be reused for this. */
    sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, 1);

    SceTouchPanelInfo rear;
    if (sceTouchGetPanelInfo(SCE_TOUCH_PORT_BACK, &rear) >= 0 &&
        rear.maxAaX > rear.minAaX && rear.maxAaY > rear.minAaY) {
        rear_mid_x = (rear.minAaX + rear.maxAaX) / 2;
        rear_mid_y = (rear.minAaY + rear.maxAaY) / 2;
    }
    l_info("INPUT: physical=L1/R1 rear=top L2/R2,bottom L3/R3 split=%d,%d",
           rear_mid_x, rear_mid_y);

    // Enable accelerometer
    sceMotionStartSampling();
}

void poll_touch();
void poll_touch_back();
void poll_pad();

void poll_stick(ControlsStickId which, float raw_x, float raw_y, float * readings_x, float * readings_y, float deadzone);

void controls_poll() {
    pthread_mutex_lock(&g_controls_mutex);
    g_dialog_owns_input = mcsm_ime_blocks_input() || mcsm_settings_blocks_input();
    /* Same reasoning as the sampling-mode re-assert in poll_pad(): touch sampling is
     * process-global state that controls_init() enabled exactly once, and a common
     * dialog / PS-button overlay / resume can hand it back disabled. This game is
     * driven almost entirely by touch, so losing it is worse than losing the sticks;
     * enabling an already-enabled port is a no-op, and a dialog reading touch for
     * itself is unaffected by us keeping OUR sampling on. Two syscalls per poll. */
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, 1);
    /* Nothing reads the rear port while rear touch is off, so do not re-enable
     * its sampling either -- one fewer syscall per poll, and the pad stops
     * waking for a hand that is only holding the console. */
    if (mcsm_bindings_back_touch()) sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, 1);
    poll_touch();
    poll_touch_back();
    poll_pad();
    pthread_mutex_unlock(&g_controls_mutex);
}

/* Four rear buttons. Aggregate all contacts before reporting: lifting one of two
 * fingers in a zone must not release its button. Held contacts stay held, so a
 * 30 Hz game can observe them rather than missing a one-poll pulse.
 *
 * ACTIONS ARE LEVELS, NOT EDGES. Two controls may share an action, so the rear
 * quadrants only report which actions they hold; poll_pad adds the buttons and
 * shoulders and sends one press when the first goes down and one release when the
 * last comes up. Runs before poll_pad inside one controls_poll, under
 * g_controls_mutex. */
static unsigned g_rear_actions;

void poll_touch_back(void) {
    static unsigned missed;
    static int wait_for_release;
    /* Zone order is UL, UR, LL, LR -- the same order as the rear sources in
     * input_bindings.h, so the quadrant index IS the binding index. */
    static const unsigned zone_source[4] = {
        MCSM_SRC_BACK_UL, MCSM_SRC_BACK_UR, MCSM_SRC_BACK_LL, MCSM_SRC_BACK_LR };
    SceTouchData back = {0};
    /* OFF still reports no contacts, so anything held at the moment it was turned
     * off is released instead of staying down forever. */
    const int rear_on = mcsm_bindings_back_touch();
    const int sample_valid = rear_on && sceTouchPeek(SCE_TOUCH_PORT_BACK, &back, 1) > 0;
    if (!rear_on) { missed = 0; back.reportNum = 0; goto emit; }
    if (!sample_valid) {
        if (++missed < 15u && !g_dialog_owns_input) return;
        memset(&back, 0, sizeof(back));
        missed = 15u;
    } else missed = 0;
    if (g_dialog_owns_input) wait_for_release = 1;
    if (wait_for_release) {
        if (sample_valid && !g_dialog_owns_input && !back.reportNum) wait_for_release = 0;
        back.reportNum = 0;
    }
emit:;
    unsigned actions = 0;
    for (unsigned i = 0; i < back.reportNum && i < SCE_TOUCH_MAX_REPORT; ++i) {
        unsigned zone = (back.report[i].x >= rear_mid_x ? 1u : 0u) |
                        (back.report[i].y >= rear_mid_y ? 2u : 0u);
        actions |= 1u << mcsm_binding_action(zone_source[zone]);
    }
    g_rear_actions = actions;
}

SceTouchData touch;
SceTouchData touch_old;

void poll_touch() {
    static int wait_for_release;
    /* A failed peek leaves `touch` holding the PREVIOUS poll's contents, which
     * this function would then diff against touch_old as if it were fresh --
     * re-reporting stale fingers, or (worse) never producing the UP that frees a
     * slot in the engine-facing table. Bail instead: skipping a poll is harmless,
     * inventing input is not. */
    static unsigned missed_samples;
    const int sample_valid = sceTouchPeek(SCE_TOUCH_PORT_FRONT, &touch, 1) > 0;
    if (!sample_valid) {
        if (++missed_samples < 15u && !g_dialog_owns_input) return;
        /* Release stale contacts after sustained loss; never replay old data. */
        memset(&touch, 0, sizeof(touch));
        missed_samples = 15u;
    } else missed_samples = 0;

    if (touch.reportNum > SCE_TOUCH_MAX_REPORT) touch.reportNum = SCE_TOUCH_MAX_REPORT;

    /* Release any game contact once when the keyboard takes ownership, then
     * ignore its touches until all fingers have left the screen. */
    if (g_dialog_owns_input || boot_touch_wait) wait_for_release = 1;
    if (wait_for_release) {
        if (sample_valid && !g_dialog_owns_input && !touch.reportNum) {
            wait_for_release = 0;boot_touch_wait=0;
        }
        touch.reportNum = 0;
    }
    for (int i = 0; i < touch.reportNum; i++) {
        float x = (float) touch.report[i].x * 960.f / 1920.0f;
        float y = (float) touch.report[i].y * 544.f / 1088.0f;

        // Check if the finger was down before to distinguish between the Move and Down events
        int old_index = -1;

        if (touch_old.reportNum > 0) {
            for (int j = 0; j < touch_old.reportNum; j++) {
                if (touch.report[i].id == touch_old.report[j].id) {
                    old_index = j;
                    break;
                }
            }
        }

        if (old_index < 0) {
            controls_handler_touch(touch.report[i].id, x, y, CONTROLS_ACTION_DOWN);
        } else {
            const float old_x = (float) touch_old.report[old_index].x * 960.f / 1920.0f;
            const float old_y = (float) touch_old.report[old_index].y * 544.f / 1088.0f;
            if (fabsf(x - old_x) >= 1.0f || fabsf(y - old_y) >= 1.0f) {
                controls_handler_touch(touch.report[i].id, x, y, CONTROLS_ACTION_MOVE);
            }
        }
    }

    for (int i = 0; i < touch_old.reportNum; i++) {
        int finger_up = 1;

        for (int j = 0; j < touch.reportNum; j++) {
            if (touch.report[j].id == touch_old.report[i].id ) {
                finger_up = 0;
                break;
            }
        }

        if (finger_up == 1) {
            float x = (float) touch_old.report[i].x * 960.f / 1920.0f;
            float y = (float) touch_old.report[i].y * 544.f / 1088.0f;

            controls_handler_touch(touch_old.report[i].id, x, y, CONTROLS_ACTION_UP);
        }
    }

    sceClibMemcpy(&touch_old, &touch, sizeof(touch));
}

/* Physical source -> the pad bits that mean "this control is down". The shoulders
 * are not here: game.txt and the SELECT chord can route them differently. */
static const struct { unsigned source, mask; } pad_sources[] = {
        { MCSM_SRC_DPAD_UP,    SCE_CTRL_UP },
        { MCSM_SRC_DPAD_DOWN,  SCE_CTRL_DOWN },
        { MCSM_SRC_DPAD_LEFT,  SCE_CTRL_LEFT },
        { MCSM_SRC_DPAD_RIGHT, SCE_CTRL_RIGHT },
        { MCSM_SRC_CROSS,      SCE_CTRL_CROSS },
        { MCSM_SRC_CIRCLE,     SCE_CTRL_CIRCLE },
        { MCSM_SRC_SQUARE,     SCE_CTRL_SQUARE },
        { MCSM_SRC_TRIANGLE,   SCE_CTRL_TRIANGLE },
        { MCSM_SRC_START,      SCE_CTRL_START },
        { MCSM_SRC_SELECT,     SCE_CTRL_SELECT },
};

uint32_t old_buttons = 0, current_buttons = 0;

float analog_lx[3] = { 0 };
float analog_ly[3] = { 0 };
float analog_rx[3] = { 0 };
float analog_ry[3] = { 0 };

void poll_pad() {
    SceCtrlData pad = {0};

    /* ★ RE-ASSERT THE ANALOG SAMPLING MODE EVERY POLL. This is the fix for "the
     * sticks work, then stop working".
     *
     * sceCtrlSetSamplingModeExt() is PROCESS-GLOBAL state, and controls_init() set it
     * exactly once at boot. Anything that takes the controller away and hands it back
     * restores the SYSTEM default (digital), not ours -- and this port opens two
     * common dialogs that do precisely that: the trophy setup dialog on first
     * registration (utils/trophies.c) and the save-rename IME on SELECT
     * (utils/dialog.c). The PS-button overlay and a suspend/resume cycle are the same
     * story. Once the mode is lost, sceCtrlPeekBufferPositiveExt2 reports every axis
     * at dead centre (128) forever, so the sticks are silently, permanently dead while
     * the buttons -- which do not need the extended mode -- keep working. That is
     * exactly the reported symptom, and it is why it seemed intermittent: it depended
     * on whether you had opened a dialog yet.
     *
     * Re-asserting is idempotent and costs one syscall per poll on a dedicated 60Hz
     * input thread -- ~60/second, against the ~47,000/second this pass just removed
     * from the buffer path. Cheap enough that "make it impossible to lose" beats any
     * cleverer detection.
     *
     * The call returns the PREVIOUS mode, so it also tells us when something really
     * did steal it. Logged once, because if this hypothesis is wrong the log will say
     * so instead of silently claiming a fix. */
    {
        const int rc = sceCtrlSetSamplingModeExt(SCE_CTRL_MODE_ANALOG_WIDE);
        /* Report the raw return ONCE, without interpreting it. sceCtrlSetSamplingMode
         * is widely said to return the PREVIOUS mode, but psp2/ctrl.h documents no
         * return value at all -- so a log line claiming "the mode had been reset to N"
         * would be asserting a contract this header does not state. One factual line
         * settles it from a real device instead: if it is the previous mode, a healthy
         * first poll reads 2 (ANALOG_WIDE, set by controls_init) and anything else
         * means something took the pad. The re-assert above does not depend on any of
         * this -- it is unconditional and idempotent. */
        static int s_reported = 0;
        if (!s_reported) {
            s_reported = 1;
            l_info("INPUT: ctrl sampling mode re-asserted every poll; first call "
                   "returned %d (expected 2 = ANALOG_WIDE if this returns the "
                   "previous mode)", rc);
        }
    }

    /* ☠ CHECK THE PEEK. `pad` is an uninitialised stack struct, and this call's
     * return value was being discarded -- so any failed peek fed STACK GARBAGE
     * straight into the input system: pad.buttons became a random bitmask (spurious
     * presses AND releases, since the code diffs against the previous frame) and
     * pad.lx/ly/rx/ry became random stick deflections. That is "the controls act
     * weird sometimes" exactly.
     *
     * poll_touch() twenty lines below already got this right, and its comment states
     * the rule this path was missing: skipping a poll is harmless, inventing input is
     * not. Same rule, same fix. */
    static unsigned missed_samples;
    int samples = sceCtrlPeekBufferPositiveExt2(0, &pad, 1);
    if (samples <= 0) {
        /* The basic API remains usable when the extended path is unavailable. */
        sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
        samples = sceCtrlPeekBufferPositive(0, &pad, 1);
    }
    if (samples <= 0) {
        if (++missed_samples < 15u && !g_dialog_owns_input) return;
        memset(&pad, 0, sizeof(pad));
        pad.lx = pad.ly = pad.rx = pad.ry = 128;
        missed_samples = 15u;
    } else missed_samples = 0;
    const int sample_valid = samples > 0;

    if(mcsm_settings_blocks_input())g_dialog_owns_input=1;

    /* The keyboard's Done/Cancel press must never become a fresh menu press
     * on dismissal. Latch physical holds until their release, including sticks. */
    static int wait_stick[2];
    if (g_dialog_owns_input) {
        /* A failed dialog read cannot tell which physical button dismisses it.
         * Latch unknown holds until a valid sample proves each one released. */
        dialog_held |= sample_valid ? pad.buttons | current_buttons : UINT32_MAX;
        wait_stick[0] = wait_stick[1] = 1;
    }
    /* Synthetic neutral releases stale game state, but cannot prove that the
     * physical Done/Cancel button or stick has actually been released. */
    if (sample_valid) dialog_held &= pad.buttons;
    pad.buttons = g_dialog_owns_input ? 0 : pad.buttons & ~dialog_held;
    for (unsigned stick = 0; stick < 2; ++stick) {
        unsigned char *x = stick ? &pad.rx : &pad.lx;
        unsigned char *y = stick ? &pad.ry : &pad.ly;
        if (wait_stick[stick]) {
            int dx = (int)*x - 128, dy = (int)*y - 128;
            if (sample_valid && !g_dialog_owns_input && dx*dx + dy*dy < 24*24) wait_stick[stick] = 0;
            *x = *y = 128;
        }
    }

    // Gamepad buttons
    old_buttons = current_buttons;
    current_buttons = pad.buttons;
    const int shoulder_down[2] = {
        (current_buttons & (SCE_CTRL_LTRIGGER | SCE_CTRL_L1)) != 0,
        (current_buttons & (SCE_CTRL_RTRIGGER | SCE_CTRL_R1)) != 0 };
    /* Keep a single route per poll. A chord is consumed until release. Never
     * switch while the other shoulder is held, which would strand its key. */
    static int temporary_mode, consumed_side = -1;
    const unsigned masks[2]={SCE_CTRL_LTRIGGER | SCE_CTRL_L1, SCE_CTRL_RTRIGGER | SCE_CTRL_R1};
    if (consumed_side >= 0 && !shoulder_down[consumed_side]) consumed_side=-1;
    if ((current_buttons & SCE_CTRL_SELECT) && consumed_side < 0 &&
        !(old_buttons & (masks[0] | masks[1])) && shoulder_down[0] != shoulder_down[1]) {
        consumed_side=shoulder_down[1];
        const int chosen=consumed_side ? MCSM_SHOULDERS_TRIGGERS : MCSM_SHOULDERS_BUMPERS;
        temporary_mode=temporary_mode==chosen ? 0 : chosen;
    }
    const int mode=temporary_mode ? temporary_mode : mcsm_game()->shoulders;
    unsigned want = g_rear_actions;
    for (unsigned side=0;side<2;side++) {
        if(!shoulder_down[side] || consumed_side==(int)side)continue;
        if(mode==MCSM_SHOULDERS_BINDINGS) {
            want |= 1u << mcsm_binding_action(side ? MCSM_SRC_R : MCSM_SRC_L);
        } else {
            if(mode!=MCSM_SHOULDERS_TRIGGERS)want |= 1u << (side ? MCSM_ACT_R1 : MCSM_ACT_L1);
            if(mode!=MCSM_SHOULDERS_BUMPERS)want |= 1u << (side ? MCSM_ACT_R2 : MCSM_ACT_L2);
        }
    }
    for (unsigned i = 0; i < sizeof(pad_sources) / sizeof(pad_sources[0]); i++)
        if (current_buttons & pad_sources[i].mask)
            want |= 1u << mcsm_binding_action(pad_sources[i].source);

    /* L1/R1 keep their own latch in main.c, which compares levels and recovers an
     * edge missed across a suspend. L2/R2 reach the engine as SDL trigger axes and
     * need their released baseline repeated, because SDL can reopen the virtual
     * joystick after an earlier edge was sent. */
    #define HOLDS(action) ((want >> (action)) & 1u)
    controls_shoulder_level_sync(HOLDS(MCSM_ACT_L1), HOLDS(MCSM_ACT_R1),
                                 AKEYCODE_BUTTON_L1, AKEYCODE_BUTTON_R1);
    controls_trigger_level_sync(HOLDS(MCSM_ACT_L2), HOLDS(MCSM_ACT_R2));
    #undef HOLDS

    /* Everything else is one press and one release per action. Releases go first, so
     * moving between two controls that do opposite things never overlaps them. */
    static unsigned sent;
    for (unsigned action = 1; action < MCSM_ACT_COUNT; action++)
        if ((sent & ~want) >> action & 1u) {
            const int key = mcsm_action_keycode(action);
            if (key >= 0) controls_handler_key(key, CONTROLS_ACTION_UP);
        }
    for (unsigned action = 1; action < MCSM_ACT_COUNT; action++)
        if ((want & ~sent) >> action & 1u) {
            const int key = mcsm_action_keycode(action);
            if (key >= 0) controls_handler_key(key, CONTROLS_ACTION_DOWN);
        }
    sent = want;

    // Analog sticks
    const int swap = mcsm_bindings_swap_sticks();
    poll_stick(CONTROLS_STICK_LEFT, (float)(swap ? pad.rx : pad.lx), (float)(swap ? pad.ry : pad.ly),
               analog_lx, analog_ly, LEFT_ANALOG_DEADZONE);
    poll_stick(CONTROLS_STICK_RIGHT, (float)(swap ? pad.lx : pad.rx), (float)(swap ? pad.ly : pad.ry),
               analog_rx, analog_ry, RIGHT_ANALOG_DEADZONE);
}

void poll_stick(ControlsStickId which, float raw_x, float raw_y, float * readings_x, float * readings_y, float deadzone) {
    readings_x[0] = (raw_x - 128.0f) / 127.0f;
    readings_y[0] = (raw_y - 128.0f) / 127.0f;

    coord_normalize(&readings_x[0], &readings_y[0], deadzone);
    analog_suppress_center_noise(&readings_x[0], &readings_y[0]);

    const unsigned state_index = (which == CONTROLS_STICK_RIGHT) ? 1U : 0U;
    AnalogRuntimeState *state = &g_analog_state[state_index];
    const float x = readings_x[0];
    const float y = readings_y[0];
    const int centered = (x == 0.0f && y == 0.0f);

    if (centered) {
        if (state->active) {
            controls_handler_analog(which, 0.0f, 0.0f, CONTROLS_ACTION_UP);
        }
        state->active = 0;
        state->last_x = 0.0f;
        state->last_y = 0.0f;
        state->polls_since_emit = 0;
    } else if (!state->active) {
        controls_handler_analog(which, x, y, CONTROLS_ACTION_DOWN);
        state->active = 1;
        state->last_x = x;
        state->last_y = y;
        state->polls_since_emit = 0;
    } else {
        state->polls_since_emit++;
        if (fabsf(x - state->last_x) >= ANALOG_MOVE_EPSILON ||
            fabsf(y - state->last_y) >= ANALOG_MOVE_EPSILON ||
            state->polls_since_emit >= ANALOG_MOVE_MAX_SKIP_POLLS) {
            controls_handler_analog(which, x, y, CONTROLS_ACTION_MOVE);
            state->last_x = x;
            state->last_y = y;
            state->polls_since_emit = 0;
        }
    }

    readings_x[2] = readings_x[1];
    readings_y[2] = readings_y[1];
    readings_x[1] = readings_x[0];
    readings_y[1] = readings_y[0];
}
