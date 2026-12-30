#ifndef MCSM_CHAPTER_IMPORT_H
#define MCSM_CHAPTER_IMPORT_H
#include <stddef.h>
/* Raw NCTT OBBs are returned unchanged. ZIP OBBs are prepared once as an
 * uncompressed container. Closed staged output is read back against the source
 * directory and CRCs before publication; stale sidecars are preserved. The caller
 * removes a consumed ZIP only after verified preparation and mount. */
int mcsm_chapter_prepare(const char *source, char *mounted, size_t cap);
void mcsm_chapter_core_add(const char *name,unsigned masks[9]);
int mcsm_chapter_core_complete(const unsigned masks[9]);
/* Boot-only sorting hints, never a substitute for import/hash validation.
 * Zero means unknown, mixed episodes, unsupported, or unreadable. */
unsigned mcsm_chapter_name_episode(const char *name);
unsigned mcsm_chapter_container_episode(const char *path);
#endif
