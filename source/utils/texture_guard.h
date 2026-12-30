#ifndef MCSM_TEXTURE_GUARD_H
#define MCSM_TEXTURE_GUARD_H
#include <vitaGL.h>
int mcsm_texture_bind_valid(GLenum target,GLuint name);
int mcsm_texture_bound_valid(GLenum target);
int mcsm_texture_upload_valid(GLenum target);
int mcsm_texture_delete_valid(GLsizei count,const GLuint *names);
#endif
