/* The supplied r236 core faults at Sample+0x430 after following an invalid
 * tetrahedron neighbour. Native checks the cached index at entry, but only
 * limits iteration count when following neighbours. Validate every traversal
 * index before computing nodes + index*72. Valid probes retain native math.
 * Invalid links use native empty-state completion and invalidate the cached
 * index, so the next sample starts its native search from node zero. */
#include "lightprobe_guard.h"
#include "logger.h"
#include <kubridge/kubridge.h>
#include <stdint.h>
#include <string.h>

extern uintptr_t so_alloc_arena(so_module *, uintptr_t, uintptr_t, size_t);

void mcsm_lightprobe_guard_patch(so_module *engine) {
    if (!engine) return;
    uintptr_t sample = so_symbol(engine, "_ZNK14LightProbeData6SampleERK7Vector3R15LightProbeState");
    const uint32_t entry[] = {0xe92d4ff0,0xe1a0c001,0xed2d8b10,0xe1a0b002,
        0xe592a0a0,0xe1a08000,0xe5903020,0xe35a0000,0xe24dd09c};
    const uint32_t walk[] = {0xe598300c,0xe08a418a,0xe30f2ffd,0xe5985010,
        0xe0834184,0xe1d434b6};
    const uint32_t finish[] = {0xe59db014,0xe1a0a003,0xeafffeb0};
    if (!sample || sample-engine->text_base != 0xaa7020u || engine->text_size < 0xaa7a64u ||
        memcmp((void *)sample,entry,sizeof(entry)) ||
        memcmp((void *)(sample+0x41cu),walk,sizeof(walk)) ||
        memcmp((void *)(sample+0xa38u),finish,sizeof(finish))) {
        _log_print(LT_WARN,"LIGHTPROBE: native layout mismatch; traversal unchanged");
        return;
    }
    /* r3 is scratch at this point. Unsigned comparison rejects negative indices
     * as well as count-or-larger. Native positive count was checked before
     * entering this loop. No helper call, stack change or VFP register touch. */
    uint32_t code[] = {
        0xe5983020, /* ldr r3,[r8,#32]: native node count */
        0xe15a0003, /* cmp r10,r3 */
        0x2a000003, /* bhs invalid */
        0xe598300c, /* original node-base load */
        0xe08a418a, /* original index*9 */
        0xe51ff004,0, /* resume original at Sample+0x424 */
        0xe3e03000, /* invalid: mov r3,#-1 */
        0xe59dc014, /* original state pointer at sp+20 */
        0xe58c30a0, /* invalidate its cached node (outside cleared SH terms) */
        0xe51ff004,0 /* native completion restores state pointer from stack */
    };
    code[6]=(uint32_t)(sample+0x424u);
    code[11]=(uint32_t)(sample+0xa38u);
    uintptr_t site=sample+0x41cu;
    uintptr_t island=so_alloc_arena(engine,0,site,sizeof(code));
    int64_t delta=(int64_t)island-(int64_t)(site+8);
    if (!island || (delta&3) || delta < -33554432LL || delta > 33554428LL) return;
    kuKernelCpuUnrestrictedMemcpy((void *)island,code,sizeof(code));
    kuKernelFlushCaches((void *)island,sizeof(code));
    uint32_t branch=0xea000000u|((uint32_t)(delta>>2)&0xffffffu);
    kuKernelCpuUnrestrictedMemcpy((void *)site,&branch,sizeof(branch));
    kuKernelFlushCaches((void *)site,sizeof(branch));
    _log_print(LT_INFO,"LIGHTPROBE: neighbour indices bounded before every native node access");
}
