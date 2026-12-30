/* r320: Settings -> Plugins. What the game needs and what helps, checked on
 * this Vita each time the page opens, with the one step that fixes each.
 *
 * kubridge is asked from the kernel (a loaded module is the only proof that
 * it runs). The other plugins are read from the taiHEN config that taiHEN
 * itself uses: ux0:tai/config.txt when it exists, otherwise ur0:tai. A line
 * only counts when it is not a comment and the file it names exists.
 * capUnlocker is proven by asking for the fourth core, as the game does. */
#include "utils/plugins.h"
#include "utils/glutil.h"
#include "utils/utils.h"
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

static char config[16384];

static void config_load(void) {
    static const char *const paths[] = { "ux0:tai/config.txt", "ur0:tai/config.txt" };
    config[0] = 0;
    for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
        FILE *f = fopen(paths[i], "rb");
        if (!f) continue;
        const size_t n = fread(config, 1, sizeof(config) - 1, f);
        fclose(f);
        config[n] = 0;
        return;
    }
}

static int contains_nocase(const char *text, size_t len, const char *word) {
    const size_t n = strlen(word);
    for (size_t i = 0; i + n <= len; ++i)
        if (!strncasecmp(text + i, word, n)) return 1;
    return 0;
}

/* 1: an active line loads a file whose name holds `word` and the file exists.
 * -1: such a line exists but its file is missing. 0: no line. */
static int config_loads(const char *word) {
    int found = 0;
    for (const char *line = config; *line;) {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        const char *next = end ? end + 1 : line + len;
        while (len && (*line == ' ' || *line == '\t')) { ++line; --len; }
        while (len && isspace((unsigned char)line[len - 1])) --len;
        if (len && *line != '#' && *line != '*') {
            const char *leaf = line;
            for (size_t i = 0; i < len; ++i) if (line[i] == '/' || line[i] == ':') leaf = line + i + 1;
            if (contains_nocase(leaf, len - (size_t)(leaf - line), word)) {
                char path[256];
                SceIoStat st;
                if (len >= sizeof(path)) return 1;
                memcpy(path, line, len);
                path[len] = 0;
                if (sceIoGetstat(path, &st) >= 0) return 1;
                found = -1;
            }
        }
        line = next;
    }
    return found;
}

/* The game asks for the fourth core the same way (pthr.c). The thread's own
 * mask is put back, so this page changes nothing. */
static int fourth_core_free(void) {
    const SceUID self = sceKernelGetThreadId();
    const int old = sceKernelGetThreadCpuAffinityMask(self);
    const int ok = sceKernelChangeThreadCpuAffinityMask(self, 0x000F0000) >= 0;
    (void)sceKernelChangeThreadCpuAffinityMask(self, old >= 0 ? old : 0);
    return ok;
}

static const char *loaded_state(int loaded, int listed) {
    return loaded ? "Running" : listed > 0 ? "Restart needed" : listed < 0 ? "File missing" : "Missing";
}

unsigned mcsm_plugins_inspect(McsmPluginRow *rows) {
    config_load();
    unsigned n = 0;

    const int ku_loaded = module_loaded("kubridge");
    rows[n++] = (McsmPluginRow){ "kubridge", loaded_state(ku_loaded, config_loads("kubridge")),
        "Required. The game cannot start without it.",
        ku_loaded ? "" : "Put kubridge.skprx in ur0:tai, add it under *KERNEL in config.txt, then restart the Vita.",
        ku_loaded, 1 };

    const int shader = mcsm_shader_compiler_state();
    rows[n++] = (McsmPluginRow){ "Shader compiler", shader > 0 ? "Installed" : shader < 0 ? "Damaged" : "Missing",
        "Required. libshacccg.suprx turns shaders into Vita code.",
        shader > 0 ? "" : shader < 0 ? "Delete libshacccg.suprx in ur0:data and ur0:data/external, then open ShaRKBR33D once."
                                     : "Install ShaRKBR33D from VitaDB and open it once with Wi-Fi on.",
        shader > 0, 1 };

    const int fd = config_loads("fd_fix") ? config_loads("fd_fix") : config_loads("fdfix");
    const int repatch = config_loads("repatch") > 0;
    rows[n++] = (McsmPluginRow){ "FdFix", fd > 0 ? (repatch ? "Conflict" : "Installed") : fd < 0 ? "File missing" : "Not installed",
        "Suggested. Keeps the game working after the Vita sleeps.",
        fd > 0 ? (repatch ? "FdFix and rePatch do not work together. Turn one off in config.txt." : "")
               : "Put fd_fix.skprx in ur0:tai, add it under *KERNEL in config.txt, then restart the Vita.",
        fd > 0 && !repatch, 0 };

    const int trophies = config_loads("notrpdrm");
    rows[n++] = (McsmPluginRow){ "NoTrpDrm", trophies > 0 ? "Installed" : trophies < 0 ? "File missing" : "Not installed",
        "Suggested. Lets the game unlock trophies.",
        trophies > 0 ? "" : "Put NoTrpDrm.skprx in ur0:tai, add it under *KERNEL in config.txt, then restart the Vita.",
        trophies > 0, 0 };

    const int core = fourth_core_free();
    const int cap = config_loads("capunlock");
    rows[n++] = (McsmPluginRow){ "capUnlocker", core ? "Running" : cap > 0 ? "Restart needed" : cap < 0 ? "File missing" : "Not installed",
        "Suggested. Frees the fourth CPU core: fewer slowdowns.",
        core ? "" : "Put capunlocker.skprx in ur0:tai, add it under *KERNEL in config.txt, then restart the Vita.",
        core, 0 };
    return n;
}

const char *mcsm_plugins_summary(const McsmPluginRow *rows, unsigned count) {
    unsigned missing_required = 0, missing_suggested = 0;
    for (unsigned i = 0; i < count; ++i)
        if (!rows[i].ok) ++*(rows[i].required ? &missing_required : &missing_suggested);
    if (missing_required) return "Could not find a required plugin. See below.";
    if (missing_suggested) return "Ready to play. Suggested plugins can help.";
    return "Everything is ready.";
}
