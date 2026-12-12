#ifndef SOLOADER_MINIZ_ZLIB_H
#define SOLOADER_MINIZ_ZLIB_H

#define MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_STDIO

/* ★ LOAD TIME: the engine's zlib imports (inflate for every compressed archive
 * block) are served by this miniz. Its fast paths -- 8-byte match copies and
 * 16-bit bit-buffer refills -- are compiled out unless the target is declared
 * unaligned-capable, and miniz only does that automatically for x86. On the
 * Vita's Cortex-A9 they fell back to 3-byte and byte-by-byte loops.
 *
 * ARMv7 handles unaligned LDR/LDRH/STR/STRH in hardware, and GCC defines
 * __ARM_FEATURE_UNALIGNED exactly when it is allowed to emit them, so the switch
 * is gated on that: a toolchain without it builds as before. The paired-word
 * LDRD/LDM forms DO fault when unaligned, which is why MINIZ_UNALIGNED_USE_MEMCPY
 * is set as well: every access the switch enables then goes through a fixed-size
 * memcpy, which the compiler turns into single unaligned word loads/stores and
 * never merges on an alignment assumption. miniz_zlib.c applies the same rule to
 * the MZ_READ_LE16/32 macros, which would otherwise be plain pointer casts. */
#if defined(__ARM_FEATURE_UNALIGNED) && !defined(MINIZ_USE_UNALIGNED_LOADS_AND_STORES)
#define MINIZ_USE_UNALIGNED_LOADS_AND_STORES 1
#define MINIZ_UNALIGNED_USE_MEMCPY
#endif

#include "../../third_party/miniz/miniz.h"

#endif
