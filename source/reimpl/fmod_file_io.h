#ifndef MCSM_FMOD_FILE_IO_H
#define MCSM_FMOD_FILE_IO_H

#include <so_util/so_util.h>

/* Install before SoundFileIO2::Initialize registers its callbacks with FMOD. */
void mcsm_fmod_file_io_patch(so_module *engine);
/* Cumulative installed, positive short reads, completed retries, cursor
 * corrections, EOF callbacks, error callbacks. Concurrent snapshot. */
void mcsm_fmod_file_io_snapshot(unsigned values[6]);

#endif
