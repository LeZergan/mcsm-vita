/* Diagnostics-only sampling profiler and live A/B switches.
 *
 * Section timers said WHICH phase of a crowd frame is slow (skeletal update,
 * 15-18 ms) but never which function inside it, and the PMU needs a kernel
 * plugin. The kernel does export suspend/context/resume to user code for its
 * script VM; that is enough for a real sampling profiler: stop a thread, read
 * its registers and the return addresses on its stack, let it go.
 *
 * Nothing here runs until a command folder asks for it, and none of it is
 * compiled into production builds.
 */
#ifdef DEBUG_SOLOADER
#include "utils/cpu_sampler.h"
#include "utils/crowd_perf.h"
#include "utils/logger.h"
#include "utils/launch_state.h"
#include "utils/perf_trace.h"
#include <kubridge.h>
#include <psp2/io/devctl.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/display.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <so_util/so_util.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int sceKernelSuspendThreadForVM(SceUID tid);
int sceKernelResumeThreadForVM(SceUID tid);
/* Not in the SDK; layout as established by the Vita3K hardware autotests. */
typedef struct { uint32_t size, cpsr, reg[16], tpidrurw, teehbr, sb, st; } ThreadRegisters;
int sceKernelGetThreadContextForVM(SceUID tid, ThreadRegisters *cpu, void *vfp);

extern so_module so_mod_gameengine;
extern int g_mcsm_game_tid;
void mcsm_live_anim_dedupe(int on);

#define MAX_THREADS 48
#define STACK_WORDS 14
#define SCAN_WORDS  1200
#define MAX_SAMPLES 14000
#define LUA_WORDS   3
typedef struct { uint32_t thread, pc, lr, stack[STACK_WORDS], script[LUA_WORDS]; } Sample;

/* Which script function is running: the innermost script thread whose address is
 * on the stack, then its call list. Plain Lua 5.2 with 8-byte values. */
static uint32_t lua_low, lua_high, lua_global;
static int lua_word(uint32_t p, uint32_t *out) {
    if ((p & 3u) || p < lua_low || p >= lua_high) return 0;
    *out = *(const volatile uint32_t *)(uintptr_t)p;
    return 1;
}
static void lua_find(void) {
    if (lua_global) return;
    void *(*state)(void) = (void *(*)(void))so_symbol(&so_mod_gameengine, "_ZN13ScriptManager8GetStateEv");
    void *main_state = state ? state() : NULL;
    SceKernelMemBlockInfo block; memset(&block, 0, sizeof(block)); block.size = sizeof(block);
    if (!main_state || sceKernelGetMemBlockInfoByAddr(main_state, &block) < 0) return;
    lua_low = (uint32_t)(uintptr_t)block.mappedBase; lua_high = lua_low + block.mappedSize;
    (void)lua_word((uint32_t)(uintptr_t)main_state + 12, &lua_global);
}
static void lua_chain(const uint32_t *sp, unsigned words, uint32_t *out) {
    unsigned n = 0;
    for (unsigned i = 0; i < words && lua_global; ++i) {
        uint32_t tag, global, ci = 0, func, kind, closure;
        if (sp[i] < lua_low || (sp[i] & 7u) || !lua_word(sp[i] + 4, &tag) || (tag & 0x3fu) != 8u ||
            !lua_word(sp[i] + 12, &global) || global != lua_global || !lua_word(sp[i] + 16, &ci)) continue;
        for (unsigned depth = 0; ci && depth < 24 && n < LUA_WORDS; ++depth) {
            if (lua_word(ci, &func) && lua_word(func, &closure) && lua_word(func + 4, &kind) && (kind & 0x3fu) == 6u &&
                lua_word(closure + 12, &out[n])) ++n;
            if (!lua_word(ci + 8, &ci)) break;
        }
        break;
    }
    while (n < LUA_WORDS) out[n++] = 0;
}
static unsigned lua_text(uint32_t string, char *out, unsigned size) {
    unsigned n = 0;
    if (string >= lua_low && string + 16 + size < lua_high)
        for (const char *c = (const char *)(uintptr_t)(string + 16); n + 1 < size && c[n] >= ' ' && c[n] < 127; ++n) out[n] = c[n];
    out[n] = 0;
    return n;
}
/* File and line, and the first names the function uses in case both are missing. */
static int lua_describe(uint32_t proto, char *out, unsigned size) {
    uint32_t source = 0, line = 0, names = 0, count = 0;
    if (!lua_word(proto + 36, &source) || !lua_word(proto + 64, &line) || !lua_word(proto + 8, &names) || !lua_word(proto + 44, &count)) return 0;
    char text[64]; (void)lua_text(source, text, sizeof(text));
    int used = snprintf(out, size, "%s:%u", text, (unsigned)line);
    for (unsigned i = 0, shown = 0; i < count && i < 64 && shown < 6; ++i) {
        uint32_t kind, value;
        if (!lua_word(names + i * 8u + 4u, &kind) || (kind & 0xfu) != 4u || !lua_word(names + i * 8u, &value)) continue;
        (void)lua_text(value, text, 40);
        if (used > 0 && (unsigned)used + 44 < size) used += snprintf(out + used, size - (unsigned)used, " %s", text);
        ++shown;
    }
    return used;
}
static void lua_write(const Sample *buf, unsigned count, unsigned seq, uint32_t mask, uint32_t want) {
    char path[96], line[512];
    snprintf(path, sizeof(path), "ux0:data/mcsm/logging/lua_%u.log", seq);
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return;
    static uint32_t seen[512]; unsigned known = 0;
    for (unsigned i = 0; i < count; ++i) for (unsigned k = 0; k < LUA_WORDS; ++k) {
        const uint32_t p = buf[i].script[k]; unsigned at = 0;
        if (!p || (buf[i].thread & mask) != want) continue;
        while (at < known && seen[at] != p) ++at;
        if (at < known || known == 512) continue;
        seen[known++] = p;
        char text[400]; if (!lua_describe(p, text, sizeof(text))) continue;
        sceIoWrite(fd, line, snprintf(line, sizeof(line), "P %X %s\n", (unsigned)p, text));
    }
    char *block = malloc(65536); unsigned used = 0;
    for (unsigned i = 0; block && i < count; ++i) {
        if ((buf[i].thread & mask) == want)
            used += snprintf(block + used, 65536 - used, "S %X %X %X %X\n", (unsigned)buf[i].pc, (unsigned)buf[i].script[0], (unsigned)buf[i].script[1], (unsigned)buf[i].script[2]);
        if (used > 65000 || i + 1 == count) { sceIoWrite(fd, block, used); used = 0; }
    }
    free(block);
    sceIoClose(fd);
}

static volatile SceUID workers[MAX_THREADS];
static unsigned worker_count;
void mcsm_sampler_thread_started(void) {
    unsigned i = __atomic_fetch_add(&worker_count, 1, __ATOMIC_RELAXED);
    if (i < MAX_THREADS) workers[i] = sceKernelGetThreadId();
}

/* Register reads are refused for a thread that was not created with the VM
 * attribute. Ask for it on every thread this process makes; a kernel that will
 * not grant it gets the original request. */
#define THREAD_ATTR_VM 0x04000000u
SceUID __real_sceKernelCreateThread(const char *, SceKernelThreadEntry, int, SceSize, SceUInt, int, const SceKernelThreadOptParam *);
SceUID __wrap_sceKernelCreateThread(const char *name, SceKernelThreadEntry entry, int priority, SceSize stack,
                                    SceUInt attr, int affinity, const SceKernelThreadOptParam *option) {
    SceUID id = __real_sceKernelCreateThread(name, entry, priority, stack, attr | THREAD_ATTR_VM, affinity, option);
    return id >= 0 ? id : __real_sceKernelCreateThread(name, entry, priority, stack, attr, affinity, option);
}

static int in_engine(uint32_t a) {
    const so_module *m = &so_mod_gameengine;
    return m->text_base && a - m->text_base < m->text_size;
}

/* Load timeline: every 100 ms of a profile, the running totals of reads,
 * decompression and shown frames. Written next to the samples as "R" lines. */
extern unsigned mcsm_perf_total[PERF_COUNT][4];
static uint32_t series[256][8];
static unsigned series_count;
static void series_tick(uint64_t start) {
    const uint32_t ms = (uint32_t)((sceKernelGetSystemTimeWide() - start) / 1000u);
    if (series_count >= 256 || ms < series_count * 100u) return;
    uint32_t *r = series[series_count++];
    r[0] = ms;
    for (unsigned i = 0; i < 3; ++i) {
        r[1 + i] = __atomic_load_n(&mcsm_perf_total[PERF_ASSET_READ][i], __ATOMIC_RELAXED);
        r[4 + i] = __atomic_load_n(&mcsm_perf_total[PERF_DECOMPRESS][i], __ATOMIC_RELAXED);
    }
    r[7] = launch_state_get_present_count();
}

/* Every asset read above 1 KB while a profile runs: what a read cache has to serve. */
#define NOTE_MAX 12000
typedef struct { uint32_t at, took, source, offset, count, thread; } ReadNote;
static ReadNote *notes;
static unsigned note_count;
static uint64_t note_start;
/* The last reads of any size, for the hitch report. */
#define LAST_READS 1024u
static ReadNote last_reads[LAST_READS];
static unsigned last_read_count;
void mcsm_read_note(unsigned source, unsigned offset, unsigned count, uint64_t start) {
    if (start) {
        ReadNote *r = &last_reads[__atomic_fetch_add(&last_read_count, 1, __ATOMIC_RELAXED) % LAST_READS];
        *r = (ReadNote){ (uint32_t)start, (uint32_t)(sceKernelGetSystemTimeWide() - start), source, offset, count, (uint32_t)sceKernelGetThreadId() };
    }
    ReadNote *list = __atomic_load_n(&notes, __ATOMIC_ACQUIRE);
    if (!list || !start || count <= 1024) return;
    const unsigned i = __atomic_fetch_add(&note_count, 1, __ATOMIC_RELAXED);
    if (i >= NOTE_MAX) return;
    list[i] = (ReadNote){ (uint32_t)(start - note_start), (uint32_t)(sceKernelGetSystemTimeWide() - start),
                          source, offset, count, (uint32_t)sceKernelGetThreadId() };
}
static void notes_write(unsigned seq) {
    ReadNote *list = __atomic_exchange_n(&notes, NULL, __ATOMIC_ACQ_REL);
    if (!list) return;
    char path[96];
    snprintf(path, sizeof(path), "ux0:data/mcsm/logging/reads_%u.log", seq);
    sceKernelDelayThread(100000); /* a reader that already holds the list */
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    const unsigned n = note_count < NOTE_MAX ? note_count : NOTE_MAX;
    if (fd >= 0) { sceIoWrite(fd, list, n * sizeof(*list)); sceIoClose(fd); }
    free(list);
}
/* What one small save costs, step by step, on a scratch file. */
static void write_bench(void) {
    static const char *const names[] = { "new file", "emptied, rewritten", "overwritten in place", "emptied, rewritten", "overwritten in place", "new file" };
    static const int flags[] = { SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, SCE_O_WRONLY | SCE_O_TRUNC, SCE_O_WRONLY, SCE_O_WRONLY | SCE_O_TRUNC, SCE_O_WRONLY,
                                 SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC };
    SceIoDevInfo card; memset(&card, 0, sizeof(card));
    const int rc = sceIoDevctl("ux0:", 0x3001, NULL, 0, &card, sizeof(card));
    _log_print(LT_INFO, "WRITE: card rc=0x%08X total %u MB free %u MB cluster %u", (unsigned)rc, (unsigned)(card.max_size >> 20), (unsigned)(card.free_size >> 20), (unsigned)card.cluster_size);
    char *data = malloc(25116);
    if (!data) return;
    memset(data, 0x5a, 25116);
    for (unsigned round = 0; round < 3; ++round) for (unsigned k = 0; k < 6; ++k) {
        const char *path = k == 5 ? "ux0:data/mcsm/logging/write_test2.tmp" : "ux0:data/mcsm/logging/write_test.tmp";
        uint64_t t[5];
        t[0] = sceKernelGetSystemTimeWide();
        SceUID fd = sceIoOpen(path, flags[k], 0666);
        t[1] = sceKernelGetSystemTimeWide();
        if (fd < 0) { _log_print(LT_WARN, "WRITE: open 0x%08X", (unsigned)fd); break; }
        const int n = sceIoWrite(fd, data, 25116);
        t[2] = sceKernelGetSystemTimeWide();
        sceIoSyncByFd(fd, 0);
        t[3] = sceKernelGetSystemTimeWide();
        sceIoClose(fd);
        t[4] = sceKernelGetSystemTimeWide();
        _log_print(LT_INFO, "WRITE: %-20s open %u write %u (%d) sync %u close %u us", names[k], (unsigned)(t[1]-t[0]), (unsigned)(t[2]-t[1]), n, (unsigned)(t[3]-t[2]), (unsigned)(t[4]-t[3]));
        if (k == 5) { sceIoRemove("ux0:data/mcsm/logging/write_test.tmp"); sceIoRemove("ux0:data/mcsm/logging/write_test2.tmp"); }
    }
    free(data);
}

static void profile(unsigned seconds, unsigned seq) {
    Sample *buf = malloc(MAX_SAMPLES * sizeof(*buf));
    if (!buf) { _log_print(LT_WARN, "SAMPLER: no memory"); return; }
    SceUID tids[MAX_THREADS + 1]; unsigned n = 0;
    SceKernelThreadInfo info[2][MAX_THREADS + 1];
    tids[n++] = __atomic_load_n(&g_mcsm_game_tid, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < MAX_THREADS && i < worker_count; ++i)
        if (workers[i] && workers[i] != tids[0]) tids[n++] = workers[i];
    memset(info, 0, sizeof(info));
    for (unsigned i = 0; i < n; ++i) {
        info[0][i].size = info[1][i].size = sizeof(info[0][0]);
        if (sceKernelGetThreadInfo(tids[i], &info[0][i]) < 0) info[0][i].size = 0;
    }
    lua_find();
    memset(buf, 0, MAX_SAMPLES * sizeof(*buf));
    const uint64_t start = sceKernelGetSystemTimeWide();
    unsigned count = 0, failed = 0, turn = 0, dumped = 0;
    uint32_t first[64] = {0};
    series_count = 0;
    note_count = 0; note_start = start;
    __atomic_store_n(&notes, malloc(NOTE_MAX * sizeof(ReadNote)), __ATOMIC_RELEASE);
    while (count < MAX_SAMPLES && sceKernelGetSystemTimeWide() - start < (uint64_t)seconds * 1000000u) {
        /* Every other sample is the game thread; the rest rotate the workers. */
        series_tick(start);
        unsigned t = 0;
        if (n > 1 && (turn & 1u)) t = 1u + (turn >> 1) % (n - 1u);
        ++turn;
        if (!info[0][t].size) { sceKernelDelayThread(50); continue; }
        ThreadRegisters cpu; cpu.size = sizeof(cpu);
        Sample *s = &buf[count];
        if (sceKernelSuspendThreadForVM(tids[t]) < 0) { ++failed; sceKernelDelayThread(1000); continue; }
        int rc = sceKernelGetThreadContextForVM(tids[t], &cpu, NULL);
        if (rc >= 0 && !t && !dumped) {
            dumped = 1;
            memcpy(first, cpu.reg, sizeof(cpu.reg));
            if (!(cpu.reg[13] & 3u)) memcpy(first + 16, (const void *)(uintptr_t)cpu.reg[13], 48 * 4);
        }
        if (rc >= 0) {
            s->thread = t; s->pc = cpu.reg[15]; s->lr = cpu.reg[14];
            unsigned k = 0;
            const uint32_t low = (uint32_t)(uintptr_t)info[0][t].stack, high = low + (uint32_t)info[0][t].stackSize;
            if (!(cpu.reg[13] & 3u) && cpu.reg[13] >= low && cpu.reg[13] < high) {
                const uint32_t *sp = (const uint32_t *)(uintptr_t)cpu.reg[13];
                unsigned words = (high - cpu.reg[13]) / 4u;
                if (words > SCAN_WORDS) words = SCAN_WORDS;
                for (unsigned i = 0; i < words && k < STACK_WORDS; ++i)
                    if (in_engine(sp[i]) && !(sp[i] & 3u) &&
                        (((const uint32_t *)(uintptr_t)sp[i])[-1] & 0x0f000000u) == 0x0b000000u)
                        s->stack[k++] = sp[i];
                if (!t) lua_chain(sp, words, s->script);
            }
            while (k < STACK_WORDS) s->stack[k++] = 0;
        } else ++failed;
        sceKernelResumeThreadForVM(tids[t]);
        if (rc >= 0) ++count;
        sceKernelDelayThread(700 + (turn * 37u) % 600u);
    }
    const unsigned wall = (unsigned)(sceKernelGetSystemTimeWide() - start);
    notes_write(seq);
    char path[96], line[256];
    for (unsigned i = 0; i < 64; i += 8)
        _log_print(LT_INFO, "SAMPLER: %s %08X %08X %08X %08X %08X %08X %08X %08X", i < 16 ? "reg" : "stk", (unsigned)first[i], (unsigned)first[i+1],
                   (unsigned)first[i+2], (unsigned)first[i+3], (unsigned)first[i+4], (unsigned)first[i+5], (unsigned)first[i+6], (unsigned)first[i+7]);
    snprintf(path, sizeof(path), "ux0:data/mcsm/logging/prof_%u.log", seq);
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) {
        int len = snprintf(line, sizeof(line), "PROF wall_us=%u samples=%u failed=%u threads=%u engine=%08X loader=%08X\n",
                           wall, count, failed, n, (unsigned)so_mod_gameengine.text_base, (unsigned)(uintptr_t)&profile);
        sceIoWrite(fd, line, len);
        for (unsigned i = 0; i < n; ++i) {
            if (!info[0][i].size || sceKernelGetThreadInfo(tids[i], &info[1][i]) < 0) continue;
            len = snprintf(line, sizeof(line), "T %u tid=%08X name=%s prio=%d cpu_us=%llu entry=%08X\n", i,
                           (unsigned)tids[i], info[1][i].name, info[1][i].currentPriority,
                           (unsigned long long)(info[1][i].runClocks - info[0][i].runClocks),
                           (unsigned)(uintptr_t)info[1][i].entry);
            sceIoWrite(fd, line, len);
        }
        for (unsigned i = 0; i < series_count; ++i) {
            const uint32_t *r = series[i];
            len = snprintf(line, sizeof(line), "TR %u %u %u %u %u %u %u %u\n", (unsigned)r[0], (unsigned)r[1], (unsigned)r[2], (unsigned)r[3],
                           (unsigned)r[4], (unsigned)r[5], (unsigned)r[6], (unsigned)r[7]);
            sceIoWrite(fd, line, len);
        }
        char *block = malloc(65536); unsigned used = 0;
        for (unsigned i = 0; block && i < count; ++i) {
            used += snprintf(block + used, 65536 - used, "%u %X %X", (unsigned)buf[i].thread, (unsigned)buf[i].pc, (unsigned)buf[i].lr);
            for (unsigned k = 0; k < STACK_WORDS && buf[i].stack[k]; ++k)
                used += snprintf(block + used, 65536 - used, " %X", (unsigned)buf[i].stack[k]);
            block[used++] = '\n';
            if (used > 65000 || i + 1 == count) { sceIoWrite(fd, block, used); used = 0; }
        }
        free(block);
        sceIoClose(fd);
    }
    lua_write(buf, count, seq, ~0u, 0);
    free(buf);
    _log_print(LT_INFO, "SAMPLER: %s samples=%u failed=%u wall=%uus", path, count, failed, wall);
}

/* Frame timeline: one entry per image handed to the display, plus where the
 * game and render threads were in between. Explains individual stutters. */
#define TIMELINE_FRAMES 2048
static struct { uint32_t time, vblank, frame; } timeline[TIMELINE_FRAMES];
static volatile unsigned timeline_count;
static volatile int timeline_on;
static volatile SceUID present_tid;
#define HITCH_US 75000u
static volatile uint32_t hitch_end, hitch_length;
void mcsm_frame_shown(void) {
    static uint32_t last;
    const uint32_t now = (uint32_t)sceKernelGetSystemTimeWide();
    if (last && now - last > HITCH_US && !hitch_length) { hitch_end = now; hitch_length = now - last; }
    last = now;
    if (!present_tid) present_tid = sceKernelGetThreadId();
    if (!timeline_on) return;
    static const volatile uint32_t *number;
    if (!number) number = (const volatile uint32_t *)(so_mod_gameengine.text_base + 0x1099350u);
    present_tid = sceKernelGetThreadId();
    const unsigned i = timeline_count;
    if (i >= TIMELINE_FRAMES) return;
    timeline[i].time = (uint32_t)sceKernelGetSystemTimeWide();
    timeline[i].vblank = (uint32_t)sceDisplayGetVcount();
    timeline[i].frame = *number;
    timeline_count = i + 1;
}
static int take_sample(SceUID tid, const SceKernelThreadInfo *info, Sample *s) {
    ThreadRegisters cpu; cpu.size = sizeof(cpu);
    if (sceKernelSuspendThreadForVM(tid) < 0) return 0;
    const int rc = sceKernelGetThreadContextForVM(tid, &cpu, NULL);
    if (rc >= 0) {
        unsigned k = 0;
        s->pc = cpu.reg[15]; s->lr = cpu.reg[14];
        const uint32_t low = (uint32_t)(uintptr_t)info->stack, high = low + (uint32_t)info->stackSize, at = cpu.reg[13];
        if (!(at & 3u) && at >= low && at < high) {
            const uint32_t *sp = (const uint32_t *)(uintptr_t)at;
            unsigned words = (high - at) / 4u;
            if (words > SCAN_WORDS) words = SCAN_WORDS;
            for (unsigned i = 0; i < words && k < STACK_WORDS; ++i)
                if (in_engine(sp[i]) && !(sp[i] & 3u) &&
                    (((const uint32_t *)(uintptr_t)sp[i])[-1] & 0x0f000000u) == 0x0b000000u)
                    s->stack[k++] = sp[i];
            lua_chain(sp, words, s->script);
        }
        while (k < STACK_WORDS) s->stack[k++] = 0;
    }
    sceKernelResumeThreadForVM(tid);
    return rc >= 0;
}
static void trace(unsigned seconds, unsigned seq) {
    Sample *buf = malloc(MAX_SAMPLES * sizeof(*buf));
    if (!buf) return;
    SceKernelThreadInfo info[2];
    memset(info, 0, sizeof(info));
    memset(buf, 0, MAX_SAMPLES * sizeof(*buf));
    timeline_count = 0; timeline_on = 1;
    const SceUID game = __atomic_load_n(&g_mcsm_game_tid, __ATOMIC_ACQUIRE);
    info[0].size = info[1].size = sizeof(info[0]);
    (void)sceKernelGetThreadInfo(game, &info[0]);
    while (!present_tid) sceKernelDelayThread(5000);
    const SceUID shown = present_tid;
    (void)sceKernelGetThreadInfo(shown, &info[1]);
    const uint64_t start = sceKernelGetSystemTimeWide();
    unsigned count = 0, turn = 0;
    while (count < MAX_SAMPLES && sceKernelGetSystemTimeWide() - start < (uint64_t)seconds * 1000000u) {
        const unsigned t = shown != game && turn++ % 3u == 2u;
        buf[count].thread = (uint32_t)sceKernelGetSystemTimeWide() & ~1u; buf[count].thread |= t;
        count += take_sample(t ? shown : game, &info[t], &buf[count]);
        sceKernelDelayThread(900 + (turn * 37u) % 400u);
    }
    timeline_on = 0;
    char path[96];
    snprintf(path, sizeof(path), "ux0:data/mcsm/logging/trace_%u.log", seq);
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    char *block = malloc(65536); unsigned used = 0;
    if (fd >= 0 && block) {
        used = snprintf(block, 65536, "TRACE engine=%08X loader=%08X samples=%u frames=%u\n", (unsigned)so_mod_gameengine.text_base,
                        (unsigned)(uintptr_t)&profile, count, timeline_count);
        for (unsigned i = 0; i < timeline_count; ++i) {
            used += snprintf(block + used, 65536 - used, "F %u %u %u\n", (unsigned)timeline[i].time, (unsigned)timeline[i].vblank, (unsigned)timeline[i].frame);
            if (used > 65000) { sceIoWrite(fd, block, used); used = 0; }
        }
        for (unsigned i = 0; i < count; ++i) {
            used += snprintf(block + used, 65536 - used, "%c %u %X %X", buf[i].thread & 1u ? 'R' : 'G', (unsigned)(buf[i].thread & ~1u), (unsigned)buf[i].pc, (unsigned)buf[i].lr);
            for (unsigned k = 0; k < STACK_WORDS && buf[i].stack[k]; ++k)
                used += snprintf(block + used, 65536 - used, " %X", (unsigned)buf[i].stack[k]);
            block[used++] = '\n';
            if (used > 65000) { sceIoWrite(fd, block, used); used = 0; }
        }
        if (used) sceIoWrite(fd, block, used);
    }
    if (fd >= 0) sceIoClose(fd);
    free(block); free(buf);
    _log_print(LT_INFO, "SAMPLER: %s samples=%u frames=%u", path, count, timeline_count);
}

/* Hitches: both threads are looked at every 4 ms and the last second is kept.
 * When a frame took too long, what was running in it goes to hitches.log. The
 * text stays in memory until the game has been smooth for a while, because a
 * card write could cause the next hitch. */
#define RING 256
static struct { uint32_t time, reads, read_bytes, run[2], idle[4]; Sample who[2]; } ring[RING];
static char *hitch_text;
static unsigned hitch_used;
static uint32_t hitch_last;
#define HITCH_TEXT (512u * 1024u)
static void hitch_flush(void) {
    if (!hitch_used) return;
    SceUID fd = sceIoOpen("ux0:data/mcsm/logging/hitches.log", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd >= 0) { sceIoWrite(fd, hitch_text, hitch_used); sceIoClose(fd); }
    hitch_used = 0;
}
/* A late audio mix: up to six looks at the audio thread (and the game thread
 * beside it) while one mix runs past 20 ms, written as "A" lines with the hitch
 * text. Stack words are kept from FMOD and the engine; both are ARM code. */
extern so_module so_mod_fmod, so_mod_fmodstudio;
extern volatile uint32_t mcsm_audio_mix_since;
extern volatile SceUID mcsm_audio_tid;
static int in_audio_code(uint32_t a) {
    const so_module *m[3] = { &so_mod_gameengine, &so_mod_fmod, &so_mod_fmodstudio };
    for (unsigned i = 0; i < 3; ++i) if (m[i]->text_base && a - m[i]->text_base < m[i]->text_size) return 1;
    return 0;
}
static void audio_watch(SceUID game) {
    static uint32_t stall, looks; static unsigned records;
    const uint32_t since = mcsm_audio_mix_since, now = (uint32_t)sceKernelGetSystemTimeWide();
    const SceUID tid = mcsm_audio_tid;
    if (!since || tid <= 0 || now - since < 20000u || records >= 400u || !hitch_text) return;
    if (since != stall) { stall = since; looks = 0; }
    if (looks >= 6u || hitch_used + 2048u > HITCH_TEXT) return;
    ++looks; ++records;
    SceKernelThreadInfo info; info.size = sizeof(info);
    if (sceKernelGetThreadInfo(tid, &info) < 0) return;
    ThreadRegisters cpu; cpu.size = sizeof(cpu);
    if (sceKernelSuspendThreadForVM(tid) < 0) return;
    uint32_t words[STACK_WORDS]; unsigned k = 0;
    if (sceKernelGetThreadContextForVM(tid, &cpu, NULL) >= 0) {
        const uint32_t low = (uint32_t)(uintptr_t)info.stack, high = low + (uint32_t)info.stackSize, at = cpu.reg[13];
        if (!(at & 3u) && at >= low && at < high) {
            const uint32_t *sp = (const uint32_t *)(uintptr_t)at;
            unsigned n = (high - at) / 4u; if (n > SCAN_WORDS) n = SCAN_WORDS;
            for (unsigned i = 0; i < n && k < STACK_WORDS; ++i)
                if (in_audio_code(sp[i]) && !(sp[i] & 3u) && (((const uint32_t *)(uintptr_t)sp[i])[-1] & 0x0f000000u) == 0x0b000000u)
                    words[k++] = sp[i];
        }
    } else cpu.reg[15] = cpu.reg[14] = 0;
    sceKernelResumeThreadForVM(tid);
    hitch_used += snprintf(hitch_text + hitch_used, HITCH_TEXT - hitch_used, "A %u @%u fmod=%08X studio=%08X engine=%08X %X %X",
        (unsigned)((now - since) / 1000u), (unsigned)(sceKernelGetProcessTimeWide() / 1000u), (unsigned)so_mod_fmod.text_base,
        (unsigned)so_mod_fmodstudio.text_base, (unsigned)so_mod_gameengine.text_base, (unsigned)cpu.reg[15], (unsigned)cpu.reg[14]);
    for (unsigned i = 0; i < k; ++i) hitch_used += snprintf(hitch_text + hitch_used, HITCH_TEXT - hitch_used, " %X", (unsigned)words[i]);
    hitch_text[hitch_used++] = '\n';
    if (looks == 1u && game > 0) {
        SceKernelThreadInfo gi; gi.size = sizeof(gi); Sample s; memset(&s, 0, sizeof(s));
        if (sceKernelGetThreadInfo(game, &gi) >= 0 && take_sample(game, &gi, &s)) {
            hitch_used += snprintf(hitch_text + hitch_used, HITCH_TEXT - hitch_used, "AG %X %X", (unsigned)s.pc, (unsigned)s.lr);
            for (unsigned i = 0; i < STACK_WORDS && s.stack[i]; ++i) hitch_used += snprintf(hitch_text + hitch_used, HITCH_TEXT - hitch_used, " %X", (unsigned)s.stack[i]);
            hitch_text[hitch_used++] = '\n';
        }
    }
    hitch_last = now;
}
static void hitch_watch(void) {
    static unsigned at; static int ready;
    static SceKernelThreadInfo info[2];
    const SceUID tid[2] = { __atomic_load_n(&g_mcsm_game_tid, __ATOMIC_ACQUIRE), present_tid };
    if (tid[0] <= 0 || tid[1] <= 0) return;
    if (!ready) {
        info[0].size = info[1].size = sizeof(info[0]);
        if (sceKernelGetThreadInfo(tid[0], &info[0]) < 0 || sceKernelGetThreadInfo(tid[1], &info[1]) < 0) return;
        hitch_text = malloc(HITCH_TEXT);
        ready = hitch_text ? 1 : -1;
        sceIoRemove("ux0:data/mcsm/logging/hitches.log");
    }
    if (ready < 0) return;
    audio_watch(tid[0]);
    if (!lua_global) lua_find();
    const unsigned slot = at % RING;
    ring[slot].time = (uint32_t)sceKernelGetSystemTimeWide();
    ring[slot].reads = __atomic_load_n(&mcsm_perf_total[PERF_ASSET_READ][0], __ATOMIC_RELAXED);
    ring[slot].read_bytes = __atomic_load_n(&mcsm_perf_total[PERF_ASSET_READ][2], __ATOMIC_RELAXED);
    for (unsigned i = 0; i < 2; ++i) if (!take_sample(tid[i], &info[i], &ring[slot].who[i])) memset(&ring[slot].who[i], 0, sizeof(Sample));
    for (unsigned i = 0; i < 2; ++i) {
        SceKernelThreadInfo now; now.size = sizeof(now);
        ring[slot].run[i] = sceKernelGetThreadInfo(tid[i], &now) >= 0 ? (uint32_t)now.runClocks : 0;
    }
    SceKernelSystemInfo cores; memset(&cores, 0, sizeof(cores)); cores.size = sizeof(cores);
    if (sceKernelGetSystemInfo(&cores) >= 0) for (unsigned i = 0; i < 4; ++i) ring[slot].idle[i] = (uint32_t)cores.cpuInfo[i].idleClock;
    ++at;
    if (hitch_length) {
        const uint32_t end = hitch_end, length = hitch_length;
        if (length < 10000000u && hitch_used + 96u * 1024u < HITCH_TEXT) {
            hitch_used += snprintf(hitch_text + hitch_used, HITCH_TEXT - hitch_used, "HITCH %u ms ending @%u engine=%08X loader=%08X\n", (unsigned)(length / 1000u),
                (unsigned)(sceKernelGetProcessTimeWide() / 1000u), (unsigned)so_mod_gameengine.text_base, (unsigned)(uintptr_t)&profile);
            for (unsigned k = at > RING ? at - RING : 0; k < at; ++k) {
                const unsigned x = k % RING;
                /* The game thread is a frame ahead of the picture. */
                if ((int32_t)(ring[x].time - (end - length - 60000u)) < 0 || (int32_t)(end - ring[x].time) < 0) continue;
                for (unsigned i = 0; i < 2; ++i) {
                    const Sample *q = &ring[x].who[i];
                    hitch_used += snprintf(hitch_text + hitch_used, HITCH_TEXT - hitch_used, "%c %d %u %u %X %X", i ? 'R' : 'G', (int)(ring[x].time - (end - length)) / 1000,
                        (unsigned)ring[x].reads, (unsigned)(ring[x].read_bytes >> 10), (unsigned)q->pc, (unsigned)q->lr);
                    for (unsigned n = 0; n < STACK_WORDS && q->stack[n]; ++n) hitch_used += snprintf(hitch_text + hitch_used, HITCH_TEXT - hitch_used, " %X", (unsigned)q->stack[n]);
                    char text[160];
                    if (!i) for (unsigned n = 0; n < LUA_WORDS; ++n)
                        if (q->script[n] && lua_describe(q->script[n], text, sizeof(text))) hitch_used += snprintf(hitch_text + hitch_used, HITCH_TEXT - hitch_used, " | %s", text);
                    hitch_text[hitch_used++] = '\n';
                }
                hitch_used += snprintf(hitch_text + hitch_used, HITCH_TEXT - hitch_used, "K %d %u %u %u %u %u %u\n", (int)(ring[x].time - (end - length)) / 1000,
                    (unsigned)ring[x].run[0], (unsigned)ring[x].run[1], (unsigned)ring[x].idle[0], (unsigned)ring[x].idle[1], (unsigned)ring[x].idle[2], (unsigned)ring[x].idle[3]);
                if (hitch_used + 4096u > HITCH_TEXT) break;
            }
            for (unsigned k = last_read_count > 400u ? last_read_count - 400u : 0; k < last_read_count; ++k) {
                const ReadNote *r = &last_reads[k % LAST_READS];
                if ((int32_t)(r->at - (end - length - 60000u)) < 0 || (int32_t)(end - r->at) < 0 || hitch_used + 256u > HITCH_TEXT) continue;
                hitch_used += snprintf(hitch_text + hitch_used, HITCH_TEXT - hitch_used, "I %d %u %X %u %u %c\n", (int)(r->at - (end - length)) / 1000, (unsigned)r->took,
                    (unsigned)r->source, (unsigned)r->offset, (unsigned)r->count, r->thread == (uint32_t)tid[0] ? 'G' : '-');
            }
        }
        hitch_last = end;
        hitch_length = 0;
    }
    /* Written after 8 quiet seconds, or once half full: a heavy scene is never
     * quiet that long, and a full buffer drops every later hitch. */
    if (hitch_used && ((uint32_t)sceKernelGetSystemTimeWide() - hitch_last > 8000000u || hitch_used > HITCH_TEXT / 2u)) hitch_flush();
}

/* Commands are directory names under ux0:data/mcsm/tune/, because creating a
 * folder is the one thing the USB tool can do in a single call:
 *     <seq>_prof-8_animdedupe-1
 * The highest sequence number not seen yet is applied. */
static int command_value(const char *name, const char *key, int fallback) {
    const char *p = strstr(name, key);
    return p ? atoi(p + strlen(key)) : fallback;
}
/* Part masks use all 32 bits. */
static int command_mask(const char *name, const char *key, unsigned *mask) {
    const char *p = strstr(name, key);
    if (p) *mask = (unsigned)strtoul(p + strlen(key), NULL, 10);
    return p != NULL;
}
/* What a zero sleep costs here: the engine's Thread::Sleep(0) is nanosleep(0). */
static void sleep_zero_probe(void) {
    const struct timespec zero = {0, 0};
    uint64_t t[4]; t[0] = sceKernelGetSystemTimeWide();
    for (unsigned i = 0; i < 100; ++i) nanosleep(&zero, NULL);
    t[1] = sceKernelGetSystemTimeWide();
    for (unsigned i = 0; i < 100; ++i) sceKernelDelayThread(0);
    t[2] = sceKernelGetSystemTimeWide();
    for (unsigned i = 0; i < 100; ++i) sceKernelDelayThread(1);
    t[3] = sceKernelGetSystemTimeWide();
    _log_print(LT_INFO, "SLEEPZERO: nanosleep(0)=%uus DelayThread(0)=%uus DelayThread(1)=%uus per call",
               (unsigned)(t[1] - t[0]) / 100u, (unsigned)(t[2] - t[1]) / 100u, (unsigned)(t[3] - t[2]) / 100u);
}
static int sampler_main(SceSize size, void *arg) {
    (void)size; (void)arg;
    unsigned seen = 0, first = 1;
    sleep_zero_probe();
    for (;;) {
        for (unsigned i = 0; i < 125; ++i) { hitch_watch(); sceKernelDelayThread(4000); }
        SceUID dir = sceIoDopen("ux0:data/mcsm/tune");
        if (dir < 0) { first = 0; continue; }
        SceIoDirent entry; char best[256] = ""; unsigned top = seen;
        memset(&entry, 0, sizeof(entry));
        while (sceIoDread(dir, &entry) > 0) {
            unsigned seq = (unsigned)strtoul(entry.d_name, NULL, 10);
            if (seq > top) { top = seq; snprintf(best, sizeof(best), "%s", entry.d_name); }
            memset(&entry, 0, sizeof(entry));
        }
        sceIoDclose(dir);
        seen = top;
        /* Commands left over from an earlier launch are not repeated. */
        if (first) {
            first = 0;
            /* tune/bootprof: what the first 40 seconds of a start are spent on. */
            SceIoStat st;
            if (sceIoGetstat("ux0:data/mcsm/tune/bootprof", &st) >= 0) {
                while (__atomic_load_n(&g_mcsm_game_tid, __ATOMIC_ACQUIRE) <= 0) sceKernelDelayThread(2000);
                profile(15, 900001);
                profile(15, 900002);
            }
            continue;
        }
        if (!best[0]) continue;
        _log_print(LT_INFO, "TUNE: %s", best);
        int v = command_value(best, "animdedupe-", -1);
        if (v >= 0) mcsm_live_anim_dedupe(v);
        unsigned mask = 0, other = 15;
        if (command_mask(best, "crowd-", &mask)) mcsm_crowd_perf_select(mask);
        if (command_mask(best, "cmpa-", &mask)) { (void)command_mask(best, "cmpb-", &other); mcsm_crowd_perf_compare(mask, other); }
        v = command_value(best, "farline-", -1);
        if (v >= 0) mcsm_far_outline_px(v);
        v = command_value(best, "budget-", 0);
        if (v > 0) { extern void mcsm_engine_budget_mb(int); mcsm_engine_budget_mb(v); }
        v = command_value(best, "trace-", 0);
        if (v > 0 && v <= 20) trace((unsigned)v, top);
        if (strstr(best, "writebench")) write_bench();
        v = command_value(best, "prof-", 0);
        if (v > 0 && v <= 20) profile((unsigned)v, top);
    }
    return 0;
}

void mcsm_sampler_start(void) {
    /* Above the game's priority, or a busy core would hide exactly the work
     * being measured. */
    SceUID t = sceKernelCreateThread("mcsm_sampler", sampler_main, 0x50, 0x10000, 0, 0, NULL);
    if (t >= 0) sceKernelStartThread(t, 0, NULL);
    _log_print(LT_INFO, "SAMPLER: thread=0x%08X", (unsigned)t);
}
#endif
