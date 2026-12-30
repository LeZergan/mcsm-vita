#pragma once
#include "so_util/so_util.h"
/* Loops of the sound library in NEON: the three-band equalizer and the
 * transform of the Vorbis decoder. */
void mcsm_sound_fast_patch(so_module *fmod);
