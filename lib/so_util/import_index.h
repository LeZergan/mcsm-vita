/* Name index for the loader's immutable table of default imports. */
#ifndef SO_UTIL_IMPORT_INDEX_H
#define SO_UTIL_IMPORT_INDEX_H

#include "so_util.h"
#include <stdint.h>
#include <string.h>

/* One-based indexes keep the normal build's table at 4 KiB. The load
 * factor stays below 75%, with an empty slot terminating each probe. */
enum { SO_IMPORT_CAP = 2048 };
typedef struct {
    uint16_t slot[SO_IMPORT_CAP];
} so_import_index;

static inline unsigned so_import_bucket(const char *name) {
    uint32_t h = 2166136261u;
    for (const unsigned char *c = (const unsigned char *)name; *c; ++c)
        h = (h ^ *c) * 16777619u;
    return h & (SO_IMPORT_CAP - 1u);
}

/* Return NULL to use linear lookup if allocation failed or a future
 * import table is too large. First definition wins even for duplicate
 * names, matching the original scan. */
static inline const so_import_index *so_import_build(so_import_index *index,
        const so_default_dynlib *table, size_t count) {
    if (!index || count > SO_IMPORT_CAP * 3u / 4u) return NULL;
    memset(index, 0, sizeof(*index));
    for (size_t i = 0; i < count; ++i) {
        const char *name = table[i].symbol;
        if (!name) continue;
        unsigned pos = so_import_bucket(name);
        while (index->slot[pos])
            pos = (pos + 1) & (SO_IMPORT_CAP - 1u);
        index->slot[pos] = (uint16_t)(i + 1);
    }
    return index;
}

static inline const so_default_dynlib *so_import_find(const so_import_index *index,
        const so_default_dynlib *table, size_t count, const char *name) {
    if (!index) {
        for (size_t i = 0; i < count; ++i)
            if (table[i].symbol && !strcmp(name, table[i].symbol)) return &table[i];
        return NULL;
    }
    unsigned pos = so_import_bucket(name);
    while (index->slot[pos]) {
        const so_default_dynlib *entry = &table[index->slot[pos] - 1u];
        if (strcmp(name, entry->symbol) == 0) return entry;
        pos = (pos + 1) & (SO_IMPORT_CAP - 1u);
    }
    return NULL;
}
#endif
