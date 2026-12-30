#ifndef MCSM_PLUGINS_H
#define MCSM_PLUGINS_H
/* Settings -> Plugins: required and suggested Vita plugins, checked live. */
#include "utils/setup_screen.h"
#define MCSM_PLUGIN_ROWS 5u
/* Fills `rows` (MCSM_PLUGIN_ROWS of them) and returns how many were filled.
 * Every text is an English key of the translation table. */
unsigned mcsm_plugins_inspect(McsmPluginRow *rows);
/* One status line for the whole page. */
const char *mcsm_plugins_summary(const McsmPluginRow *rows, unsigned count);
#endif
