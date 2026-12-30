#ifndef MCSM_GAME_DATA_H
#define MCSM_GAME_DATA_H
#include <stdio.h>
#include <stdint.h>
#include <sys/stat.h>
#include <dirent.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Called on the boot thread before loading any Android modules. */
void mcsm_data_prepare(void);
int mcsm_data_active(void);
void mcsm_data_report_io(void);
const char *mcsm_data_library_path(const char *name);
/* Only returns a virtual, read-only mapping; physical overrides win. */
int mcsm_data_lookup(const char *path, char *physical, size_t cap, off_t *base, off_t *length);
/* Process-owned original OBB handles; pread never changes their file positions. */
int mcsm_data_shared_pack(const char *physical_path);
ssize_t mcsm_data_pread_pack(int pack, void *buffer, size_t count, off_t offset);
/* Resolve an Android asset once. Returns 1 for a mounted slice, 0 for
 * a regular loose file and -1 for absence or an IO error. */
int mcsm_asset_resolve(const char *path,char *physical,size_t cap,off_t *base,off_t *length);
/* Out of open files: closes idle chapter files until at most `limit` are open. */
void mcsm_data_release_files(unsigned limit);
int mcsm_data_stat(const char *path, struct stat *st);
/* Fallback after an already-failed native stat/lstat/access. Preserve errors
 * such as EACCES and avoid probing the same absent file a second time. */
int mcsm_data_stat_missing(const char *path, struct stat *st, int native_error);
FILE *mcsm_data_fopen(const char *path);
FILE *mcsm_data_fdopen(int fd);
typedef struct McsmDataDirectory McsmDataDirectory;
McsmDataDirectory *mcsm_data_opendir(const char *path);
struct dirent *mcsm_data_readdir(McsmDataDirectory *dir);
int mcsm_data_closedir(McsmDataDirectory *dir);
#ifdef __cplusplus
}
#endif
#endif
