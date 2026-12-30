#ifndef MCSM_LIGHT_FAST_H
#define MCSM_LIGHT_FAST_H
#include <stdint.h>
#define ENGINE_CALL __attribute__((pcs("aapcs")))

/* What the two routines need from the engine. */
typedef struct {
    ENGINE_CALL void (*rotate)(float *out, const float *vector, const float *quaternion);
    ENGINE_CALL void (*light_position)(float *out, void *light);
    ENGINE_CALL void (*update_lights)(void *lights, const void *points, const void *soft, const void *directional, int points_n, int soft_n, int directional_n);
    ENGINE_CALL void (*sort_by_toon)(void *first, void *last, int order);
    ENGINE_CALL void (*sort_by_name)(void *first, void *last, int order);
    const uint8_t *old_limits; /* RenderDevice: three point lights and one directional */
    ENGINE_CALL void (*camera_moved)(void *camera);
    ENGINE_CALL void *(*texture)(void *entry);
    const uint32_t *touched, *locked; /* HandleObjectInfo's two frame numbers */
} LightEngine;

/* LightGroupInstance::FindLights. 0: nothing was changed, the engine has to do it. */
int mcsm_find_lights(uint8_t *lights, const uint8_t *group, const float *transform, float grow, const LightEngine *e);
/* RenderObject_Mesh::_UpdateTextureStreaming when no texture of the mesh is
 * loading its details; 0: at least one is, the engine has to do it. */
int mcsm_textures_loaded(uint8_t *mesh, int visible, uint8_t *camera, const LightEngine *e);
#endif
