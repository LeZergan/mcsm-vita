#include "engine_continuation.h"
#include "logger.h"
#include <kubridge/kubridge.h>
#include <string.h>

extern uintptr_t so_alloc_arena(so_module *, uintptr_t, uintptr_t, size_t);

/* This is a small allowlist of ARM prologue encodings, not a general relocator.
 * Never copy arbitrary instructions just because Rn/Rd are not PC: register
 * shifts, Rm, register lists, branches and VFP have their own PC/state rules.
 * All accepted instructions below are unconditional and position independent.
 * Flags, every argument register, SP and the caller's LR retain native values. */
static int copyable(uint32_t w) {
    /* PUSH a nonempty subset of r0-r12/lr, with no sp or pc in the list. */
    if ((w & 0xFFFFA000u) == 0xE92D0000u && (w & 0x5FFFu)) return 1;
    /* MOV Rd,Rm (no shifts), MOV Rd,#imm; neither register may be pc. */
    if ((w & 0xFFFF0FF0u) == 0xE1A00000u &&
        ((w >> 12) & 15u) != 15u && (w & 15u) != 15u) return 1;
    if ((w & 0xFFFF0000u) == 0xE3A00000u &&
        ((w >> 12) & 15u) != 15u) return 1;
    /* SUB sp,sp,#imm. No flag update. */
    if ((w & 0xFFFFF000u) == 0xE24DD000u) return 1;
    /* LDR Rd,[Rn,#positive imm], word, pre-indexed, no writeback. */
    if ((w & 0xFFF00000u) == 0xE5900000u &&
        ((w >> 16) & 15u) != 15u && ((w >> 12) & 15u) != 15u) return 1;
    /* CMP Rn,#imm. Preserve the native flag update. */
    if ((w & 0xFFF0F000u) == 0xE3500000u &&
        ((w >> 16) & 15u) != 15u) return 1;
    return 0;
}

static int literal_load(uint32_t w) {
    /* AL LDR r0-r12,[pc,#+imm]. SP/LR/PC require different reasoning. */
    return (w & 0xFFFF0000u) == 0xE59F0000u && ((w >> 12) & 15u) < 13u;
}

static int in_text(const so_module *m, uintptr_t p, size_t n) {
    return p >= m->text_base && n <= m->text_size &&
           p - m->text_base <= m->text_size - n;
}

static unsigned built, unsupported, no_space, code_bytes;

uintptr_t mcsm_engine_continuation(so_module *mod, const so_hook *h,
                                  const char *symbol) {
    if (!mod || !h || !h->addr || h->thumb_addr ||
        !in_text(mod, h->addr, 8)) {
        ++unsupported;
        return 0;
    }
    const uint32_t a = h->orig_instr[0], b = h->orig_instr[1];
    uint32_t code[6];
    size_t words = 0;

    if (copyable(a) && copyable(b)) {
        code[0] = a;
        code[1] = b;
        code[2] = 0xE51FF004u; /* LDR pc,[pc,#-4], does not change LR/flags. */
        code[3] = (uint32_t)(h->addr + 8u);
        words = 4;
    } else if ((literal_load(a) && copyable(b)) ||
               (copyable(a) && literal_load(b))) {
        const unsigned at = literal_load(a) ? 0u : 1u;
        const uint32_t load = at ? b : a;
        const unsigned rd = (load >> 12) & 15u;
        const uintptr_t literal = h->addr + at * 4u + 8u + (load & 0xFFFu);
        if (!in_text(mod, literal, 4)) { ++unsupported; return 0; }
        /* Load from the ORIGINAL literal address on every call. Do not snapshot
         * its data or interpret it as an absolute pointer: resumed native code
         * may add its own PC to this value. Only Rd is used as temporary storage. */
        const uint32_t indirect = 0xE5900000u | (rd << 16) | (rd << 12);
        if (at == 0) {
            code[0] = 0xE59F000Cu | (rd << 12); /* &original literal at code[5] */
            code[1] = indirect;
            code[2] = b;
        } else {
            code[0] = a;
            code[1] = 0xE59F0008u | (rd << 12);
            code[2] = indirect;
        }
        code[3] = 0xE51FF004u;
        code[4] = (uint32_t)(h->addr + 8u);
        code[5] = (uint32_t)literal;
        words = 6;
    } else if (!strcmp(symbol,"_ZN19RenderConfiguration10SetQualityE17RenderQualityType") &&
               a==0xe59f3020u && b==0xe08f3003u) {
        /* Static one-argument setter. Relocate the exact LDR/add-PC pair by
         * embedding its native computed GOT slot address, then resume before
         * the live slot dereference. The mutable singleton stays a native read. */
        uintptr_t literal=h->addr+0x28u;
        if (!in_text(mod,literal,4)) { ++unsupported; return 0; }
        uint32_t delta=*(const uint32_t *)literal;
        code[0]=0xe59f3004u;
        code[1]=0xe51ff004u;
        code[2]=(uint32_t)(h->addr+8u);
        code[3]=(uint32_t)(h->addr+12u+delta);
        words=4;
    } else if (!strcmp(symbol, "GameEngine_Loop") &&
               a == 0xE92D4008u && b == 0xEBFFFF73u) {
        /* The stolen BL calls GetSuspendGameLoop. Set LR to its NATIVE return
         * address then jump; the callee returns straight to the original body.
         * A BL from the cave would leave LR pointing into a different function
         * and alter unwind/backtrace behavior. No extra scratch register needed. */
        const uintptr_t target = h->addr + 12u - 564u;
        if (target != so_symbol(mod, "_ZN10GameEngine18GetSuspendGameLoopEv")) {
            ++unsupported; return 0;
        }
        code[0] = a;
        code[1] = 0xE59FE000u; /* LR <- code[3] */
        code[2] = 0xE59FF000u; /* PC <- code[4] */
        code[3] = (uint32_t)(h->addr + 8u);
        code[4] = (uint32_t)target;
        words = 5;
    } else if (!strcmp(symbol, "_ZN12RenderDevice10BeginFrameEv") &&
               a == 0xE59F3018u && b == 0xE79F3003u) {
        /* This exact prefix loads a fixed GOT displacement, then dereferences
         * native PC+displacement. Embed that native GOT SLOT ADDRESS and still
         * read its current contents on every call. No extra register is touched. */
        uint32_t delta = 0;
        const uintptr_t literal = h->addr + 0x20u;
        if (!in_text(mod, literal, 4)) { ++unsupported; return 0; }
        kuKernelCpuUnrestrictedMemcpy(&delta, (const void *)literal, 4);
        /* The supplied engine's fixed text literal has no relocation. Reject
         * changed literals rather than freeze an unknown mutable expression. */
        if (delta != 0x00AA24B4u) { ++unsupported; return 0; }
        code[0] = 0xE59F3008u;
        code[1] = 0xE5933000u;
        code[2] = 0xE51FF004u;
        code[3] = (uint32_t)(h->addr + 8u);
        code[4] = (uint32_t)(h->addr + 12u + delta);
        words = 5;
    } else {
        ++unsupported;
        return 0;
    }

    const size_t bytes = words * sizeof(uint32_t);
    uintptr_t entry = so_alloc_arena(mod, 0, h->addr, bytes);
    if (!entry) { ++no_space; return 0; }
    kuKernelCpuUnrestrictedMemcpy((void *)entry, code, bytes);
    kuKernelFlushCaches((void *)entry, bytes);
    ++built;
    code_bytes += bytes;
    return entry;
}

void mcsm_engine_continuation_report(void) {
    _log_print(LT_INFO, "CONTINUATION: prepared=%u unsupported=%u allocation_failed=%u code_bytes=%u; supported calls avoid live code writes",
               built, unsupported, no_space, code_bytes);
}
