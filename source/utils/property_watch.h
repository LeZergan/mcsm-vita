#ifndef MCSM_PROPERTY_WATCH_H
#define MCSM_PROPERTY_WATCH_H
#include "so_util/so_util.h"
/* Finds a property's listeners without walking the whole list each time. */
void mcsm_property_watch_patch(so_module *engine);
/* Game thread, once per frame. */
void mcsm_property_watch_frame(void);
#endif
