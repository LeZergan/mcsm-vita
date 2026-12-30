#ifndef MCSM_SKIN_FAST_H
#define MCSM_SKIN_FAST_H
#include <stdint.h>
/* One run of vertices that follow the same bones (the engine's layout, 20 bytes). */
typedef struct { uint32_t count, function, unused; uint16_t bone[4]; } SkinRun;
typedef void (*SkinCall)(void *mesh, char *out, const char *in, uint32_t in_stride, uint32_t out_stride,
                         const float *bones, uint32_t count, const SkinRun *run);
/* Position and one packed direction by 1 to 4 bones. Returns 0 without touching
 * anything when a bone is not a plain affine matrix; the engine's code must run then. */
int mcsm_skin_run(unsigned bones_used, char *out, const char *in, uint32_t in_stride, uint32_t out_stride,
                  const float *bones, uint32_t count, const SkinRun *run);
#endif
