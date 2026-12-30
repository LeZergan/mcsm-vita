#ifndef MCSM_PACK_READ_CACHE_H
#define MCSM_PACK_READ_CACHE_H
#include <stdint.h>
#include <sys/types.h>
#include <stddef.h>
/* Immutable mounted OBBs only; process-owned descriptors never close or change. */
ssize_t mcsm_pack_read_cached(int fd, unsigned pack, uint32_t file_size,
                            void *buffer, size_t count, off_t offset);
void mcsm_pack_read_snapshot(unsigned values[9]);
void mcsm_pack_read_detail_snapshot(unsigned values[3]);
void mcsm_pack_read_async_snapshot(unsigned values[4]);
int mcsm_pack_read_try_cached(unsigned pack, void *buffer, unsigned count, unsigned at);
#endif
