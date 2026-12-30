#ifndef SOLOADER_IMPORT_INDEX_H
#define SOLOADER_IMPORT_INDEX_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Temporary boot-only index. Entries store source-table index+1; duplicate
 * names preserve the first match, just like the previous linear resolver.
 * Allocation failure retains the native lookup order and linear fallback. */
typedef struct { unsigned *slots, mask; } so_import_index;
static uint32_t so_import_hash(const char *s) {
    uint32_t h=2166136261u;
    for (;*s;++s) h=(h^(unsigned char)*s)*16777619u;
    return h;
}
static so_import_index so_import_index_build(const so_default_dynlib *table, unsigned count) {
    so_import_index index={0};
    if (!count || count>65536u) return index;
    unsigned capacity=2;
    while (capacity<count*2u) capacity*=2u;
    index.slots=calloc(capacity,sizeof(*index.slots));
    if (!index.slots) return index;
    index.mask=capacity-1;
    for (unsigned i=0;i<count;++i) {
        unsigned at=so_import_hash(table[i].symbol)&index.mask;
        while (index.slots[at] && strcmp(table[index.slots[at]-1].symbol,table[i].symbol))
            at=(at+1)&index.mask;
        if (!index.slots[at]) index.slots[at]=i+1;
    }
    return index;
}
static int so_import_index_find(const so_import_index *index,
                                const so_default_dynlib *table, unsigned count,
                                const char *symbol) {
    if (index->slots) {
        unsigned at=so_import_hash(symbol)&index->mask;
        while (index->slots[at]) {
            unsigned i=index->slots[at]-1;
            if (!strcmp(table[i].symbol,symbol)) return (int)i;
            at=(at+1)&index->mask;
        }
    } else {
        for (unsigned i=0;i<count;++i) if (!strcmp(table[i].symbol,symbol)) return (int)i;
    }
    return -1;
}
#endif
