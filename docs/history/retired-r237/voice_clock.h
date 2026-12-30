#ifndef MCSM_VOICE_CLOCK_H
#define MCSM_VOICE_CLOCK_H
#include "so_util/so_util.h"
void mcsm_voice_clock_patch(so_module *engine);
void mcsm_voice_clock_snapshot(unsigned values[9]);
void mcsm_voice_binding_snapshot(unsigned values[6]);
void mcsm_voice_route_snapshot(unsigned values[5]);
void mcsm_voice_source_snapshot(unsigned values[3]);
#endif
