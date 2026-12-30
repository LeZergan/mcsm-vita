/* Graphics profiles plus persisted language/content preferences. */
#ifndef MCSM_CONFIG_H
#define MCSM_CONFIG_H
typedef struct {
    int  render_w, render_h;
    int  fps_cap;
    int  vsync;
    /* Top mip levels NOT to load, 0-3. See patch_texture_surface_budget. */
    int  texture_skip;
    /* Make the engine's per-frame skeleton guard absolute. See
     * patch_skeleton_frame_guard. */
    int  pose_threads;        /* pose large groups on spare cores (default 1) */
    int  anim_dedupe;
    int  outlines;
    int  shadows;
    int  draw_distance;
    int  skinning_full;
    int  anim_rate;
    int  detail;
    int  render_quality;
    int  gpu_tier;
    char gpu_name[32];
    int  shader_opt;
    int  upscale_nearest;
    int  trophy_test;
    int  fmod_channels;
    int  scene_prio_min;
    int  scene_prio_max;
    int  platform_vita;
    int  blit_flip;
    int  map_buffers;
    int  anim_engine_flags;
    int  nearest_filter;
    int  fbfetch_zero;
    int  mipmaps;
    int  mipmap_min;
    int  downsample_min;
    int  vram_reserve;
    int  gxm_tune;
    int  render_hooks;
    int  keep_resident;
    int  gc_core3;
    int  anim_nonskel;
    int  audio_rate;
    int  prefs_path_patch;
    int  resloc_repair;
    int  prefs_create;
    int  prefs_reload;
    int  user_space_repair;
    int  sim_probes;
    int  dump_shaders;
    int  anim_diag;
    int  clock_adaptive;
    int  clock_mhz;
    int  anim_dt_repair, anim_dt_snap;
    int  vb_ring;
    /* MB of PHYCONT left to the system. See gl_init. Keep new fields last: the
     * linked-ELF gates read this struct by offset. */
    int  phycont_reserve;
    /* Lua script heap in MB, 5 (Android build) or 10 (what Telltale gave its
     * Vita build). 5 unless a diagnostics build finds tune/luaheap_10. */
    int  lua_heap_mb;
    /* Honour the raised thread priority that FMOD and the engine's audio thread
     * ask for (Android nice < 0), the way Telltale's own Vita build placed its
     * audio thread 32 levels above normal. Always on; a diagnostics build turns it
     * off with a tune/audioprio_0 folder (no graphics.txt key). */
    int  audio_priority;
    /* FMOD software (really mixed) voices; 0 = FMOD's own default (64). */
    int  fmod_soft_channels;
    /* Characters shorter than this many screen pixels (of 544 lines) are drawn
     * without their outline, which is about a pixel wide there; it saves one
     * draw per body part. 0 = always outlined, the default: measured in the
     * Episode 1 crowd (2026-12-15), dropping 135 of 158 outlines changed the
     * frame time by nothing (37.3 vs 37.2 ms), the game thread being the limit.
     * A diagnostics build sets it with
     * a tune/farline_<n> folder, or live with the farline-<n> command. */
    int  far_outline_px;
} McsmCfg;
typedef struct {
    char language[16];
    int  chapters[8];
    int  logging;
    int  log_sync;
    int  legacy_touch;
    int  audio_gain;
    char trophy_commid[16];
    int  shoulders;
    int  trophy_setup_ingame;
} McsmGame;
enum { MCSM_SHOULDERS_BINDINGS, MCSM_SHOULDERS_BUMPERS,
       MCSM_SHOULDERS_TRIGGERS, MCSM_SHOULDERS_BOTH };
/* Archive metadata is memoized for the current launch. */
int mcsm_episode_installed(int chapter);
/* Installed, and not switched off in game.txt: what the menu may offer. */
int mcsm_episode_shown(int chapter);
void mcsm_set_boot_arm_target(int mhz);
int mcsm_game_trophy_id_for(const char *name);
int mcsm_flag_raw(const char *file, const char *key, int fallback);
const McsmCfg  *mcsm_cfg(void);
const McsmGame *mcsm_game(void);
#endif
