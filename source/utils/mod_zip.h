#ifndef MCSM_MOD_ZIP_H
#define MCSM_MOD_ZIP_H
#include <stddef.h>
/* Unpack `zip` into the new folder `dest`. Every file is checked against its CRC
 * and nothing appears at `dest` unless all of them are good. Returns 0 on
 * success, or a short reason for the player. `unusable` is set when trying the
 * same file again cannot help. */
const char *mcsm_mod_unzip(const char *zip,const char *dest,int *unusable);
/* Remove what an interrupted unpack left behind. */
void mcsm_mod_unzip_cleanup(void);
/* Delete a folder and everything in it (bounded depth). */
void mcsm_remove_tree(const char *path);
/* Progress label for the next unpack ("INSTALLING MOD" when NULL). */
void mcsm_mod_unzip_label(const char *label);
#endif
