/* Diagnostics build only, as a trial: folder ux0:data/mcsm/tune/pack_1.
 *
 * In a crowd the engine runs through some 300 pages of code, a few busy
 * functions on each, and the processor remembers where about 128 pages are.
 * This puts copies of the busy functions side by side, the busiest first, in
 * half a megabyte below the engine. The engine itself stays where it is: each
 * function that has a copy starts with a jump to it, and whatever points into
 * the middle of the old one goes on there, as before.
 *
 * What a copy needs: calls and jumps out of it lead to the same place from the
 * new one (or to that function's copy); numbers that are added to the program
 * counter are corrected by the distance. Which numbers those are is worked out
 * beforehand (pack_table.h). A function that some patch has changed anywhere
 * stays where it is: some parts of the loader ask from where they were called. */
#ifdef DEBUG_SOLOADER
#include <kubridge.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/sysmem.h>
#include "engine_pack.h"
#include "pack_table.h"
#include "logger.h"

#define COUNT (sizeof(pack_list) / sizeof(pack_list[0]))
#define ROOM 0x80000u
#define IS_BRANCH(w) ((w) >> 28 != 15u && ((w) >> 25 & 7u) == 5u)
#ifndef SCE_KERNEL_MEMBLOCK_TYPE_USER_RX
#define SCE_KERNEL_MEMBLOCK_TYPE_USER_RX 0x0C20D050 /* as in so_util.c */
#endif

static uint32_t pack_new[COUNT];                      /* where the copy is, 0: none */
static struct { uint32_t at, entry; } pack_by_place[COUNT]; /* in order of the old place */

static int by_place(const void *a, const void *b) {
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}
/* The copy of the function that starts here, or 0. */
static uint32_t copy_of(uint32_t at, unsigned *entry) {
    unsigned low = 0, high = COUNT;
    while (low < high) {
        const unsigned mid = (low + high) / 2u;
        if (pack_by_place[mid].at < at) low = mid + 1u; else high = mid;
    }
    if (low == COUNT || pack_by_place[low].at != at) return 0;
    *entry = pack_by_place[low].entry;
    return pack_new[*entry];
}
static uint32_t mark_of(const uint32_t *code, unsigned words) {
    uint32_t h = 2166136261u;
    for (; words; --words) h = (h ^ *code++) * 16777619u;
    return h;
}
/* Fills `out`, which will run at `place`. Returns bytes used, 0 if something cannot be reached. */
static unsigned fill(const so_module *m, uint32_t *out, uint32_t place, unsigned *moved) {
    const uint32_t text = (uint32_t)m->text_base;
    unsigned used = 0;
    *moved = 0;
    for (unsigned i = 0; i < COUNT; ++i) {
        const uint32_t at = pack_list[i].at & ~1u;
        pack_by_place[i].at = text + at; pack_by_place[i].entry = i; pack_new[i] = 0;
        const unsigned bytes = (pack_list[i].words * 4u + 15u) & ~15u;
        if (so_text_range_valid(m, text + at, pack_list[i].words * 4u) && used + bytes <= ROOM &&
            mark_of((const uint32_t *)(uintptr_t)(text + at), pack_list[i].words) == pack_list[i].mark) {
            pack_new[i] = place + used; used += bytes; ++*moved;
        }
    }
    qsort(pack_by_place, COUNT, sizeof(pack_by_place[0]), by_place);
    const uint16_t *side = pack_side;
    for (unsigned i = 0; i < COUNT; ++i) {
        const uint16_t *const part = side, *odd = part + pack_list[i].parts, *const odd_end = odd + pack_list[i].odd;
        side = odd_end;
        if (!pack_new[i]) continue;
        const uint32_t from = text + (pack_list[i].at & ~1u), words = pack_list[i].words, shift = pack_new[i] - from;
        const uint32_t *const in = (const uint32_t *)(uintptr_t)from;
        uint32_t *const to = out + (pack_new[i] - place) / 4u;
        for (unsigned k = 0; k < words; ++k) {
            uint32_t w = in[k];
            const int plain = odd != odd_end && *odd == k;
            if (plain) ++odd;
            if (IS_BRANCH(w) && !plain) {
                const uint32_t target = from + k * 4u + 8u + (uint32_t)((int32_t)(w << 8) >> 6);
                if (target - from >= words * 4u) {
                    unsigned entry;
                    const uint32_t copy = copy_of(target, &entry);
                    const int32_t d = (int32_t)((copy ? copy : target) - (pack_new[i] + k * 4u + 8u));
                    if (d < -33554432 || d > 33554428) return 0;
                    w = (w & 0xff000000u) | ((uint32_t)d >> 2 & 0xffffffu);
                }
            }
            to[k] = w;
        }
        for (unsigned k = 0; k < pack_list[i].parts; ++k) to[part[k]] -= shift;
    }
    return used;
}
void mcsm_engine_pack(so_module *m) {
    SceIoStat st;
    if (!m || sceIoGetstat("ux0:data/mcsm/tune/pack_1", &st) < 0) return;
    const uint32_t place = (uint32_t)m->patch_base - ROOM;
    void *base = NULL;
    SceKernelAllocMemBlockKernelOpt opt;
    memset(&opt, 0, sizeof(opt));
    opt.size = sizeof(opt); opt.attr = 1; opt.field_C = place;
    const SceUID block = kuKernelAllocMemBlock("mcsm_pack", SCE_KERNEL_MEMBLOCK_TYPE_USER_RX, ROOM, &opt);
    uint32_t *const out = malloc(ROOM);
    unsigned moved = 0, used = 0, pointers = 0;
    if (block >= 0 && out && sceKernelGetMemBlockBase(block, &base) >= 0 && (uintptr_t)base == place) used = fill(m, out, place, &moved);
    if (!used) {
        _log_print(LT_WARN, "PACK: not used, 0x%08X at %p", (unsigned)block, base);
        free(out);
        if (block >= 0) sceKernelFreeMemBlock(block);
        return;
    }
    kuKernelCpuUnrestrictedMemcpy(base, out, used); kuKernelFlushCaches(base, used);
    free(out);
    for (unsigned i = 0; i < COUNT; ++i) {
        if (!pack_new[i]) continue;
        const uint32_t from = (uint32_t)m->text_base + (pack_list[i].at & ~1u);
        const uint32_t jump = 0xea000000u | ((pack_new[i] - from - 8u) >> 2 & 0xffffffu);
        kuKernelCpuUnrestrictedMemcpy((void *)(uintptr_t)from, &jump, 4); kuKernelFlushCaches((void *)(uintptr_t)from, 4);
    }
    /* Tables of functions lead to the copies directly, except where a part of the loader compares an entry. */
    for (int s = 0; s < m->n_data; ++s) {
        uint32_t *p = (uint32_t *)m->data_base[s], *const end = p + m->data_size[s] / 4u;
        for (; p < end; ++p) {
            unsigned entry;
            if ((*p & 3u) || *p - (uint32_t)m->text_base >= m->text_size) continue;
            const uint32_t copy = copy_of(*p, &entry);
            if (copy && !(pack_list[entry].at & 1u)) { *p = copy; ++pointers; }
        }
    }
    _log_print(LT_INFO, "PACK: %u of %u functions side by side, %u KB at %p, %u table entries", moved, (unsigned)COUNT, used >> 10, base, pointers);
}
#endif
