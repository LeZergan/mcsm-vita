/* Which lights fall on a model, and which detail its textures need.
 *
 * RenderObject_Mesh::Render asks for both again for every model that moved: in
 * the episode 5 crowd 5-7% and 2-5% of the game thread.
 *
 * Lights: the engine put them into three sorted trees, one pool block for each
 * light, and copied those into three temporary buffers. Here they are sorted in
 * small arrays on the stack. All numbers are worked out in the engine's order,
 * so the same lights come out in the same order with the same strength. This
 * file is compiled without -ffast-math for that reason.
 *
 * Textures: the detail that a texture needs is only used while it is still
 * being loaded, but the engine worked it out (a logarithm each) for all. */
#include "light_fast.h"
#include <math.h>
#include <string.h>

#define AT(p, off, type) (*(type *)((uintptr_t)(p) + (off)))
enum { LIGHTS = 48 }; /* of one kind around one model; more: the engine's way */

typedef struct { uint8_t *light; float priority; uint8_t key; } Found;
typedef struct { uint8_t *light; float fade, bake; uint8_t baked, pad[3]; } Point;
typedef struct { uint8_t *light; float bake; uint8_t baked, pad[3]; } Soft;
typedef struct { Found item[LIGHTS]; unsigned n; } List;
_Static_assert(sizeof(void *) != 4 || (sizeof(Point) == 16 && sizeof(Soft) == 12), "engine layout");

/* Key lights first, then by priority; equal ones stay in the order they came. */
static inline int add(List *list, uint8_t *light, float priority) {
    if (list->n == LIGHTS || priority != priority) return 0;
    const uint8_t key = AT(light, 174, uint8_t);
    unsigned i = list->n++;
    for (; i; --i) {
        const Found *before = &list->item[i - 1];
        if (key == before->key ? !(priority > before->priority) : !key) break;
        list->item[i] = *before;
    }
    list->item[i] = (Found){ light, priority, key };
    return 1;
}
static inline float square_distance(const float *p, uint8_t *light, const LightEngine *e) {
    float moved[3];
    const float *q = &AT(light, 48, float);
    if (__builtin_expect(AT(light, 175, uint8_t), 0)) { e->light_position(moved, light); q = moved; }
    const float x = p[0] - q[0], y = p[1] - q[1], z = p[2] - q[2];
    float d = x * x;
    d += y * y;
    d += z * z;
    return d;
}
static inline float positive(float v) { return v >= 0.0f ? v : 0.0f; }

/* An entry the model already had keeps its bake time and leaves the old list. */
static void point_entry(uint8_t *lights, uint8_t *light, float fade, Point *out) {
    Point *old = &AT(lights, 28, Point);
    for (unsigned i = 0; i < 4; ++i) {
        if (old[i].light != light) continue;
        *out = old[i];
        out->fade = fade;
        memset(&old[i], 0, sizeof(Point));
        return;
    }
    *out = (Point){ light, fade, 2.0f, 0, { 0 } };
}
static void soft_entry(uint8_t *array, uint8_t *light, Soft *out) {
    const int n = AT(array, 4, int);
    Soft *old = AT(array, 12, Soft *);
    for (int i = 0; i < n; ++i) {
        if (old[i].light != light) continue;
        *out = old[i];
        for (int k = i; k < n - 1; ++k) old[k] = old[k + 1];
        AT(array, 4, int) = n - 1;
        return;
    }
    *out = (Soft){ light, 2.0f, 0, { 0 } };
}
static int any_baked(const uint8_t *lights) {
    const Point *p = &AT(lights, 28, const Point);
    if (p[0].baked | p[1].baked | p[2].baked | p[3].baked) return 1;
    for (unsigned array = 92; array <= 108; array += 16) {
        const Soft *s = AT(lights, array + 12, const Soft *);
        for (int i = 0; i < AT(lights, array + 4, int); ++i) if (s[i].baked) return 1;
    }
    return 0;
}

int mcsm_find_lights(uint8_t *lights, const uint8_t *group, const float *transform, float grow, const LightEngine *e) {
    if (*e->old_limits) return 0;
    const float radius = AT(lights, 164, float) * grow, half = radius * 0.5f;
    float turned[3], p[3];
    e->rotate(turned, &AT(lights, 152, float), transform);
    for (unsigned i = 0; i < 3; ++i) p[i] = transform[4 + i] + turned[i];

    List near, wide, soft;
    near.n = wide.n = soft.n = 0;
    uint8_t *ambient = NULL, *shadow = NULL, *shine = NULL;
    float ambient_far = 0.0f, shine_far = 0.0f;
    const uintptr_t *const end = group ? &AT(group, 40, const uintptr_t) : NULL;
    if (group) for (const uintptr_t *node = (const uintptr_t *)end[0]; node != end; ) {
        uint8_t *const light = (uint8_t *)node[2];
        node = (const uintptr_t *)node[0];
        if (node != end) {
            const uint8_t *next = (const uint8_t *)node[2];
            __builtin_prefetch(next + 172); __builtin_prefetch(next + 216); __builtin_prefetch(next + 48);
            __builtin_prefetch((const void *)node[0]);
        }
        if (!AT(light, 172, uint8_t) || (AT(light, 216, float) == 0.0f && AT(light, 220, float) == 0.0f &&
            AT(light, 224, float) == 0.0f && AT(light, 228, float) == 0.0f)) continue;
        const uint32_t type = AT(light, 64, uint32_t);
        if (type == 2 || type == 10) {
            const float d = square_distance(p, light, e);
            if (type == 2) { if (!ambient || ambient_far > d) { ambient = light; ambient_far = d; } }
            else if (!shine || shine_far > d) { shine = light; shine_far = d; }
            continue;
        }
        if (type == 3 || type == 4 || type == 9) shadow = light;
        if (type != 0 && type != 1 && type != 7 && type != 8) continue;
        float far = 0.0f;
        if (type) {
            far = sqrtf(square_distance(p, light, e));
            if (far - radius > AT(light, 232, float)) continue;
        }
        float grey = AT(light, 184, float) * 0.3f;
        grey += AT(light, 188, float) * 0.59f;
        grey += AT(light, 192, float) * 0.11f;
        float strength = AT(light, 72, float) * AT(light, 68, float) * grey;
        if (type != 1) { if (!add(type ? &soft : &wide, light, strength)) return 0; continue; }

        const float from = AT(light, 236, float), wrap = AT(light, 240, float);
        float range = AT(light, 232, float) - from;
        if (!(range >= 0.01f)) range = 0.01f;
        range = 1.0f / range;
        const float a = positive(1.0f - positive(far - half - from) * range);
        const float b = positive(1.0f - positive(half - from + far) * range);
        float reach = b * b;
        reach += a * a;
        if (wrap < 0.0f) strength *= 0.01f; else strength += wrap;
        strength += 0.5f + AT(light, 92, float) * 0.5f;
        float priority = reach * 0.5f * strength;
        if (light == AT(lights, 28, uint8_t *)) priority *= 10.0f; /* the first light stays first */
        if (!add(&near, light, priority)) return 0;
    }

    /* The nearest four, the fourth fading towards the next one in line. */
    Point point[4];
    Soft point_soft[2 * LIGHTS], direction[LIGHTS + 1];
    int points = 0, softs = 0, directions = 0;
    unsigned used = 0;
    float before = 100000.0f;
    uint8_t before_key = 1;
    while (used < near.n && points < 4) {
        const Found *now = &near.item[used++], *next = now + 1;
        float fade = 1.0f;
        if (points == 3 && used < near.n && next->key == now->key) {
            const float range = (before_key == now->key ? before : now->priority + 0.1f) - next->priority;
            if (range > 0.0f) {
                const float left = (now->priority - next->priority) / range;
                if (1.0f - left >= 0.0f) fade = left;
            }
        }
        if (fade > 1e-6f) point_entry(lights, now->light, fade, &point[points++]);
        else soft_entry(lights + 92, now->light, &point_soft[softs++]);
        before = now->priority; before_key = now->key;
    }
    while (used < near.n) soft_entry(lights + 92, near.item[used++].light, &point_soft[softs++]);
    for (unsigned i = 0; i < soft.n; ++i) soft_entry(lights + 92, soft.item[i].light, &point_soft[softs++]);
    for (unsigned i = 0; i < wide.n; ++i) soft_entry(lights + 108, wide.item[i].light, &direction[directions++]);

    if (AT(lights, 202, uint8_t)) { if (points > 1) e->sort_by_toon(point, point + points, 0); }
    else if (points > 2) e->sort_by_name(point + 1, point + points, 0);
    if (any_baked(lights)) AT(lights, 196, uint8_t) = 1;
    e->update_lights(lights, point, point_soft, direction, points, softs, directions);
    AT(lights, 124, uint8_t *) = ambient;
    AT(lights, 128, uint8_t *) = shadow;
    AT(lights, 132, uint8_t *) = shine;
    return 1;
}

static inline float larger(float a, float b) { return a - b >= 0.0f ? a : b; }
int mcsm_textures_loaded(uint8_t *mesh, int visible, uint8_t *camera, const LightEngine *e) {
    const float size = AT(mesh, 836, float), smallest = 1e-6f;
    float scale = larger(fabsf(size * AT(mesh, 840, float)), fabsf(size * AT(mesh, 844, float)));
    const float z = fabsf(size * AT(mesh, 848, float));
    scale = larger(scale, z >= smallest ? z : smallest);
    if (AT(camera, 368, uint8_t)) e->camera_moved(camera);
    const float *m = &AT(mesh, 1200, float), *c = &AT(mesh, 748, float), *eye = &AT(camera, 192, float);
    float far = 0.0f;
    for (unsigned i = 0; i < 3; ++i) {
        const float d = eye[i] - m[12 + i] - c[0] * m[i] - c[1] * m[4 + i] - c[2] * m[8 + i];
        far += d * d;
    }
    far = sqrtf(far);
    far -= scale * AT(mesh, 760, float);
    if (!(far >= smallest)) far = smallest;
    if (!(AT(mesh, 48, uint32_t) & 4u)) {
        const float moved = far - AT(mesh, 1392, float);
        if (moved < 0.5f && moved > -0.001f) return 1;
    }
    for (unsigned kind = 0; kind < 14; ++kind) {
        for (int i = 0; i < AT(mesh, 492 + 16 * kind, int); ++i) {
            uint8_t *const entry = AT(mesh, 500 + 16 * kind, uint8_t *) + 256 * i;
            if (AT(entry, 36, uint8_t) || AT(entry, 236, uint32_t)) continue;
            uint8_t *const handle = AT(entry, 244, uint8_t *);
            if (visible && handle) { AT(handle, 40, uint32_t) = *e->touched; AT(handle, 44, uint32_t) = *e->locked; }
            const uint8_t *texture = AT(entry, 248, const uint8_t *);
            if (!texture) texture = e->texture(entry);
            else if (handle) AT(handle, 40, uint32_t) = *e->touched;
            if (texture && AT(texture, 304, uint32_t) && AT(texture, 220, uint32_t)) return 0;
        }
    }
    AT(mesh, 1392, float) = far;
    return 1;
}
