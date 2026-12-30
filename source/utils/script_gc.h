#pragma once
#include "so_util/so_util.h"
/* The script engine's garbage collector finds its next objects already fetched. */
void mcsm_script_gc_patch(so_module *engine);
