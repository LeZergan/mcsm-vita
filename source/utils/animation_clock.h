#ifndef MCSM_ANIMATION_CLOCK_H
#define MCSM_ANIMATION_CLOCK_H
#include <so_util/so_util.h>

void mcsm_animation_clock_patch(so_module *engine);
void mcsm_audio_stall_policy_patch(so_module *engine);
void mcsm_audio_heartbeat_patch(so_module *engine);
void mcsm_audio_heartbeat_snapshot(unsigned values[7]);
void mcsm_audio_policy_snapshot(unsigned values[5]);
unsigned mcsm_audio_watchdog_paused_heartbeats(void);
void mcsm_animation_clock_begin_frame(void);
void mcsm_animation_clock_observe(float step, float actual);
/* Startup-only native scene lookup optimization; does not change either clock. */
void mcsm_animation_scene_patch(so_module *engine);
/* Startup-only redundant palette initialization/copy removal; math unchanged. */
void mcsm_animation_skin_patch(so_module *engine);
/* Controller-local compressed pose mapping, capacity and decoder-cache repair. */
void mcsm_animation_pose_patch(so_module *engine);
void mcsm_animation_pose_cache_patch(so_module *engine);
void mcsm_animation_transition_patch(so_module *engine);
void mcsm_animation_property_patch(so_module *engine);
/* Startup-only direct native matrix outputs; pose/timing/math unchanged. */
void mcsm_animation_transform_patch(so_module *engine);
/* Power callback safe: only publishes a reset request, never touches engine data. */
void mcsm_animation_clock_reset(void);
int mcsm_animation_clock_repaired(void);
/* Custom voice synchronization is disabled in the native playback baseline. */
int mcsm_animation_voice_sync_allowed(void);
void mcsm_animation_clock_snapshot(unsigned values[7]);
void mcsm_animation_recovery_snapshot(unsigned values[2]);
/* Counters 1..4 are modulo-2^32 microseconds; the reporter takes window deltas. */
enum {
    TIMER_FRAMES, TIMER_WALL_US, TIMER_STEP_US, TIMER_PAUSE_US, TIMER_PAUSE_RETURNED_US,
    TIMER_HITCHES, TIMER_REBASES, TIMER_DISCONTINUITIES, TIMER_HOLD_FRAMES,
    TIMER_MAX_STEP_US, TIMER_HITCH_DROPPED_US, TIMER_COUNTERS
};
void mcsm_game_timer_snapshot(unsigned values[TIMER_COUNTERS]);
#endif
