#ifndef MCSM_CROWD_PERF_H
#define MCSM_CROWD_PERF_H
#include <so_util/so_util.h>
#include <pthread.h>

enum { CROWD_POSE = 1, CROWD_TLS = 2, CROWD_SLERP = 4, CROWD_CHORE = 8, CROWD_REPEAT = 16, CROWD_SKIN = 32, CROWD_FOCUS = 64, CROWD_LOCKS = 128, CROWD_MESH = 256, CROWD_LOAD = 512, CROWD_WARM = 1024, CROWD_SCRIPT = 2048, CROWD_LATER = 4096, CROWD_SMALL = 8192, CROWD_HOLD = 16384, CROWD_ALL = 32767,
       /* The skinning loops of skin_fast.c instead of the engine's. */
       CROWD_SKINFAST = 1 << 15,
       /* A large mesh is skinned in parts by every thread that has nothing to do. */
       CROWD_SPLIT = 1 << 16,
       /* Which names an archive holds is read from the card once per question. */
       CROWD_NAMES = 1 << 17,
       /* The lights of a model are sorted on the stack instead of in trees. */
       CROWD_LIGHTS = 1 << 18,
       /* No detail level is worked out for textures that are complete. */
       CROWD_DETAIL = 1 << 19,
       /* A model that is left out for its size is not prepared either. */
       CROWD_UNSEEN = 1 << 20,
       /* Bit 21 set (diagnostics): bits 18-20 ask for reports instead.
        * GCPACE is off unless selected or compared. */
       CROWD_GCPACE = 1 << 22,
       /* Skinning goes through the engine's job queue at worker priority, as
        * before r317d, instead of the loader's own two helpers. For A/B. */
       CROWD_SKINLOW = 1 << 23,
       /* Far characters drawn without outline (see far_outline); on when the
        * draw redirect is installed, a bit so the in-play compare can A/B it. */
       CROWD_FARLINE = 1 << 24,
       /* Material specular numbers remembered by their one input (mesh setup at
        * scene loads ran up to 600 pow() calls for each material). */
       CROWD_SPEC = 1 << 25,
       /* Resource names found without copying the list of sets at every level. */
       CROWD_LOCATE = 1 << 26,
       /* Barriers without a purpose taken out of list walks. Decided at start:
        * skip_<n>_<parts> leaves them in, the in-play compare cannot. */
       CROWD_BARRIER = 1 << 27,
       /* A chore sets only the values that can have changed since last time. */
       CROWD_ACTIVE = 1 << 28,
       /* Lists walked every frame are fetched ahead in last frame's order. */
       CROWD_TRAIL = 1 << 29,
       /* One full script collection for a scene change instead of two in a row. */
       CROWD_GCONCE = 1 << 30 };
/* Small engine routines rewritten (pools, archive search, names as text). The
 * clearing loops and the console text are decided at start. */
#define CROWD_ROUTINES (1u << 31)

/* Install once, before the engine starts. Every part checks the exact native
 * code it replaces and leaves the original in place on a mismatch. */
void mcsm_crowd_perf_patch(so_module *engine);
/* The game thread is stopped until the render thread has finished its frames. */
int mcsm_load_waiting(void);
int mcsm_load_trims(void);
/* Diagnostics only: choose which parts run (CROWD_* bits). */
void mcsm_crowd_perf_select(unsigned flags);
void mcsm_crowd_perf_compare(unsigned a, unsigned b);
/* Characters below this radius in pixels are drawn without outline; 0 = off. */
void mcsm_far_outline_px(int px);
/* Engine import: keeps the direct thread-storage slot in step with pthreads. */
int mcsm_setspecific(pthread_key_t key, const void *value);
/* A reused thread block may keep its old thread-local words. Every thread that can enter the engine calls this before anything else. */
void mcsm_thread_storage_reset(void);
void mcsm_lock_identity(int alive);
void pthread_exit_soloader(void *result);
#endif
