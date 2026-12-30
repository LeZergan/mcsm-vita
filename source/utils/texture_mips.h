#ifndef MCSM_TEXTURE_MIPS_H
#define MCSM_TEXTURE_MIPS_H
#ifdef USE_PVR_PSP2
#include <GLES2/gl2.h>
#else
#include <vitaGL.h>
#endif
/* Authored PVRTC chains only. No generated levels or render-target changes. */
void mcsm_texture_mips_forget(GLuint id);
void mcsm_texture_mips_invalidate(GLuint id);
void mcsm_texture_mips_base(GLuint id,GLenum format,int width,int height,int storage);
void mcsm_texture_mips_storage(GLuint id,GLenum target,int level,int width,int height,GLenum format);
void mcsm_texture_mips_upload(GLuint id,GLenum target,int level,int x,int y,int width,int height,GLenum format,int bytes,const void *data);
GLint mcsm_texture_mips_filter(GLuint id,GLenum target,GLenum pname,GLint requested);
GLint mcsm_texture_mips_resolved(GLuint id,GLint fallback);
void mcsm_texture_mips_snapshot(unsigned values[6]);
int mcsm_texture_empty_define(GLuint id,int width,int height);
int mcsm_texture_empty_cube_define(GLuint id);
void mcsm_texture_depth_shadow(GLuint id,int width,int height);
int mcsm_texture_empty_dimensions(GLuint id,unsigned *width,unsigned *height);
void mcsm_texture_empty_reset(GLuint id);
void mcsm_texture_empty_level(GLuint id,unsigned level,int empty);
int mcsm_texture_level_empty(GLuint id,unsigned level);
void mcsm_texture_levels_generated(GLuint id);
#endif
