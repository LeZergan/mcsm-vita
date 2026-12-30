#ifndef MCSM_BOOT_SETTINGS_H
#define MCSM_BOOT_SETTINGS_H
#include <stdint.h>
typedef struct { uint32_t magic,version,fps,resolution,language,mods_enabled,crc; } McsmBootOptions;
/* language: 0-6 English..Chinese, or Automatic = the Vita's own language. */
#define MCSM_LANGUAGE_AUTO 7u
/* The Vita's language as a game language (0-6), looked up once. */
unsigned mcsm_vita_language(void);
/* 1: the Vita uses a language the game does not have, so it is English. */
int mcsm_vita_language_missing(void);
int mcsm_boot_options_load(McsmBootOptions *options);
int mcsm_boot_options_save(const McsmBootOptions *options);
void mcsm_boot_settings_prepare(void);
void mcsm_boot_settings_flush(void);
int mcsm_language_index(const char *value);
const char *mcsm_language_code(void);
unsigned mcsm_ui_language(void);
const char *mcsm_language_name(void);
/* The name the game's own files use for language 0-6. */
const char *mcsm_language_name_at(unsigned language);
const char *mcsm_language_locale(void);
int mcsm_game_language_save(unsigned language);
/* Start arguments, checked before mcsm_boot_settings_start(). */
void mcsm_boot_settings_args(int argc,char *const argv[]);
void mcsm_boot_settings_start(void);
/* Once a second from the lifecycle worker, for the LiveArea's Settings button. */
void mcsm_settings_livearea_poll(void);
/* Compatibility entrypoints: neither can open a menu after startup returns. */
void mcsm_boot_settings_check(void);
void mcsm_boot_settings_finish(void);
int mcsm_mods_enabled(void);
void mcsm_settings_button(int down);
int mcsm_settings_blocks_input(void);
int mcsm_settings_present(void);
#endif
