#ifndef MCSM_FILE_CHECK_H
#define MCSM_FILE_CHECK_H
#include <stdint.h>
/* Copies over FTP are often cut short, or changed by a text-mode transfer. Every
 * Telltale archive states its own length, so that shows without reading it all. */
/* 1 whole, 0 cut short, 2 another kind of file, -1 could not be read. */
int mcsm_archive_whole(const char *path,uint32_t size);
/* CRC-32 of `size` bytes from `offset`. `step` is told about every part read. */
int mcsm_file_crc(const char *path,uint32_t offset,uint32_t size,uint32_t *crc,void (*step)(uint32_t bytes));
/* The known files of episodes 2-8 (episode_files.h), one copy of the Android
 * PowerVR release. Another release may differ: use it to warn, not to refuse. */
typedef struct { const char *name; uint32_t size,crc; unsigned episode; } McsmKnownFile;
int mcsm_known_file(const char *name,uint32_t size,McsmKnownFile *out);
int mcsm_known_at(unsigned index,McsmKnownFile *out);
/* The original spelling of a known name copied in other letter case, or NULL. */
const char *mcsm_known_name(const char *name);
/* What one of several copies of a file is worth. Only CUT is proof of damage:
 * ODD (the known size with other contents, another header) may be a mod. */
enum { MCSM_COPY_UNREAD=-1, MCSM_COPY_CUT, MCSM_COPY_ODD, MCSM_COPY_WHOLE, MCSM_COPY_GOOD };
int mcsm_copy_state(const char *path,const char *name,uint32_t size,void (*step)(uint32_t bytes));
/* ".filepart", ".crdownload", ...: left while, or after, a copy was interrupted. */
int mcsm_partial_name(const char *name);
#endif
