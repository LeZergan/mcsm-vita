/*
 * Consolidated settings + graphics profiles. See config.h.
 */
#include "utils/config.h"
#include "utils/utils.h"     /* mcsm_open_setting */
#include "utils/logger.h"    /* l_info */

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include "utils/boot_settings.h"
#include "utils/game_data.h"
#include <psp2/io/dirent.h>
#include <psp2/io/stat.h>

static McsmCfg g_cfg;
static atomic_int g_cfg_loaded;
static pthread_once_t cfg_once = PTHREAD_ONCE_INIT;

enum { PROF_QUALITY = 0, PROF_BALANCED, PROF_PERFORMANCE, PROF_BATTERY, PROF_AUTO, PROF_CUSTOM };

/* Copy a graphics.txt/game.txt value into a fixed field, always NUL-terminated.
 *
 * Every call site used to be strncpy(dst, v, sizeof(dst) - 1) against a
 * zero-initialised array, which IS safe -- but GCC cannot see that the final byte
 * stays 0, so -Wall reported truncation at all 22 sites and drowned out anything
 * real. This states the intent once: copy at most cap-1 bytes and terminate,
 * unconditionally. */
static void cfg_set(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    size_t n = 0;
    if (src) { while (n + 1 < cap && src[n]) { dst[n] = src[n]; n++; } }
    dst[n] = 0;
}

static void apply_profile(McsmCfg *c, int prof) {
    /* The PC 1.50 picture and shader bank are the baseline for existing
     * installations, missing settings and the builder's Balanced preset. */
    *c = (McsmCfg){
        .render_w=960, .render_h=544, .fps_cap=30, .vsync=1, .pose_threads=1,
        .outlines=1, .skinning_full=1, .anim_rate=1, .detail=1000,
        .gpu_tier=-1, .render_quality=-1, .shader_opt=2, .clock_mhz=500,
        .mipmap_min=1024, .downsample_min=16384, .vram_reserve=32,
        .gxm_tune=1, .render_hooks=1, .gc_core3=1, .anim_nonskel=-1,
        .vb_ring=1, .anim_dt_repair=1, .phycont_reserve=8, .lua_heap_mb=5, .audio_priority=1, .far_outline_px=0,
        /* Fall back to the Lua repair only when native binding failed. */
        .prefs_create=1, .prefs_reload=1
    };
    extern void vglSetShaderCachePath(const char *path) __attribute__((weak));
    c->blit_flip = &vglSetShaderCachePath == NULL;
    switch (prof) {
    case PROF_QUALITY:
        c->render_w=960; c->render_h=544;
        break;
    case PROF_PERFORMANCE:
        c->render_w=640; c->render_h=362; c->outlines=0;
        c->draw_distance=2500; c->detail=600; c->gpu_tier=0;
        break;
    case PROF_BATTERY:
        c->render_w=576; c->render_h=326; c->outlines=0;
        c->draw_distance=3000; c->detail=700; c->gpu_tier=0;
        c->clock_mhz=444; c->clock_adaptive=1;
        break;
    case PROF_AUTO: c->shadows=1; break;
    default: break;
    }
}

static int parse_bool(const char *v, int dflt) {
    if (!v || !v[0]) return dflt;
    if (!strcmp(v, "on") || !strcmp(v, "1") || !strcmp(v, "true") ||
        !strcmp(v, "yes") || !strcmp(v, "full")) return 1;
    if (!strcmp(v, "off") || !strcmp(v, "0") || !strcmp(v, "false") ||
        !strcmp(v, "no") || !strcmp(v, "reduced")) return 0;
    return dflt;
}

/* Friendly one-word GPU names for graphics.txt. The generic key/value reader
 * intentionally reads a single value token, so exposing raw renderer strings such
 * as "PowerVR SGX 540" would be a trap: only "PowerVR" would reach the engine.
 * Keep the player-facing names short and expand them here. Unknown values retain the preset identity. */
static const char *gpu_name_from_alias(const char *v) {
    if (!v || !v[0]) return v;
    if (!strcmp(v, "sgx540") || !strcmp(v, "fastest")) return "PowerVR SGX 540";
    if (!strcmp(v, "sgx541") || !strcmp(v, "fast"))    return "PowerVR SGX 541";
    if (!strcmp(v, "sgx542") || !strcmp(v, "medium"))  return "PowerVR SGX 542";
    if (!strcmp(v, "sgx543") || !strcmp(v, "quality")) return "PowerVR SGX 543";
    if (!strcmp(v, "sgx543mp") || !strcmp(v, "vita") || !strcmp(v, "original"))
        return "PowerVR SGX 543MP";
    return v;
}

/* Split a "key = value" (or "key value") line; '=' counts as whitespace.
 * Returns 1 and fills k/v on success. */
static int split_kv(const char *line, char *k, int ksz, char *v, int vsz) {
    /* Also runs from the raw flag reader in the logger. Avoid two format
     * parsers per line and never treat the tail of a long key as a value. */
    const char *sep = " \t\r\n\v\f=";
    if (!strncmp(line,"\xef\xbb\xbf",3)) line += 3;
    const char *key = line + strspn(line, sep);
    if (!*key || *key == '#' || *key == ';') return 0;
    const size_t nk = strcspn(key, sep);
    if (!nk || nk >= (size_t)ksz) return 0;
    const char *val = key + nk;
    val += strspn(val, sep);
    const size_t nv = strcspn(val, " \t\r\n\v\f=#;");
    if (!nv || nv >= (size_t)vsz || *val == '#' || *val == ';') return 0;
    memcpy(k, key, nk);
    k[nk] = 0;
    memcpy(v, val, nv);
    v[nv] = 0;
    return 1;
}

/* Keep the preset on malformed overrides. atoi("auto") used to select
 * zero, which can remove the far clip, change compiler settings or hide
 * the world when only one end of a priority range was supplied. */
static int config_number(const char *text, int low, int high, int *out) {
    if (!text || !*text) return 0;
    char *end;
    errno = 0;
    const long value = strtol(text, &end, 10);
    if (errno == ERANGE || end == text || *end || value < low || value > high) return 0;
    *out = (int)value;
    return 1;
}

static int read_config_line(FILE *file, char *line, int capacity) {
    while (fgets(line, capacity, file)) {
        if (strchr(line, '\n') || feof(file)) return 1;
        /* Never treat the continuation of an overlong comment as a key. */
        int ch = fgetc(file);
        if (ch == '\n' || ch == EOF) return 1;
        do { ch = fgetc(file); } while (ch != '\n' && ch != EOF);
    }
    return 0;
}

static void load_cfg(void) {
    char prof[16] = "balanced";
    char res[16] = "", fps[16] = "", vsync[16] = "", outl[16] = "", shad[16] = "";
    char animef[16] = "", nfilt[16] = "", fbz[16] = "", upsc[16] = "", gpu_name[32] = "", dist[16] = "", skin[16] = "", clk[16] = "", arate[16] = "", det[16] = "", rq[16] = "", gt[16] = "", sopt[16] = "", mapb[16] = "", bflip[16] = "", pvita[16] = "", fmodch[16] = "", spmin[16] = "", spmax[16] = "", trtest[16] = "";
    /* Player-facing custom profile bank. These values stay active in graphics.txt,
     * but are copied into the normal override bank only when profile=custom. That
     * makes selecting a stock preset a true one-line operation: the custom panel
     * cannot silently leak into performance/balanced/quality/battery. */
    char cres[16] = "", cfps[16] = "", cvsync[16] = "", coutl[16] = "", cshad[16] = "";
    char cnfilt[16] = "", cfbz[16] = "", cupsc[16] = "", cdist[16] = "", cclk[16] = "", cdet[16] = "", cgt[16] = "", cgpu[32] = "";
    char cmode[16] = "easy", cpicture[16] = "", cmotion[16] = "", ceffects[16] = "", cworld[16] = "", cpower[16] = "";
    char ares[16] = "", afps[16] = "", avsync[16] = "", aoutl[16] = "", ashad[16] = "";
    char anfilt[16] = "", afbz[16] = "", aupsc[16] = "", adist[16] = "", aclk[16] = "", adet[16] = "", agpu[32] = "";
    char aarate[16] = "";
    /* Absorbed one-off settings files (see config.h). */
    char mips[16] = "", mipmin[16] = "", dsmin[16] = "", vramres[16] = "", gxmt[16] = "";
    char rhooks[16] = "", keepres[16] = "", core3[16] = "", anonskel[16] = "";
    char arate_hz[16] = "", dumpsh[16] = "", adiag[16] = "", adtrep[16] = "", adtsnap[16] = "", simprb[16] = "", vbring[16] = "";
    char texskip[16] = "", adedupe[16] = "", posethr[16] = "", physres[16] = "";
    char prefpp[16] = "", reslocr[16] = "", prefcr[16] = "", uspace[16] = "", prefrl[16] = "";

    FILE *f = mcsm_open_setting("graphics.txt", "r");
    if (f) {
        char line[256], k[40], v[64];
        while (read_config_line(f, line, sizeof(line))) {
            if (!split_kv(line, k, sizeof(k), v, sizeof(v))) continue;
            if      (!strcmp(k, "profile"))       cfg_set(prof, sizeof(prof), v);
            else if (!strcmp(k, "custom_mode"))    cfg_set(cmode, sizeof(cmode), v);
            else if (!strcmp(k, "custom_picture")) cfg_set(cpicture, sizeof(cpicture), v);
            else if (!strcmp(k, "custom_motion"))  cfg_set(cmotion, sizeof(cmotion), v);
            else if (!strcmp(k, "custom_effects")) cfg_set(ceffects, sizeof(ceffects), v);
            else if (!strcmp(k, "custom_world"))   cfg_set(cworld, sizeof(cworld), v);
            else if (!strcmp(k, "custom_power"))   cfg_set(cpower, sizeof(cpower), v);
            else if (!strcmp(k, "custom_resolution"))    cfg_set(cres, sizeof(cres), v);
            else if (!strcmp(k, "custom_fps_cap"))       cfg_set(cfps, sizeof(cfps), v);
            else if (!strcmp(k, "custom_vsync"))         cfg_set(cvsync, sizeof(cvsync), v);
            else if (!strcmp(k, "custom_outlines"))      cfg_set(coutl, sizeof(coutl), v);
            else if (!strcmp(k, "custom_shadows"))       cfg_set(cshad, sizeof(cshad), v);
            else if (!strcmp(k, "custom_nearest_filter")) cfg_set(cnfilt, sizeof(cnfilt), v);
            else if (!strcmp(k, "custom_fbfetch_zero"))  cfg_set(cfbz, sizeof(cfbz), v);
            else if (!strcmp(k, "custom_upscale"))       cfg_set(cupsc, sizeof(cupsc), v);
            else if (!strcmp(k, "custom_draw_distance")) cfg_set(cdist, sizeof(cdist), v);
            else if (!strcmp(k, "custom_clock"))         cfg_set(cclk, sizeof(cclk), v);
            else if (!strcmp(k, "custom_detail"))        cfg_set(cdet, sizeof(cdet), v);
            else if (!strcmp(k, "custom_gpu_tier"))      cfg_set(cgt, sizeof(cgt), v);
            else if (!strcmp(k, "custom_gpu") || !strcmp(k, "custom_gpu_name"))
                cfg_set(cgpu, sizeof(cgpu), v);
            else if (!strcmp(k, "advanced_resolution"))    cfg_set(ares, sizeof(ares), v);
            else if (!strcmp(k, "advanced_fps_cap"))       cfg_set(afps, sizeof(afps), v);
            else if (!strcmp(k, "advanced_vsync"))         cfg_set(avsync, sizeof(avsync), v);
            else if (!strcmp(k, "advanced_outlines"))      cfg_set(aoutl, sizeof(aoutl), v);
            else if (!strcmp(k, "advanced_shadows"))       cfg_set(ashad, sizeof(ashad), v);
            else if (!strcmp(k, "advanced_nearest_filter")) cfg_set(anfilt, sizeof(anfilt), v);
            else if (!strcmp(k, "advanced_fbfetch_zero"))  cfg_set(afbz, sizeof(afbz), v);
            else if (!strcmp(k, "advanced_upscale"))       cfg_set(aupsc, sizeof(aupsc), v);
            else if (!strcmp(k, "advanced_draw_distance")) cfg_set(adist, sizeof(adist), v);
            else if (!strcmp(k, "advanced_clock"))         cfg_set(aclk, sizeof(aclk), v);
            else if (!strcmp(k, "advanced_anim_rate"))     cfg_set(aarate, sizeof(aarate), v);
            else if (!strcmp(k, "advanced_detail"))        cfg_set(adet, sizeof(adet), v);
            else if (!strcmp(k, "advanced_gpu"))           cfg_set(agpu, sizeof(agpu), v);
            else if (!strcmp(k, "resolution"))    cfg_set(res, sizeof(res), v);
            else if (!strcmp(k, "fps_cap"))       cfg_set(fps, sizeof(fps), v);
            else if (!strcmp(k, "vsync"))         cfg_set(vsync, sizeof(vsync), v);
            else if (!strcmp(k, "outlines"))      cfg_set(outl, sizeof(outl), v);
            else if (!strcmp(k, "shadows"))       cfg_set(shad, sizeof(shad), v);
            else if (!strcmp(k, "draw_distance")) cfg_set(dist, sizeof(dist), v);
            else if (!strcmp(k, "skinning"))      cfg_set(skin, sizeof(skin), v);
            else if (!strcmp(k, "clock"))         cfg_set(clk, sizeof(clk), v);
            else if (!strcmp(k, "anim_rate"))     cfg_set(arate, sizeof(arate), v);
            /* Absorbed one-off files. Captured here and applied AFTER
             * apply_profile() with every other key -- writing g_cfg directly from
             * this loop would be silently undone, because apply_profile runs after
             * the file is read and re-seeds the whole struct. */
            else if (!strcmp(k, "mipmaps"))        cfg_set(mips, sizeof(mips), v);
            else if (!strcmp(k, "mipmap_min"))     cfg_set(mipmin, sizeof(mipmin), v);
            else if (!strcmp(k, "downsample_min")) cfg_set(dsmin, sizeof(dsmin), v);
            else if (!strcmp(k, "vram_reserve"))   cfg_set(vramres, sizeof(vramres), v);
            else if (!strcmp(k, "gxm_tune"))       cfg_set(gxmt, sizeof(gxmt), v);
            else if (!strcmp(k, "render_hooks"))   cfg_set(rhooks, sizeof(rhooks), v);
            else if (!strcmp(k, "keep_resident"))  cfg_set(keepres, sizeof(keepres), v);
            else if (!strcmp(k, "gc_core3"))       cfg_set(core3, sizeof(core3), v);
            else if (!strcmp(k, "anim_nonskel"))   cfg_set(anonskel, sizeof(anonskel), v);
            else if (!strcmp(k, "audio_rate"))     cfg_set(arate_hz, sizeof(arate_hz), v);
            else if (!strcmp(k, "anim_dt_repair")) cfg_set(adtrep, sizeof(adtrep), v);
            else if (!strcmp(k, "anim_dt_snap"))   cfg_set(adtsnap, sizeof(adtsnap), v);
            else if (!strcmp(k, "vb_ring"))        cfg_set(vbring, sizeof(vbring), v);
            else if (!strcmp(k, "texture_skip"))   cfg_set(texskip, sizeof(texskip), v);
            else if (!strcmp(k, "anim_dedupe"))    cfg_set(adedupe, sizeof(adedupe), v);
            else if (!strcmp(k, "pose_threads"))   cfg_set(posethr, sizeof(posethr), v);
            else if (!strcmp(k, "phycont_reserve")) cfg_set(physres, sizeof(physres), v);
            else if (!strcmp(k, "prefs_path_patch")) cfg_set(prefpp, sizeof(prefpp), v);
            else if (!strcmp(k, "resloc_repair"))   cfg_set(reslocr, sizeof(reslocr), v);
            else if (!strcmp(k, "prefs_create"))   cfg_set(prefcr, sizeof(prefcr), v);
            else if (!strcmp(k, "user_space_repair")) cfg_set(uspace, sizeof(uspace), v);
            else if (!strcmp(k, "prefs_reload"))   cfg_set(prefrl, sizeof(prefrl), v);
            else if (!strcmp(k, "sim_probes"))     cfg_set(simprb, sizeof(simprb), v);
            else if (!strcmp(k, "dump_shaders"))   cfg_set(dumpsh, sizeof(dumpsh), v);
            else if (!strcmp(k, "anim_diag"))      cfg_set(adiag, sizeof(adiag), v);
            else if (!strcmp(k, "detail"))        cfg_set(det, sizeof(det), v);
            else if (!strcmp(k, "render_quality")) cfg_set(rq, sizeof(rq), v);
            else if (!strcmp(k, "gpu_tier"))      cfg_set(gt, sizeof(gt), v);
            else if (!strcmp(k, "gpu_name"))      cfg_set(gpu_name, sizeof(gpu_name), v);
            else if (!strcmp(k, "shader_opt"))    cfg_set(sopt, sizeof(sopt), v);
            else if (!strcmp(k, "map_buffers"))   cfg_set(mapb, sizeof(mapb), v);
            else if (!strcmp(k, "blit_flip"))     cfg_set(bflip, sizeof(bflip), v);
            else if (!strcmp(k, "platform_vita")) cfg_set(pvita, sizeof(pvita), v);
            else if (!strcmp(k, "trophy_test"))   cfg_set(trtest, sizeof(trtest), v);
            else if (!strcmp(k, "fmod_channels"))  cfg_set(fmodch, sizeof(fmodch), v);
            else if (!strcmp(k, "scene_prio_min")) cfg_set(spmin, sizeof(spmin), v);
            else if (!strcmp(k, "scene_prio_max")) cfg_set(spmax, sizeof(spmax), v);
            else if (!strcmp(k, "upscale"))       cfg_set(upsc, sizeof(upsc), v);
            else if (!strcmp(k, "anim_engine_flags")) cfg_set(animef, sizeof(animef), v);
            else if (!strcmp(k, "nearest_filter")) cfg_set(nfilt, sizeof(nfilt), v);
            else if (!strcmp(k, "fbfetch_zero"))  cfg_set(fbz, sizeof(fbz), v);
        }
        fclose(f);
    }

    int p = PROF_BALANCED;
    if      (!strcmp(prof, "quality"))     p = PROF_QUALITY;
    else if (!strcmp(prof, "performance")) p = PROF_PERFORMANCE;
    else if (!strcmp(prof, "battery"))     p = PROF_BATTERY;
    else if (!strcmp(prof, "default"))     p = PROF_BALANCED;
    else if (!strcmp(prof, "balanced"))    p = PROF_BALANCED;
    else if (!strcmp(prof, "auto"))        p = PROF_AUTO;
    else if (!strcmp(prof, "custom"))      p = PROF_CUSTOM;

    /* Activate exactly one self-contained custom panel. custom_mode=easy uses the
     * six grouped word choices; custom_mode=advanced uses the permanently visible
     * raw values. This avoids comment/uncomment mechanics and prevents the inactive
     * block from leaking into the active one. Raw custom_* overrides still come
     * last so an advanced user can replace any grouped choice explicitly. */
    if (p == PROF_CUSTOM) {
        const int advanced_mode = !strcmp(cmode, "advanced");
        if (!advanced_mode) {
            if (cpicture[0]) {
                if      (!strcmp(cpicture, "native"))  cfg_set(res, sizeof(res), "960x544");
                else if (!strcmp(cpicture, "quality")) cfg_set(res, sizeof(res), "800x452");
                else if (!strcmp(cpicture, "sharp"))   cfg_set(res, sizeof(res), "720x408");
                else if (!strcmp(cpicture, "fast"))    cfg_set(res, sizeof(res), "640x362");
                else if (!strcmp(cpicture, "battery")) cfg_set(res, sizeof(res), "576x326");
                else if (!strcmp(cpicture, "low"))     cfg_set(res, sizeof(res), "480x272");
            }
            if (cmotion[0]) {
                if      (!strcmp(cmotion, "smooth")) { cfg_set(fps, sizeof(fps), "30"); cfg_set(vsync, sizeof(vsync), "on"); }
                else if (!strcmp(cmotion, "steady")) { cfg_set(fps, sizeof(fps), "20"); cfg_set(vsync, sizeof(vsync), "on"); }
                else if (!strcmp(cmotion, "low"))    { cfg_set(fps, sizeof(fps), "15"); cfg_set(vsync, sizeof(vsync), "on"); }
            }
            if (ceffects[0]) {
                if      (!strcmp(ceffects, "full"))     { cfg_set(outl, sizeof(outl), "on");  cfg_set(shad, sizeof(shad), "on"); }
                else if (!strcmp(ceffects, "outlines")) { cfg_set(outl, sizeof(outl), "on");  cfg_set(shad, sizeof(shad), "off"); }
                else if (!strcmp(ceffects, "minimal"))  { cfg_set(outl, sizeof(outl), "off"); cfg_set(shad, sizeof(shad), "off"); }
            }
            if (cworld[0]) {
                if      (!strcmp(cworld, "detailed"))   { cfg_set(det, sizeof(det), "1000"); cfg_set(dist, sizeof(dist), "5000"); }
                else if (!strcmp(cworld, "balanced"))  { cfg_set(det, sizeof(det), "800");  cfg_set(dist, sizeof(dist), "3500"); }
                else if (!strcmp(cworld, "fast"))      { cfg_set(det, sizeof(det), "600");  cfg_set(dist, sizeof(dist), "2500"); }
                else if (!strcmp(cworld, "unlimited")) { cfg_set(det, sizeof(det), "1000"); cfg_set(dist, sizeof(dist), "0"); }
            }
            if (cpower[0]) {
                if      (!strcmp(cpower, "performance")) cfg_set(clk, sizeof(clk), "444");
                else if (!strcmp(cpower, "battery"))     cfg_set(clk, sizeof(clk), "adaptive");
            }
            if (cgpu[0]) cfg_set(gpu_name, sizeof(gpu_name), cgpu);
        } else {
            if (ares[0])   cfg_set(res,   sizeof(res),   ares);
            if (afps[0])   cfg_set(fps,   sizeof(fps),   afps);
            if (avsync[0]) cfg_set(vsync, sizeof(vsync), avsync);
            if (aoutl[0])  cfg_set(outl,  sizeof(outl),  aoutl);
            if (ashad[0])  cfg_set(shad,  sizeof(shad),  ashad);
            if (anfilt[0]) cfg_set(nfilt, sizeof(nfilt), anfilt);
            if (afbz[0])   cfg_set(fbz,   sizeof(fbz),   afbz);
            if (aupsc[0])  cfg_set(upsc,  sizeof(upsc),  aupsc);
            if (adist[0])  cfg_set(dist,  sizeof(dist),  adist);
            if (aclk[0])   cfg_set(clk,   sizeof(clk),   aclk);
            if (aarate[0]) cfg_set(arate, sizeof(arate), aarate);
            if (adet[0])   cfg_set(det,   sizeof(det),   adet);
            if (agpu[0])   cfg_set(gpu_name, sizeof(gpu_name), agpu);
        }

        /* Raw overrides intentionally come last. */
        if (cres[0])   cfg_set(res,   sizeof(res),   cres);
        if (cfps[0])   cfg_set(fps,   sizeof(fps),   cfps);
        if (cvsync[0]) cfg_set(vsync, sizeof(vsync), cvsync);
        if (coutl[0])  cfg_set(outl,  sizeof(outl),  coutl);
        if (cshad[0])  cfg_set(shad,  sizeof(shad),  cshad);
        if (cnfilt[0]) cfg_set(nfilt, sizeof(nfilt), cnfilt);
        if (cfbz[0])   cfg_set(fbz,   sizeof(fbz),   cfbz);
        if (cupsc[0])  cfg_set(upsc,  sizeof(upsc),  cupsc);
        if (cdist[0])  cfg_set(dist,  sizeof(dist),  cdist);
        if (cclk[0])   cfg_set(clk,   sizeof(clk),   cclk);
        if (cdet[0])   cfg_set(det,   sizeof(det),   cdet);
        if (cgt[0])    cfg_set(gt,    sizeof(gt),    cgt);
    }

    /* Start from the chosen profile (custom == balanced baseline), THEN let any
     * individual line that's actually present override just that one field. So
     * "profile = balanced" + "shadows = on" works without needing profile=custom
     * — pick a profile, tweak whatever you want. Lines left out keep the profile
     * value. This is the whole knob model; keep it simple. */
    apply_profile(&g_cfg, p == PROF_CUSTOM ? PROF_BALANCED : p);
    {
        char *separator = strpbrk(res, "xX");
        if (separator) {
            *separator = '\0';
            int w, h;
            if (config_number(res, 320, 960, &w) && config_number(separator + 1, 180, 544, &h) && !(w & 1) && !(h & 1)) {
                g_cfg.render_w = w;
                g_cfg.render_h = h;
            }
        }
        config_number(fps, 0, 120, &g_cfg.fps_cap);
        if (vsync[0]) g_cfg.vsync          = parse_bool(vsync, g_cfg.vsync);
        if (outl[0])  g_cfg.outlines       = parse_bool(outl, g_cfg.outlines);
        if (shad[0])  g_cfg.shadows        = parse_bool(shad, g_cfg.shadows);
        if (animef[0]) g_cfg.anim_engine_flags = parse_bool(animef, g_cfg.anim_engine_flags);
        if (nfilt[0]) g_cfg.nearest_filter = parse_bool(nfilt, g_cfg.nearest_filter);
        if (fbz[0])   g_cfg.fbfetch_zero   = parse_bool(fbz, g_cfg.fbfetch_zero);
        int distance;
        if (config_number(dist, 0, 6000, &distance) && (!distance || distance >= 2500))
            g_cfg.draw_distance = distance;
        if (skin[0])  g_cfg.skinning_full  = parse_bool(skin, g_cfg.skinning_full);
        if (!strcmp(clk, "adaptive") || !strcmp(clk, "battery")) {
            g_cfg.clock_adaptive = 1;
        } else if (config_number(clk, 111, 600, &g_cfg.clock_mhz)) {
            g_cfg.clock_adaptive = 0;
        }
        if (p==PROF_CUSTOM) config_number(arate,1,3,&g_cfg.anim_rate);
        config_number(det, 100, 1000, &g_cfg.detail);
        config_number(rq, 0, 15, &g_cfg.render_quality);
        config_number(gt, 0, 3, &g_cfg.gpu_tier);
        const char *gpu=gpu_name_from_alias(gpu_name);
        if (gpu && gpu!=gpu_name)cfg_set(g_cfg.gpu_name,sizeof(g_cfg.gpu_name),gpu);
        config_number(sopt, 0, 4, &g_cfg.shader_opt);
        if (mapb[0])  g_cfg.map_buffers = parse_bool(mapb, g_cfg.map_buffers);
        if (bflip[0]) g_cfg.blit_flip   = parse_bool(bflip, g_cfg.blit_flip);
        if (pvita[0]) g_cfg.platform_vita = parse_bool(pvita, g_cfg.platform_vita);
        /* Absorbed one-off settings files. Ranges match the validation the old
         * per-file readers did, so an out-of-range value keeps the default
         * instead of reaching the GL/kernel call that used to reject it. */
        if (mips[0])     g_cfg.mipmaps       = parse_bool(mips, g_cfg.mipmaps);
        config_number(mipmin, 1, 4096, &g_cfg.mipmap_min);
        config_number(dsmin, 1, 4096, &g_cfg.downsample_min);
        config_number(vramres, 32, 208, &g_cfg.vram_reserve);
        if (gxmt[0])     g_cfg.gxm_tune      = parse_bool(gxmt, g_cfg.gxm_tune);
        if (rhooks[0])   g_cfg.render_hooks  = parse_bool(rhooks, g_cfg.render_hooks);
        if (keepres[0])  g_cfg.keep_resident = parse_bool(keepres, g_cfg.keep_resident);
        if (core3[0])    g_cfg.gc_core3      = parse_bool(core3, g_cfg.gc_core3);
        if (anonskel[0]) g_cfg.anim_nonskel  = parse_bool(anonskel, g_cfg.anim_nonskel);
        config_number(arate_hz, 8000, 48000, &g_cfg.audio_rate);
        if (adtrep[0])   g_cfg.anim_dt_repair = parse_bool(adtrep, g_cfg.anim_dt_repair);
        const int auto_snap = p == PROF_PERFORMANCE && g_cfg.anim_rate == 1 &&
            g_cfg.anim_dt_repair && g_cfg.vsync &&
            (g_cfg.fps_cap == 30 || g_cfg.fps_cap == 60 ||
             g_cfg.fps_cap == 20 || g_cfg.fps_cap == 15);
        if (!adtsnap[0] || !strcmp(adtsnap, "auto")) g_cfg.anim_dt_snap = auto_snap;
        else g_cfg.anim_dt_snap = parse_bool(adtsnap, auto_snap);
        if (vbring[0])   g_cfg.vb_ring        = parse_bool(vbring, g_cfg.vb_ring);
        config_number(texskip, 0, 3, &g_cfg.texture_skip);
        if (adedupe[0])  g_cfg.anim_dedupe    = parse_bool(adedupe, g_cfg.anim_dedupe);
        if (posethr[0])  g_cfg.pose_threads   = parse_bool(posethr, g_cfg.pose_threads);
        config_number(physres, 0, 24, &g_cfg.phycont_reserve);
        if (prefpp[0])   g_cfg.prefs_path_patch = parse_bool(prefpp, g_cfg.prefs_path_patch);
        if (reslocr[0])  g_cfg.resloc_repair    = parse_bool(reslocr, g_cfg.resloc_repair);
        if (prefcr[0])   g_cfg.prefs_create   = parse_bool(prefcr, g_cfg.prefs_create);
        if (uspace[0])   g_cfg.user_space_repair = parse_bool(uspace, g_cfg.user_space_repair);
        if (prefrl[0])   g_cfg.prefs_reload   = parse_bool(prefrl, g_cfg.prefs_reload);
        if (simprb[0])   g_cfg.sim_probes     = parse_bool(simprb, g_cfg.sim_probes);
        if (dumpsh[0])   g_cfg.dump_shaders  = parse_bool(dumpsh, g_cfg.dump_shaders);
        if (adiag[0])    g_cfg.anim_diag     = parse_bool(adiag, g_cfg.anim_diag);
        config_number(trtest, 1, 127, &g_cfg.trophy_test);
        config_number(fmodch, 1, 256, &g_cfg.fmod_channels);
        int scene_min, scene_max;
        if (config_number(spmin, INT_MIN, INT_MAX, &scene_min) &&
            config_number(spmax, INT_MIN, INT_MAX, &scene_max) && scene_min < scene_max) {
            g_cfg.scene_prio_min = scene_min;
            g_cfg.scene_prio_max = scene_max;
        }
        /* "nearest"/"sharp" -> NEAREST; anything else ("linear"/"smooth") -> LINEAR. */
        if (upsc[0]) g_cfg.upscale_nearest = !strcmp(upsc,"nearest") || !strcmp(upsc,"sharp");
    }

    atomic_store_explicit(&g_cfg_loaded, 1, memory_order_release);
#ifdef DEBUG_SOLOADER
    /* Resolution tests: a folder named res_<n>_<w>x<h>; the highest n wins. */
    SceUID tests = sceIoDopen("ux0:data/mcsm/tune");
    if (tests >= 0) {
        SceIoDirent e; unsigned newest = 0, n; int w, h;
        memset(&e, 0, sizeof(e));
        while (sceIoDread(tests, &e) > 0) {
            if (sscanf(e.d_name, "res_%u_%dx%d", &n, &w, &h) == 3 && n >= newest && w >= 320 && w <= 960 && h >= 180 && h <= 544) {
                newest = n; g_cfg.render_w = w; g_cfg.render_h = h;
            }
            /* A/B folders, read at boot: the Lua heap at Telltale's Vita size,
             * and audio threads left at the game's priority. */
            if (!strcmp(e.d_name, "luaheap_10")) g_cfg.lua_heap_mb = 10;
            if (!strcmp(e.d_name, "audioprio_0")) g_cfg.audio_priority = 0;
            { int v; if (sscanf(e.d_name, "fmodsoft_%d", &v) == 1 && v >= 8 && v <= 64) g_cfg.fmod_soft_channels = v; }
            { int v; if (sscanf(e.d_name, "farline_%d", &v) == 1 && v >= 0 && v <= 200) g_cfg.far_outline_px = v; }
            memset(&e, 0, sizeof(e));
        }
        sceIoDclose(tests);
    }
#endif
    l_info("CONFIG(graphics): profile=%s res=%dx%d fps=%d vsync=%d outlines=%d shadows=%d dist=%d skinning=%s anim_rate=1/%d detail=%d/1000 rquality=%d gpu_tier=%d gpu_name=%s shader_opt=%d map_buffers=%d blit_flip=%d platform_vita=%d upscale=%s clock=%s(%dMHz) anim_dedupe=%d texture_skip=%d phycont_reserve=%dMB lua_heap=%dMB audio_priority=%d far_outline=%dpx",
           prof, g_cfg.render_w, g_cfg.render_h, g_cfg.fps_cap, g_cfg.vsync, g_cfg.outlines,
           g_cfg.shadows, g_cfg.draw_distance, g_cfg.skinning_full ? "full" : "reduced", g_cfg.anim_rate, g_cfg.detail, g_cfg.render_quality, g_cfg.gpu_tier, g_cfg.gpu_name[0] ? g_cfg.gpu_name : "(tier)", g_cfg.shader_opt, g_cfg.map_buffers, g_cfg.blit_flip, g_cfg.platform_vita, g_cfg.upscale_nearest ? "nearest" : "linear",
           g_cfg.clock_adaptive ? "adaptive" : "pinned", g_cfg.clock_mhz,
           g_cfg.anim_dedupe, g_cfg.texture_skip, g_cfg.phycont_reserve, g_cfg.lua_heap_mb, g_cfg.audio_priority, g_cfg.far_outline_px);
}

const McsmCfg *mcsm_cfg(void) {
    if (!atomic_load_explicit(&g_cfg_loaded, memory_order_acquire))
        pthread_once(&cfg_once, load_cfg);
    return &g_cfg;
}

/* ---- game.txt (content) ------------------------------------------------ */

static McsmGame g_game;
static atomic_int g_game_loaded;
static pthread_once_t game_once = PTHREAD_ONCE_INIT;

/* Achievement-name -> trophy-id map, absorbed from the old trophies.txt. */
#define GAME_TROPHY_MAP_MAX 128
#define GAME_TROPHY_NAME_MAX 64
typedef struct { char name[GAME_TROPHY_NAME_MAX]; int id; } GameTrophyMapEntry;
static GameTrophyMapEntry g_trophy_map[GAME_TROPHY_MAP_MAX];
static int g_trophy_map_count = 0;

static void trophy_map_add(const char *v) {
    /* `trophy_map = <achievement name>:<id>` -- an achievement name may contain
     * a colon, so split on the LAST one rather than the first. */
    const char *colon = NULL;
    for (const char *p = v; *p; ++p) if (*p == ':') colon = p;
    if (!colon || colon == v || g_trophy_map_count >= GAME_TROPHY_MAP_MAX) return;
    int id;
    if (!config_number(colon + 1, 0, 127, &id)) return;
    GameTrophyMapEntry *e = &g_trophy_map[g_trophy_map_count];
    size_t n = (size_t)(colon - v);
    if (n >= sizeof(e->name)) n = sizeof(e->name) - 1;
    memcpy(e->name, v, n);
    e->name[n] = '\0';
    e->id = id;
    g_trophy_map_count++;
}

int mcsm_game_trophy_id_for(const char *name) {
    if (!name) return -1;
    (void)mcsm_game();   /* ensures game.txt (and the map) has been parsed */
    for (int i = 0; i < g_trophy_map_count; ++i)
        if (!strcmp(g_trophy_map[i].name, name)) return g_trophy_map[i].id;
    return -1;
}

/* Deliberately standalone: no mcsm_open_setting (it logs on failure) and no
 * l_info, so the logger can call this from inside its own mutex without
 * re-entering itself. See the declaration in config.h. */
/* Called at boot before worker threads start. Main's periodic clock maintenance
 * must reuse the accepted target, not retry an unsupported 500 MHz forever. */
void mcsm_set_boot_arm_target(int mhz) {
    (void)mcsm_cfg();
    if (mhz == 444 || mhz == 500) g_cfg.clock_mhz = mhz;
}

/* This accessor also runs under the logger/thread-creation locks: no IO/logging. */
int mcsm_flag_raw(const char *file, const char *key, int fallback) {
    (void)file;
    if(key && !strcmp(key,"logging"))return mcsm_logging_enabled();
    if(key && !strcmp(key,"log_sync"))return 0;
    if(key && !strcmp(key,"gc_core3") && atomic_load_explicit(&g_cfg_loaded,memory_order_acquire))return g_cfg.gc_core3;
    if(key && !strcmp(key,"audio_priority") && atomic_load_explicit(&g_cfg_loaded,memory_order_acquire))return g_cfg.audio_priority;
    return fallback;
}

static void load_game(void) {
    g_game.language[0] = '\0';
    for (int i = 0; i < 8; ++i) g_game.chapters[i] = -1;
    g_game.logging      = 1;
    g_game.log_sync     = 0;
    g_game.legacy_touch = 0;
    g_game.audio_gain   = 100;
    g_game.trophy_setup_ingame = 1;
    g_game.trophy_commid[0] = '\0';
    g_game.shoulders    = MCSM_SHOULDERS_BINDINGS;
    g_trophy_map_count  = 0;

    char chap[64] = "";
    char chov[8][8] = {{0}};                      /* per-chapter override lines (chapter1..8);
                                                   * fully zeroed so a too-long value stays
                                                   * NUL-terminated (strncpy won't add one). */
    FILE *f = mcsm_open_setting("game.txt", "r");
    if (f) {
        char line[256], k[40], v[64];
        while (read_config_line(f, line, sizeof(line))) {
            if (!split_kv(line, k, sizeof(k), v, sizeof(v))) continue;
            if (!strcmp(k, "chapters")) cfg_set(chap, sizeof(chap), v);
            else if (!strcmp(k, "logging"))       g_game.logging      = parse_bool(v, 1);
            else if (!strcmp(k, "log_sync"))      g_game.log_sync     = parse_bool(v, 0);
            else if (!strcmp(k, "legacy_touch"))  g_game.legacy_touch = parse_bool(v, 0);
            else if (!strcmp(k, "audio_gain")) {
                config_number(v, 50, 200, &g_game.audio_gain);
            }
            else if (!strcmp(k, "trophy_commid"))
                cfg_set(g_game.trophy_commid, sizeof(g_game.trophy_commid), v);
            else if (!strcmp(k, "trophy_map"))    trophy_map_add(v);
            else if (!strcmp(k, "trophy_setup_ingame"))
                g_game.trophy_setup_ingame = parse_bool(v, 1);
            else if (!strcmp(k, "shoulders")) {
                if (!strcmp(v, "bumpers") || !strcmp(v, "l1r1") || !strcmp(v, "buttons"))
                    g_game.shoulders = MCSM_SHOULDERS_BUMPERS;
                else if (!strcmp(v, "triggers") || !strcmp(v, "l2r2"))
                    g_game.shoulders = MCSM_SHOULDERS_TRIGGERS;
                else if (!strcmp(v, "both"))
                    g_game.shoulders = MCSM_SHOULDERS_BOTH;
            }
            else if (strlen(k) == 8 && !strncmp(k, "chapter", 7) && k[7] >= '1' && k[7] <= '8')
                cfg_set(chov[k[7] - '1'], sizeof(chov[0]), v);   /* chapterN = on/off/auto */
        }
        fclose(f);
    }

    cfg_set(g_game.language, sizeof(g_game.language), mcsm_language_code());

    /* Global setting. "auto" (and the default when the line is absent) leaves every
     * chapter at -1 = show it only if its data is installed. "all" force-shows all 8.
     * A number list ("1,2,3") force-shows exactly those and hides the rest. */
    if (!strcmp(chap,"all") || (strpbrk(chap,"12345678") && !chap[strspn(chap,"12345678,")])) {
        if (!strcmp(chap, "all")) { for (int i = 0; i < 8; ++i) g_game.chapters[i] = 1; }
        else {
            for (int i = 0; i < 8; ++i) g_game.chapters[i] = 0;  /* listed = show, rest hide */
            for (const char *s = chap; *s; ++s) if (*s >= '1' && *s <= '8') g_game.chapters[*s - '1'] = 1;
        }
    }
    /* Explicit on/off overrides the list. Auto inherits it. */
    for (int i = 0; i < 8; ++i) {
        const char *o = chov[i];
        if      (!o[0]) continue;
        else if (!strcmp(o, "on")  || !strcmp(o, "show") || !strcmp(o, "1") || !strcmp(o, "yes")) g_game.chapters[i] = 1;
        else if (!strcmp(o, "off") || !strcmp(o, "hide") || !strcmp(o, "0") || !strcmp(o, "no"))  g_game.chapters[i] = 0;
        /* auto inherits the global list, including its default auto mode. */
    }

    atomic_store_explicit(&g_game_loaded, 1, memory_order_release);
    l_info("CONFIG(game): language=\"%s\" chapters=%s -> [1:%d 2:%d 3:%d 4:%d 5:%d 6:%d 7:%d 8:%d] (1=show 0=hide -1=auto)",
           g_game.language, chap[0] ? chap : "auto",
           g_game.chapters[0], g_game.chapters[1], g_game.chapters[2], g_game.chapters[3],
           g_game.chapters[4], g_game.chapters[5], g_game.chapters[6], g_game.chapters[7]);
}

const McsmGame *mcsm_game(void) {
    if (!atomic_load_explicit(&g_game_loaded, memory_order_acquire))
        pthread_once(&game_once, load_game);
    return &g_game;
}

int mcsm_episode_installed(int chapter) {
    static _Atomic signed char present[9] = {-1,-1,-1,-1,-1,-1,-1,-1,-1};
    static const char *patterns[] = {
        "MCSM_android_Minecraft10%d_data.ttarch2",
        "MCSM_android-pvr_Minecraft10%d_txmesh.ttarch2",
        "MCSM_android_Minecraft10%d_anichore.ttarch2",
        "MCSM_android_Minecraft10%d_ms.ttarch2",
        "MCSM_android_Minecraft10%d_voice.ttarch2"
    };
    if (chapter < 1 || chapter > 8) return 0;
    if (present[chapter] >= 0) return present[chapter];
    for (unsigned i = 0; i < sizeof(patterns)/sizeof(patterns[0]); ++i) {
        char name[128], path[256];
        snprintf(name, sizeof(name), patterns[i], chapter);
        snprintf(path, sizeof(path), DATA_PATH "assets/%s", name);
        /* Empty/placeholder archives cannot mount. Probe metadata once per boot. */
        struct stat st;
        if (mcsm_data_stat(path, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size <= 16) {
            present[chapter] = 0;
            l_info("EPVIS: chapter %d unavailable: missing/incomplete %s", chapter, name);
            return 0;
        }
    }
    present[chapter] = 1;
    l_info("EPVIS: chapter %d installed (five core archives)", chapter);
    return 1;
}
/* "on" cannot make missing files playable: starting such an episode leaves the
 * menu on an empty screen. */
int mcsm_episode_shown(int chapter) {
    return chapter >= 1 && chapter <= 8 && mcsm_game()->chapters[chapter - 1] != 0 &&
           mcsm_episode_installed(chapter);
}
