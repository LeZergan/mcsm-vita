#ifndef MCSM_ARCHIVE_READ_CACHE_H
#define MCSM_ARCHIVE_READ_CACHE_H
#include <stdint.h>
#include <sys/types.h>
/* fd=-1 probes resident bytes only; EAGAIN means a normal open/read is needed. */
ssize_t mcsm_archive_pread(int fd, unsigned slot, unsigned generation,
                          off_t base, off_t length, void *buffer,
                          size_t count, off_t offset);
void mcsm_archive_read_snapshot(unsigned values[4]);
#endif
