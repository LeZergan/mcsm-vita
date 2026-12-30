/* Removes waits the game does not need while it loads. */
#pragma once
#include "so_util/so_util.h"

void mcsm_load_wait_patch(so_module *engine);
/* Once per game frame, on the game thread. */
void mcsm_load_wait_frame(void);
