#ifndef MCSM_RUNTIME_PACK_H
#define MCSM_RUNTIME_PACK_H
#include <stdint.h>
#include <stdio.h>
#include "utils/utils.h"

#define MCSM_RUNTIME_DIR DATA_PATH "assets/runtime/"
#define MCSM_RUNTIME_PACK MCSM_RUNTIME_DIR "runtime.pack"
#define MCSM_RUNTIME_FILES 32
#define MCSM_RUNTIME_BYTES 20910863u

typedef struct {
    char name[128];
    uint32_t offset, size, crc;
} McsmRuntimeEntry;

/* Boot-thread only. Published entries are immutable during gameplay. */
int mcsm_runtime_pack_open(int full);
int mcsm_runtime_pack_build(const char *const *names, unsigned count, int complete);
typedef int (*McsmRuntimeWriter)(FILE *,const McsmRuntimeEntry *,unsigned,void *);
/* Write authenticated APK entries directly to one staged/verified pack. */
int mcsm_runtime_pack_build_stream(const McsmRuntimeEntry *files,unsigned count,
                                  McsmRuntimeWriter writer,void *context);
int mcsm_runtime_pack_complete(void);
const McsmRuntimeEntry *mcsm_runtime_pack_entries(unsigned *count);
/* Removes only exact, CRC-matching prepared copies, after a durable pack commit. */
int mcsm_runtime_pack_cleanup(void);
#endif
