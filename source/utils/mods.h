#ifndef MCSM_MODS_H
#define MCSM_MODS_H
#include <stddef.h>
void mcsm_prepare_mods(void);
void mcsm_mods_refresh(void);
/* Synchronous pre-game UI only: settle legacy folder merges before selection. */
void mcsm_mods_settings_prepare(void);
int mcsm_mods_catalog_refresh(void);
unsigned mcsm_mod_count(void);
const char *mcsm_mod_name(unsigned index);
/* The mod's own name from its JSON, or the folder name. */
const char *mcsm_mod_title(unsigned index);
/* "v1.2 by Someone - 3 archives", or which mod replaces its files. May be empty. */
const char *mcsm_mod_detail(unsigned index);
/* Why this mod is being skipped, or "". */
const char *mcsm_mod_problem(unsigned index);
/* Settings only: fills the two above by opening every mod folder. */
void mcsm_mods_inspect(void);
/* Swap a mod with its neighbour, -1 up or 1 down, and save the order. */
int mcsm_mod_move(unsigned index,int delta);
/* What the last tidy did with files dropped straight into the mods folder. */
const char *mcsm_mods_notice(void);
/* Bounded, plain text from a top-level description/readme/info .txt file. */
const char *mcsm_mod_description(unsigned index);
/* Whether a switched-on mod wants online files, and its folder with a slash. */
int mcsm_mods_online(char *folder,size_t size);
int mcsm_mod_enabled(unsigned index);
int mcsm_mod_set_enabled(unsigned index,int enabled);
/* Starts in a row with mods on that never showed the game. */
unsigned mcsm_mods_failed_starts(void);
void mcsm_mods_started(void);
#endif
