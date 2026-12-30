#ifndef MCSM_PROGRAM_WRITER_H
#define MCSM_PROGRAM_WRITER_H
#include <stdint.h>

/* Binary bytes remain immutable until the GL owner reaps a completed record.
 * Worker result fields are published together by a release/acquire state. */
typedef struct {
    uint64_t key;
    uint32_t format, size;
    unsigned char *data;
    uint32_t offset, checksum, tail;
    int error, packed;
} McsmProgramWrite;
typedef void (*McsmProgramWriteFn)(McsmProgramWrite *);
typedef void (*McsmProgramFlushFn)(void);
typedef void (*McsmProgramPublishFn)(const McsmProgramWrite *);
int mcsm_program_writer_start(McsmProgramWriteFn write, McsmProgramFlushFn flush);
int mcsm_program_writer_active(void);
int mcsm_program_writer_enqueue(uint64_t key, uint32_t format, const void *data, uint32_t size);
int mcsm_program_writer_pending(uint64_t key);
/* GL-owner-only APIs. lookup: 1 caller-owned allocation, 0 absent, -1 OOM. */
int mcsm_program_writer_lookup(uint64_t key, uint32_t *format, void **data, uint32_t *size);
void mcsm_program_writer_reap(McsmProgramPublishFn publish);
#endif
