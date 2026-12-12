#include "reimpl/miniz_zlib.h"

#if MINIZ_USE_UNALIGNED_LOADS_AND_STORES && MINIZ_LITTLE_ENDIAN && defined(MINIZ_UNALIGNED_USE_MEMCPY)
/* miniz_common.h is #pragma once and already included above, so these
 * replacements are what the miniz sources below see. See miniz_zlib.h. */
#include <string.h>
static inline mz_uint32 mcsm_mz_read_le16(const void *p) { mz_uint16 v; memcpy(&v, p, sizeof(v)); return v; }
static inline mz_uint32 mcsm_mz_read_le32(const void *p) { mz_uint32 v; memcpy(&v, p, sizeof(v)); return v; }
#undef MZ_READ_LE16
#undef MZ_READ_LE32
#define MZ_READ_LE16(p) mcsm_mz_read_le16(p)
#define MZ_READ_LE32(p) mcsm_mz_read_le32(p)
#endif

#include "../../third_party/miniz/miniz_tdef.c"
#include "../../third_party/miniz/miniz_tinfl.c"
#include "../../third_party/miniz/miniz.c"
