/*
 * Rebindable physical input -> engine action.
 *
 * The engine only ever sees Android key codes, so a "binding" is just which
 * AKEYCODE a physical control sends. Sixteen sources cover everything the Vita
 * offers that is not an analog stick: the face buttons, both shoulders, START
 * and SELECT, the d-pad, and the four rear-touch quadrants.
 *
 * Stored in its own small checksummed file rather than in the boot preference
 * record, because that record packs its fields into one atomic word and these
 * sixteen five-bit values do not belong there. Read once at boot, before any
 * worker; the accessors are plain array reads with no IO.
 */
#ifndef MCSM_INPUT_BINDINGS_H
#define MCSM_INPUT_BINDINGS_H

enum {
    MCSM_SRC_CROSS, MCSM_SRC_CIRCLE, MCSM_SRC_SQUARE, MCSM_SRC_TRIANGLE,
    MCSM_SRC_L, MCSM_SRC_R, MCSM_SRC_START, MCSM_SRC_SELECT,
    MCSM_SRC_DPAD_UP, MCSM_SRC_DPAD_DOWN, MCSM_SRC_DPAD_LEFT, MCSM_SRC_DPAD_RIGHT,
    MCSM_SRC_BACK_UL, MCSM_SRC_BACK_UR, MCSM_SRC_BACK_LL, MCSM_SRC_BACK_LR,
    MCSM_SRC_COUNT
};

enum {
    MCSM_ACT_NONE,
    MCSM_ACT_A, MCSM_ACT_B, MCSM_ACT_X, MCSM_ACT_Y,
    MCSM_ACT_L1, MCSM_ACT_R1, MCSM_ACT_L2, MCSM_ACT_R2,
    MCSM_ACT_L3, MCSM_ACT_R3,
    MCSM_ACT_START, MCSM_ACT_SELECT,
    MCSM_ACT_UP, MCSM_ACT_DOWN, MCSM_ACT_LEFT, MCSM_ACT_RIGHT,
    MCSM_ACT_COUNT
};

/* The rear touch pad is off as shipped. Everything the game asks for is on the
 * physical buttons: L and R are L1 and R1, button_policy.h lets them do the two
 * jobs the game gave to L2/R2 alone, and Select is R3. With the pad on, every
 * quadrant is a button, so a resting hand is a stuck button. OFF is honoured in
 * poll_touch_back, which releases anything still held before it stops reading.
 *
 * A LAYOUT is a named (actions + rear-touch) pair. It is deliberately NOT
 * stored: the file holds only the sixteen actions and the rear flag, and the
 * layout shown in settings is DERIVED from them by mcsm_bindings_match. Storing
 * both a preset id and the state it expands to is the same two-owners-for-one
 * resource shape that silently underclocked the ARM once already. */
enum {
    MCSM_LAYOUT_DEFAULT,        /* physical buttons only */
    MCSM_LAYOUT_REAR,           /* the same, with L2 R2 L3 R3 on the quadrants */
    MCSM_LAYOUT_TRIGGERS,       /* L/R send L2/R2 */
    MCSM_LAYOUT_COUNT
};
/* Everything the Controls page edits, and everything the file stores. */
typedef struct {
    unsigned char actions[MCSM_SRC_COUNT];
    unsigned char back_touch;   /* 1: the rear pad drives its four quadrants */
    unsigned char swap_sticks;  /* 1: the right stick walks, the left one aims */
} McsmControls;

/* A preset sets the shoulders and the rear-touch switch and resets the other
 * buttons. The confirm button and stick choices are separate rows, so a preset
 * keeps whatever they are set to. */
void mcsm_bindings_preset(unsigned layout,McsmControls *c);
const char *mcsm_bindings_layout_name(unsigned layout);
/* The layout this state matches, or MCSM_LAYOUT_COUNT when it matches none. */
unsigned mcsm_bindings_match(const McsmControls *c);
/* 0: Cross confirms. 1: Circle confirms. 2: neither arrangement. */
unsigned mcsm_bindings_confirm(const McsmControls *c);
void mcsm_bindings_set_confirm(McsmControls *c,unsigned circle);
/* 1 while the rear touch pad drives buttons. */
int mcsm_bindings_back_touch(void);
int mcsm_bindings_swap_sticks(void);
/* The first action the game cannot be played without that nothing sends, or
 * MCSM_ACT_NONE. Rear quadrants count only while rear touch is on. */
unsigned mcsm_bindings_missing(const McsmControls *c);

/* Read the stored bindings. Call once from startup, before worker threads. */
void mcsm_bindings_load(void);
/* Persist and publish. Returns 0 on failure, leaving the live set unchanged. */
int  mcsm_bindings_save(const McsmControls *c);
/* Copy the live set out for editing. */
void mcsm_bindings_get(McsmControls *out);
/* The shipped state, for the settings screen's reset row. */
void mcsm_bindings_defaults(McsmControls *out);

/* Live lookups, safe from the input poll. */
int mcsm_binding_action(unsigned source);
/* The AKEYCODE an action sends, or -1 for the ones with their own route: not
 * used, L1/R1 (latched level) and L2/R2 (analog trigger level). */
int mcsm_action_keycode(unsigned action);

const char *mcsm_binding_source_name(unsigned source);
const char *mcsm_binding_action_name(unsigned action);
/* One line on what the action does in the game. */
const char *mcsm_binding_action_help(unsigned action);
/* Actions offered by the picker, in order. Select and L3 are left out: the game
 * has no use for them. Returns MCSM_ACT_COUNT past the end. */
unsigned mcsm_binding_choice(unsigned index);
unsigned mcsm_binding_choice_count(void);

#endif
