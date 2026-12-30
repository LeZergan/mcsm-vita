#ifndef MCSM_TEXTURE_UPDATE_H
#define MCSM_TEXTURE_UPDATE_H

#include <vitaGL.h>

/* Startup-only repairs for the exact pinned vitaGL texture update code. */
void mcsm_texture_update_patch(void);
void mcsm_texture_update_snapshot(unsigned values[6]);
/* GL-owner scope: skip generated transfers that an authored image replaces. */
int mcsm_texture_mip_upload_begin(void);
void mcsm_texture_mip_upload_end(int *active);
int mcsm_texture_mip_wait(void);
/* Levels defined without pixels right after an empty level 0. */
void mcsm_texture_blank_forget(void);
void mcsm_texture_blank_defined(GLuint name,unsigned levels);
int mcsm_texture_blank_begin(GLuint name,unsigned level);
void mcsm_texture_blank_end(void);

#endif
