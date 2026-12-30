#ifndef MCSM_BUFFER_GUARD_H
#define MCSM_BUFFER_GUARD_H
#include <vitaGL.h>
int mcsm_buffer_index_range_valid(GLsizei count, GLenum type, const void *indices);
int mcsm_buffer_vertex_inputs_valid(void);
int mcsm_buffer_is_live(GLuint name);
void mcsm_buffer_retire_deferred(void);
void mcsm_buffer_guard_snapshot(unsigned values[4]);
void mcsm_gl_object_guard_patch(void);
#endif
