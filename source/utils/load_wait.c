/*
 * Sound preloads without waiting.
 *
 * Before a conversation the game names every sound file it will need to the
 * sound thread, one message at a time, and each time waited until the thread
 * had taken the message. The thread loads a sound between two messages, so the
 * game stood still for the whole list: about two seconds of every episode
 * start was spent asleep here. Nothing is returned for this message; the sound
 * thread only adds it to its own list.
 *
 * Now the message stays in the queue the game was already writing to. It goes
 * out with the next message that is sent, in the same order, or at the end of
 * the frame. Everything that needs an answer still waits, and so does this
 * one when the queue (fixed size) is nearly full.
 */
#include "load_wait.h"
#include "logger.h"
#include <kubridge/kubridge.h>
#include <string.h>

extern uintptr_t so_alloc_arena(so_module *, uintptr_t, uintptr_t, size_t);

typedef struct { void *data; uint32_t room, used; } Queue;
typedef struct { Queue *writing; } Transport;
#define SPARE 1024u /* larger than any other message sent this way */

static int (*ready)(Transport *);
static int (*send)(Transport *);
static void (*signal_event)(void *);
static void (*send_and_wait)(Transport *, void *);
static Transport *waiting;
static void *waiting_event;
#ifdef DEBUG_SOLOADER
static uint32_t n_sent, n_queued, n_full;
#endif

static void queue_preload(Transport *t, void *event) {
    const Queue *q = t->writing;
    if (ready(t)) {
        send(t);
        signal_event(event);
        waiting = NULL;
#ifdef DEBUG_SOLOADER
        ++n_sent;
#endif
    } else if (q->room < SPARE * 2u || q->used + SPARE > q->room) {
        send_and_wait(t, event);
        waiting = NULL;
#ifdef DEBUG_SOLOADER
        ++n_full;
#endif
    } else {
        waiting = t;
        waiting_event = event;
#ifdef DEBUG_SOLOADER
        ++n_queued;
#endif
    }
}

void mcsm_load_wait_frame(void) {
    if (waiting) {
        if (!waiting->writing->used) waiting = NULL; /* went out with another message */
        else if (ready(waiting)) {
            send(waiting);
            signal_event(waiting_event);
            waiting = NULL;
        }
    }
#ifdef DEBUG_SOLOADER
    if (n_sent + n_queued + n_full && !waiting) {
        l_info("LOADWAIT: sound preloads: %u sent, %u queued, %u waited for room", n_sent, n_queued, n_full);
        n_sent = n_queued = n_full = 0;
    }
#endif
}

void mcsm_load_wait_patch(so_module *m) {
    static int installed;
    if (!m || installed) return;
    const uintptr_t t = m->text_base, at = t + 0x9214fcu;
    /* QueueSoundDataForPreload's call, then the code it stands between and the
     * four functions used here. */
    static const uint32_t expect[][2] = {
        { 0x9214fcu, 0xebfffe5eu }, { 0x9214f4u, 0xe1a00005u }, { 0x9214f8u, 0xe2841e4fu }, { 0x921500u, 0xe28dd024u },
        { 0x92efe0u, 0xe590000cu }, { 0x92f044u, 0xe92d4038u }, { 0x58529cu, 0xe92d4010u }, { 0x920e7cu, 0xe92d4070u },
        { 0x92eec8u, 0xe590c008u }, { 0x92eed4u, 0xe590e004u },
    };
    int ok = 1;
    for (unsigned i = 0; i < sizeof(expect) / sizeof(*expect); ++i) ok &= *(const uint32_t *)(t + expect[i][0]) == expect[i][1];
    const uintptr_t island = ok ? so_alloc_arena(m, 0, at, 8) : 0;
    const intptr_t d = (intptr_t)island - (intptr_t)at - 8;
    if (!island || (island & 3u) || d < -33554432 || d > 33554428) {
        _log_print(LT_WARN, "LOADWAIT: engine code not as expected; original waits kept");
        return;
    }
    ready = (int (*)(Transport *))(t + 0x92efe0u);
    send = (int (*)(Transport *))(t + 0x92f044u);
    signal_event = (void (*)(void *))(t + 0x58529cu);
    send_and_wait = (void (*)(Transport *, void *))(t + 0x920e7cu);
    const uint32_t code[2] = { 0xe51ff004u, (uint32_t)(uintptr_t)queue_preload }; /* ldr pc, [pc, #-4] */
    const uint32_t call = 0xeb000000u | (((uint32_t)d >> 2) & 0xffffffu);
    kuKernelCpuUnrestrictedMemcpy((void *)island, code, sizeof(code));
    kuKernelFlushCaches((void *)island, sizeof(code));
    kuKernelCpuUnrestrictedMemcpy((void *)at, &call, sizeof(call));
    kuKernelFlushCaches((void *)at, sizeof(call));
    installed = 1;
    _log_print(LT_INFO, "LOADWAIT: sound preloads no longer wait");
}
