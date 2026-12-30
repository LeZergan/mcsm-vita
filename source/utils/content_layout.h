#ifndef MCSM_CONTENT_LAYOUT_H
#define MCSM_CONTENT_LAYOUT_H
#include <dirent.h>
#include <stddef.h>
#include <stdint.h>
/* Unlike this SDK's opendir(), preserve ENOENT for an absent directory. */
DIR *mcsm_content_opendir(const char *path);
/* Startup-only migration. Conflicts and failed moves preserve both inputs. */
void mcsm_content_migrate(const char *legacy,const char *current);
/* Sort recognized episode files from the data root and download wrappers into
 * chapters/chapter01-08. Leave unknown files and managed/mod/save roots alone.
 * Preflight conflicts and compare repeat imports byte-for-byte; never overwrite.
 * Clean exact duplicates/empty wrappers; preserve download metadata internally. */
int mcsm_content_sort_chapters(const char *root,char *error,size_t capacity);
/* Asked about files that may be the APK or a base OBB; answers with MCSM_COPY_*
 * (file_check.h), WHOLE for every other file. */
void mcsm_content_base_check(int (*check)(const char *path,uint32_t size));
int mcsm_content_same_file(const char *a,const char *b);
/* A folder with a modinfo file directly in it is a mod. */
int mcsm_content_has_modinfo(const char *dir);
#endif
