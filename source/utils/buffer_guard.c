/* The pinned NO_DEBUG/BUFFERS_SPEEDHACK driver performs unbounded memcpy and
 * returns ptr+offset from maps, even for absent/undersized storage. Check the
 * CURRENT native VBO, not remembered allocation sizes. The r193 core detects
 * corrupted GPU-heap metadata during a later glBufferData allocation; it does
 * not identify the earlier writer. These guards close the unchecked write/map
 * paths and report any rejected request without scanning the graphics heap. */
#include <vitaGL.h>
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/dmac.h>
#include <kubridge/kubridge.h>
#include "buffer_guard.h"
#include "logger.h"

typedef struct { void *ptr; uint32_t size, allocation, last_frame; unsigned char mapped; } Vbo;
_Static_assert(sizeof(Vbo)==20 && offsetof(Vbo,mapped)==16,"pinned VBO layout");
_Static_assert(sizeof(GLsizeiptr)==4 && sizeof(GLintptr)==4,"32-bit GL range ABI");
extern GLuint vertex_array_unit, uniform_array_unit;
extern const GLuint *cur_vao; /* pinned VAO has index_array_unit at +0 */
extern GLenum vgl_error;
extern void *gpu_alloc_mapped_aligned(size_t,size_t,int);
extern uint32_t vgl_framecount;
extern int frame_purge_idx,frame_elem_purge_idx;
extern void *frame_purge_list[4][16384];
extern void vgl_free(void *);
extern void __real_glBufferSubData(GLenum, GLintptr, GLsizeiptr, const void *);
extern void __real_glNamedBufferSubData(GLuint, GLintptr, GLsizeiptr, const void *);
extern void *__real_glMapBufferRange(GLenum, GLintptr, GLsizeiptr, GLbitfield);
extern void *__real_glMapNamedBufferRange(GLuint, GLintptr, GLsizeiptr, GLbitfield);
static atomic_uint rejected_copy, rejected_map, rejected_storage, allocation_failed;
extern void resetVao(void *);
extern void __real_glBindVertexArray(GLuint);
extern void __real_glDeleteVertexArrays(GLsizei,const GLuint *);
extern void __real_glBindBuffer(GLenum,GLuint);
extern void __real_glDeleteBuffers(GLsizei,const GLuint *);
extern void __real_glVertexAttribPointer(GLuint,GLint,GLenum,GLboolean,GLsizei,const void *);
extern void *__real_glMapBuffer(GLenum,GLenum);
extern GLboolean __real_glUnmapBuffer(GLenum);
extern void __real_glGetBufferParameteriv(GLenum,GLenum,GLint *);
extern void mcsm_vb_forget_gl_buffer(unsigned int);
/* Keep the exact20-byte prefix used by native draws and the loader's storage
 * rotation. Public deletion and retained VAO references are separate ownership. */
typedef struct BufferObject {Vbo native;struct BufferObject *next;uint32_t refs,flags;} BufferObject;
_Static_assert(offsetof(BufferObject,next)==20 && sizeof(BufferObject)==32,"pinned buffer prefix");
static BufferObject *buffer_live[1024];
static unsigned buffer_deferred;
static unsigned object_bucket(GLuint name) {return ((name>>4)^(name>>14))&1023u;}
static BufferObject **buffer_link(GLuint name) {
    BufferObject **link=&buffer_live[object_bucket(name)];
    while(*link && (GLuint)(uintptr_t)*link!=name)link=&(*link)->next;
    return link;
}
static BufferObject *buffer_object(GLuint name,int retained) {
    BufferObject *object=name?*buffer_link(name):NULL;
    return object && (retained || !(object->flags&1u))?object:NULL;
}
int mcsm_buffer_is_live(GLuint name) {
    BufferObject *object=buffer_object(name,0);
    return object && (object->flags&2u);
}
/* A saturated native retirement bucket delays physical destruction, never
 * invalidates GL deletion or overwrites the next bucket. The collector retries
 * only deferred zero-reference objects after its normal four-phase rotation. */
static void buffer_destroy(BufferObject *object) {
    if(!(object->flags&1u) || object->refs)return;
    const Vbo *vbo=&object->native;
    if(vbo->ptr && vbo->last_frame!=UINT32_MAX && vgl_framecount-vbo->last_frame<=4u &&
       ((unsigned)frame_purge_idx>=4 || (unsigned)frame_elem_purge_idx>=16384u)) {
        buffer_deferred=1;return;
    }
    GLuint name=(GLuint)(uintptr_t)object;
    *buffer_link(name)=object->next;
    __real_glDeleteBuffers(1,&name);
}
static void buffer_ref(GLuint name) {
    BufferObject *object=buffer_object(name,1);if(object)++object->refs;
}
static void buffer_unref(GLuint name) {
    BufferObject *object=buffer_object(name,1);
    if(object && object->refs) {--object->refs;buffer_destroy(object);}
}
void mcsm_buffer_retire_deferred(void) {
    if(!buffer_deferred)return;
    buffer_deferred=0;
    for(unsigned i=0;i<1024;++i) {
        BufferObject *object=buffer_live[i];
        while(object) {BufferObject *next=object->next;buffer_destroy(object);object=next;}
    }
}
/* Element binding at0 and16 attribute VBO pointers at84 are the native VAO
 * references. Disabled attributes still retain their captured buffers. */
static GLuint vao_buffer(const void *vao,unsigned slot) {
    GLuint name;memcpy(&name,(const unsigned char *)vao+(slot?84u+4u*(slot-1u):0u),4);return name;
}
/* Append an intrusive registry link after the unchanged424-byte native prefix.
 * The table holds bucket heads only: live capacity follows actual allocations,
 * with no fixed object limit or second allocation that can fail mid-creation. */
typedef struct VaoObject {unsigned char native[424];struct VaoObject *next;uint32_t detached;} VaoObject;
_Static_assert(offsetof(VaoObject,next)==424,"pinned VAO prefix");
static VaoObject *vao_live[1024];
static uint32_t default_detached,*current_detached=&default_detached;
static unsigned vao_bucket(GLuint name) {return object_bucket(name);}
static VaoObject **vao_link(GLuint name) {
    VaoObject **link=&vao_live[vao_bucket(name)];
    while(*link && (GLuint)(uintptr_t)*link!=name)link=&(*link)->next;
    return link;
}
void __wrap_glBindVertexArray(GLuint name) {
    VaoObject *object=name?*vao_link(name):NULL;
    if(name && !object) {vgl_error=GL_INVALID_OPERATION;return;}
    __real_glBindVertexArray(name);
    current_detached=object?&object->detached:&default_detached;
}
void __wrap_glDeleteVertexArrays(GLsizei count,const GLuint *names) {
    if(count<0 || (count && !names)) {vgl_error=GL_INVALID_VALUE;return;}
    for(GLsizei i=0;i<count;++i) {
        const GLuint name=names[i];
        if(!name)continue;
        VaoObject **link=vao_link(name),*object=*link;
        if(!object)continue;
        if((unsigned)frame_purge_idx>=4 || (unsigned)frame_elem_purge_idx>=16384u) {
            vgl_error=GL_OUT_OF_MEMORY;return;
        }
        if((uintptr_t)cur_vao==(uintptr_t)object) {
            __real_glBindVertexArray(0);current_detached=&default_detached;
        }
        *link=object->next;
        GLuint buffers[17];
        for(unsigned slot=0;slot<17;++slot)buffers[slot]=vao_buffer(object,slot);
        /* Reserve/retire the VAO pool first. Buffer final-reference release can
         * then defer when that consumes the last queue entry. Never enqueue
         * additional buffers before native deletion's unchecked pool append. */
        __real_glDeleteVertexArrays(1,&name);
        for(unsigned slot=0;slot<17;++slot)buffer_unref(buffers[slot]);
    }
}

/* Native GenVertexArrays passes failed vglMalloc straight to resetVao, which
 * writes through NULL. Its GPU attribute-pool failure also publishes an object
 * with NULL attribute storage. No object in this batch has been submitted yet. */
void __wrap_glGenVertexArrays(GLsizei count,GLuint *names) {
    if (count<0 || (count && !names)) { vgl_error=GL_INVALID_VALUE;return; }
    GLsizei made=0;
    for (;made<count;++made) {
        unsigned char *vao=vglMalloc(sizeof(VaoObject));
        if (!vao) break;
        memset(vao,0,424);
        resetVao(vao);
        uint32_t pool;memcpy(&pool,vao+412,4);
        if (!pool) { vgl_free(vao);break; }
        names[made]=(GLuint)(uintptr_t)vao;
    }
    if (made==count) {
        for(GLsizei i=0;i<count;++i) {
            VaoObject *object=(VaoObject *)(uintptr_t)names[i];
            unsigned bucket=vao_bucket(names[i]);object->next=vao_live[bucket];object->detached=0;vao_live[bucket]=object;
        }
        return;
    }
    for (GLsizei i=0;i<made;++i) {
        unsigned char *vao=(unsigned char *)(uintptr_t)names[i];
        uint32_t pool;memcpy(&pool,vao+412,4);
        vgl_free((void *)(uintptr_t)pool);vgl_free(vao);
    }
    for (GLsizei i=0;i<count;++i) names[i]=0;
    atomic_fetch_add_explicit(&allocation_failed,1,memory_order_relaxed);
    vgl_error=GL_OUT_OF_MEMORY;
}

/* Pinned glGenBuffers dereferences vglMalloc(20) without testing its result.
 * Construct the same native object, with defined initial metadata, and unwind
 * a partial batch if allocation fails. No live buffer has been published to
 * the caller before this function returns. */
void __wrap_glGenBuffers(GLsizei count, GLuint *names) {
    if (count < 0 || (count && !names)) {vgl_error=GL_INVALID_VALUE;return;}
    for (GLsizei i=0;i<count;++i) {
        BufferObject *object=vglMalloc(sizeof(*object));
        if (!object) {
            for (GLsizei j=0;j<i;++j) vgl_free((void *)(uintptr_t)names[j]);
            for (GLsizei j=0;j<count;++j) names[j]=0;
            atomic_fetch_add_explicit(&allocation_failed,1,memory_order_relaxed);
            vgl_error=GL_OUT_OF_MEMORY;
            return;
        }
        *object=(BufferObject){.native.last_frame=UINT32_MAX};
        names[i]=(GLuint)(uintptr_t)object;
    }
    for(GLsizei i=0;i<count;++i) {
        BufferObject *object=(BufferObject *)(uintptr_t)names[i];unsigned bucket=object_bucket(names[i]);
        object->next=buffer_live[bucket];buffer_live[bucket]=object;
    }
}

static int valid_target(GLenum target) {
    if (target==GL_ARRAY_BUFFER || target==GL_ELEMENT_ARRAY_BUFFER || target==GL_UNIFORM_BUFFER) return 1;
    vgl_error=GL_INVALID_ENUM;return 0;
}

static Vbo *bound(GLenum target) {
    GLuint name=target==GL_ARRAY_BUFFER?vertex_array_unit:target==GL_UNIFORM_BUFFER?uniform_array_unit:
        target==GL_ELEMENT_ARRAY_BUFFER && cur_vao?*cur_vao:0;
    BufferObject *object=buffer_object(name,1);return object?&object->native:NULL;
}

void __wrap_glBindBuffer(GLenum target,GLuint name) {
    if(!valid_target(target))return;
    BufferObject *object=buffer_object(name,0);
    if(name && !object) {vgl_error=GL_INVALID_OPERATION;return;}
    GLuint old=target==GL_ELEMENT_ARRAY_BUFFER && cur_vao?*cur_vao:0;
    if(target==GL_ELEMENT_ARRAY_BUFFER && !cur_vao) {vgl_error=GL_INVALID_OPERATION;return;}
    if(target==GL_ELEMENT_ARRAY_BUFFER && old!=name)buffer_ref(name);
    __real_glBindBuffer(target,name);
    if(object)object->flags|=2u;
    if(target==GL_ELEMENT_ARRAY_BUFFER && old!=name)buffer_unref(old);
}
void __wrap_glDeleteBuffers(GLsizei count,const GLuint *names) {
    if(count<0 || (count && !names)) {vgl_error=GL_INVALID_VALUE;return;}
    for(GLsizei i=0;i<count;++i) {
        const GLuint name=names[i];BufferObject *object=buffer_object(name,0);
        if(!object)continue;
        ++object->refs;object->flags|=1u; /* hold through recursive cache cleanup */
        if(vertex_array_unit==name)__real_glBindBuffer(GL_ARRAY_BUFFER,0);
        if(uniform_array_unit==name)__real_glBindBuffer(GL_UNIFORM_BUFFER,0);
        if(cur_vao)for(unsigned slot=0;slot<17;++slot)if(vao_buffer(cur_vao,slot)==name) {
            const GLuint zero=0;
            if(!slot)__real_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,0);
            else {
                memcpy((unsigned char *)(uintptr_t)cur_vao+84u+4u*(slot-1u),&zero,4);
                *current_detached|=1u<<(slot-1u);
            }
            buffer_unref(name);
        }
        mcsm_vb_forget_gl_buffer(name);
        buffer_unref(name);
    }
}
void __wrap_glVertexAttribPointer(GLuint index,GLint size,GLenum type,GLboolean normalized,
                                GLsizei stride,const void *pointer) {
    if(index>=16 || size<1 || size>4 || stride<0 || stride>65535) {vgl_error=GL_INVALID_VALUE;return;}
    switch(type) {
        case GL_BYTE:case GL_UNSIGNED_BYTE:case GL_SHORT:case GL_UNSIGNED_SHORT:
        case GL_FLOAT:case 0x140bu:case 0x8d61u:break;
        default:vgl_error=GL_INVALID_ENUM;return;
    }
    if(!cur_vao || (vertex_array_unit && !buffer_object(vertex_array_unit,0))) {vgl_error=GL_INVALID_OPERATION;return;}
    GLuint old=vao_buffer(cur_vao,index+1u),name=vertex_array_unit;
    if(old!=name)buffer_ref(name);
    __real_glVertexAttribPointer(index,size,type,normalized,stride,pointer);
    *current_detached&=~(1u<<index);
    if(old!=name)buffer_unref(old);
}
int mcsm_buffer_vertex_inputs_valid(void) {
    uint32_t enabled=0;if(cur_vao)memcpy(&enabled,(const unsigned char *)cur_vao+148u,4);
    if(enabled&*current_detached) {vgl_error=GL_INVALID_OPERATION;return 0;}
    return 1;
}

/* The pinned NO_DEBUG attribute entrypoints omit their index checks. Generic
 * setters can overwrite the intrusive VAO link and queries can read outside the
 * object. Keep valid calls native, including its attribute pool/retirement rules. */
static int attribute_index_valid(GLuint index) {
    if(index>=16u) {vgl_error=GL_INVALID_VALUE;return 0;}
    if(!cur_vao) {vgl_error=GL_INVALID_OPERATION;return 0;}
    return 1;
}
static int attribute_value_valid(GLuint index,unsigned count,const void *value) {
    if(!attribute_index_valid(index))return 0;
    if(!value) {vgl_error=GL_INVALID_VALUE;return 0;}
    uint32_t pool[3];memcpy(pool,(const unsigned char *)cur_vao+412u,sizeof(pool));
    /* Native reserve_attrib_pool wraps to base when the tail is too short.
     * Reject missing/undersized storage before native publication or copying.
     * Subtraction avoids the native cursor-addition overflow on bad metadata. */
    if(!pool[0] || ((pool[0]|pool[1]|pool[2])&3u) || pool[2]<pool[0] ||
       pool[2]-pool[0]<count*4u || pool[1]<pool[0] || pool[1]>pool[2]) {
        vgl_error=GL_OUT_OF_MEMORY;return 0;
    }
    return 1;
}
extern void __real_glVertexAttrib1f(GLuint,GLfloat);
extern void __real_glVertexAttrib2f(GLuint,GLfloat,GLfloat);
extern void __real_glVertexAttrib3f(GLuint,GLfloat,GLfloat,GLfloat);
extern void __real_glVertexAttrib4f(GLuint,GLfloat,GLfloat,GLfloat,GLfloat);
void __wrap_glVertexAttrib1f(GLuint index,GLfloat x) {
    if(attribute_value_valid(index,1,&x))__real_glVertexAttrib1f(index,x);
}
void __wrap_glVertexAttrib2f(GLuint index,GLfloat x,GLfloat y) {
    if(attribute_value_valid(index,2,&x))__real_glVertexAttrib2f(index,x,y);
}
void __wrap_glVertexAttrib3f(GLuint index,GLfloat x,GLfloat y,GLfloat z) {
    if(attribute_value_valid(index,3,&x))__real_glVertexAttrib3f(index,x,y,z);
}
void __wrap_glVertexAttrib4f(GLuint index,GLfloat x,GLfloat y,GLfloat z,GLfloat w) {
    if(attribute_value_valid(index,4,&x))__real_glVertexAttrib4f(index,x,y,z,w);
}
#define ATTRIBUTE_VECTOR_GUARD(n) \
extern void __real_glVertexAttrib##n##fv(GLuint,const GLfloat *); \
void __wrap_glVertexAttrib##n##fv(GLuint index,const GLfloat *values) { \
    if(attribute_value_valid(index,n,values))__real_glVertexAttrib##n##fv(index,values); \
}
ATTRIBUTE_VECTOR_GUARD(1)
ATTRIBUTE_VECTOR_GUARD(2)
ATTRIBUTE_VECTOR_GUARD(3)
ATTRIBUTE_VECTOR_GUARD(4)
#undef ATTRIBUTE_VECTOR_GUARD
extern void __real_glEnableVertexAttribArray(GLuint);
extern void __real_glDisableVertexAttribArray(GLuint);
extern void __real_glVertexAttribDivisor(GLuint,GLuint);
void __wrap_glEnableVertexAttribArray(GLuint index) {
    if(attribute_index_valid(index))__real_glEnableVertexAttribArray(index);
}
void __wrap_glDisableVertexAttribArray(GLuint index) {
    if(attribute_index_valid(index))__real_glDisableVertexAttribArray(index);
}
void __wrap_glVertexAttribDivisor(GLuint index,GLuint divisor) {
    if(attribute_index_valid(index))__real_glVertexAttribDivisor(index,divisor);
}
static int attribute_query_valid(GLuint index,GLenum pname,const void *values) {
    if(!attribute_index_valid(index))return 0;
    if(!values) {vgl_error=GL_INVALID_VALUE;return 0;}
    switch(pname) {
        case GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING:case GL_VERTEX_ATTRIB_ARRAY_ENABLED:
        case GL_VERTEX_ATTRIB_ARRAY_SIZE:case GL_VERTEX_ATTRIB_ARRAY_STRIDE:
        case GL_VERTEX_ATTRIB_ARRAY_TYPE:case GL_VERTEX_ATTRIB_ARRAY_NORMALIZED:break;
        case GL_CURRENT_VERTEX_ATTRIB: {
            uint32_t value;memcpy(&value,(const unsigned char *)cur_vao+156u+4u*index,4);
            if(!value) {vgl_error=GL_INVALID_OPERATION;return 0;}
            break;
        }
        default:vgl_error=GL_INVALID_ENUM;return 0;
    }
    return 1;
}
extern void __real_glGetVertexAttribiv(GLuint,GLenum,GLint *);
extern void __real_glGetVertexAttribfv(GLuint,GLenum,GLfloat *);
extern void __real_glGetVertexAttribPointerv(GLuint,GLenum,void **);
void __wrap_glGetVertexAttribiv(GLuint index,GLenum pname,GLint *values) {
    if(attribute_query_valid(index,pname,values))__real_glGetVertexAttribiv(index,pname,values);
}
void __wrap_glGetVertexAttribfv(GLuint index,GLenum pname,GLfloat *values) {
    if(attribute_query_valid(index,pname,values))__real_glGetVertexAttribfv(index,pname,values);
}
void __wrap_glGetVertexAttribPointerv(GLuint index,GLenum pname,void **values) {
    if(!attribute_index_valid(index))return;
    if(!values) {vgl_error=GL_INVALID_VALUE;return;}
    if(pname!=GL_VERTEX_ATTRIB_ARRAY_POINTER) {vgl_error=GL_INVALID_ENUM;return;}
    __real_glGetVertexAttribPointerv(index,pname,values);
}
void *__wrap_glMapBuffer(GLenum target,GLenum access) {
    if(!valid_target(target))return NULL;
    if(access!=GL_READ_ONLY && access!=GL_WRITE_ONLY && access!=GL_READ_WRITE) {vgl_error=GL_INVALID_ENUM;return NULL;}
    Vbo *vbo=bound(target);
    if(!vbo || !vbo->ptr) {vgl_error=GL_INVALID_OPERATION;return NULL;}
    return __real_glMapBuffer(target,access);
}
GLboolean __wrap_glUnmapBuffer(GLenum target) {
    if(!valid_target(target))return GL_FALSE;
    if(!bound(target)) {vgl_error=GL_INVALID_OPERATION;return GL_FALSE;}
    return __real_glUnmapBuffer(target);
}
void __wrap_glGetBufferParameteriv(GLenum target,GLenum pname,GLint *value) {
    if(!valid_target(target))return;
    if(!value) {vgl_error=GL_INVALID_VALUE;return;}
    if(pname!=GL_BUFFER_SIZE) {vgl_error=GL_INVALID_ENUM;return;}
    if(!bound(target)) {vgl_error=GL_INVALID_OPERATION;return;}
    __real_glGetBufferParameteriv(target,pname,value);
}

int mcsm_buffer_index_range_valid(GLsizei count, GLenum type, const void *indices) {
    if (count < 0) { vgl_error = GL_INVALID_VALUE; return 0; }
    const unsigned width = type == GL_UNSIGNED_BYTE ? 1u :
        type == GL_UNSIGNED_SHORT ? 2u : type == GL_UNSIGNED_INT ? 4u : 0u;
    if (!width) { vgl_error = GL_INVALID_ENUM; return 0; }
    if (!count) return 1;
    Vbo *vbo = bound(GL_ELEMENT_ARRAY_BUFFER);
    if (!vbo) {
        if(cur_vao && *cur_vao) {vgl_error=GL_INVALID_OPERATION;return 0;}
        /* Client memory has no known length. Keep valid pointer reads native. */
        if (indices) return 1;
        vgl_error = GL_INVALID_OPERATION;
        return 0;
    }
    const uintptr_t offset = (uintptr_t)indices;
    const uint64_t bytes = (uint64_t)(unsigned)count * width;
    if (!vbo->ptr || offset > vbo->size || bytes > vbo->size - offset) {
        vgl_error = GL_INVALID_OPERATION;
        return 0;
    }
    return 1;
}

/* Retain the native allocation/retirement policy but separate allocation from
 * copying. The NO_DEBUG archive otherwise copies into NULL after exhaustion,
 * or reports apparent success for storage-only allocations that actually failed.
 * RenderDevice::AllocateGLBuffer already checks glGetError and handles failure.
 * The named entry targets the buffer captured above even if recovery calls into
 * other driver code. Fresh successful storage is not in use by the GPU yet. */
static void allocate_storage(Vbo *vbo, GLsizeiptr size, const void *data, GLenum usage) {
    if (!vbo || (int32_t)size<0) {
        atomic_fetch_add_explicit(&rejected_storage,1,memory_order_relaxed);
        vgl_error=vbo?GL_INVALID_VALUE:GL_INVALID_OPERATION;
        return;
    }
    unsigned allocation;
    switch (usage) {
        case GL_STREAM_DRAW: case GL_STREAM_READ: case GL_STREAM_COPY:
        case GL_DYNAMIC_DRAW: case GL_DYNAMIC_READ: case GL_DYNAMIC_COPY: allocation=1;break;
        case GL_STATIC_DRAW: case GL_STATIC_READ: case GL_STATIC_COPY: allocation=0;break;
        default: vgl_error=GL_INVALID_ENUM;return;
    }
    /* Native NamedBufferData retires the old pointer before allocation. Keep it
     * alive through allocation AND copying (data can alias the old storage).
     * The same mapped allocator/recovery and four-frame age rule are retained. */
    void *replacement=size?gpu_alloc_mapped_aligned(16,(size_t)size,(int)allocation):NULL;
    if (size && !replacement) {
        atomic_fetch_add_explicit(&allocation_failed,1,memory_order_relaxed);
        vgl_error=GL_OUT_OF_MEMORY;
        return;
    }
    /* Use the shipped synchronous copy policy already used for buffer updates:
     * >=8 KiB uses DMA only when both addresses are in its supported range;
     * all other copies keep sceClibMemcpy. Unlike the native SubData entry,
     * check DMA failure and finish the full copy on the CPU if it is rejected.
     * No extra allocation, early GPU retirement or graphics fence. */
    void *old=vbo->ptr;
    const int busy=old && vbo->last_frame!=UINT32_MAX && vgl_framecount-vbo->last_frame<=4u;
    if (busy && ((unsigned)frame_purge_idx>=4 || (unsigned)frame_elem_purge_idx>=16384)) {
        if (replacement) vgl_free(replacement);
        vgl_error=GL_OUT_OF_MEMORY;return;
    }
    if (data && size) {
        const int copied=(uint32_t)size>=8192u && (uintptr_t)data<0x81000000u &&
            (uintptr_t)replacement<0x81000000u &&
            sceDmacMemcpy(replacement,data,(SceSize)size)>=0;
        if (!copied) sceClibMemcpy(replacement,data,(SceSize)size);
    }
    if (busy) frame_purge_list[frame_purge_idx][frame_elem_purge_idx++]=old;
    else if (old) vgl_free(old);
    vbo->ptr=replacement;vbo->size=(uint32_t)size;vbo->allocation=allocation;
    vbo->last_frame=UINT32_MAX;vbo->mapped=0;
}
void __wrap_glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
    if (valid_target(target)) allocate_storage(bound(target),size,data,usage);
}
void __wrap_glNamedBufferData(GLuint name, GLsizeiptr size, const void *data, GLenum usage) {
    BufferObject *object=buffer_object(name,0);
    if(object)object->flags|=2u;
    allocate_storage(object?&object->native:NULL,size,data,usage);
}
static int span(Vbo *vbo, GLintptr offset, GLsizeiptr size, int map, const void *data) {
    GLenum error=GL_NO_ERROR;
    if (!vbo || !vbo->ptr) error=GL_INVALID_OPERATION;
    else if (offset<0 || (int32_t)size<0 || (uint32_t)offset>vbo->size ||
             (uint32_t)size>vbo->size-(uint32_t)offset ||
             (map ? size==0 : (size>0 && !data))) error=GL_INVALID_VALUE;
    if (!error) return 1;
    vgl_error=error;
    unsigned n=atomic_fetch_add_explicit(map?&rejected_map:&rejected_copy,1,memory_order_relaxed);
    if(n<8u) _log_print(LT_ERROR,"BUFFER_GUARD: rejected %s buffer=%p offset=%d bytes=%d storage=%p capacity=%u error=0x%X",
        map?"map":"copy",vbo,(int)offset,(int)size,vbo?vbo->ptr:0,vbo?vbo->size:0,error);
    return 0;
}
void __wrap_glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data) {
    if (valid_target(target) && span(bound(target),offset,size,0,data)) __real_glBufferSubData(target,offset,size,data);
}
void __wrap_glNamedBufferSubData(GLuint name, GLintptr offset, GLsizeiptr size, const void *data) {
    BufferObject *object=buffer_object(name,0);
    if (span(object?&object->native:NULL,offset,size,0,data)) __real_glNamedBufferSubData(name,offset,size,data);
}
void *__wrap_glMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr size, GLbitfield access) {
    return valid_target(target) && span(bound(target),offset,size,1,0)?__real_glMapBufferRange(target,offset,size,access):0;
}
void *__wrap_glMapNamedBufferRange(GLuint name, GLintptr offset, GLsizeiptr size, GLbitfield access) {
    BufferObject *object=buffer_object(name,0);
    return span(object?&object->native:NULL,offset,size,1,0)?__real_glMapNamedBufferRange(name,offset,size,access):0;
}
void mcsm_buffer_guard_snapshot(unsigned values[4]) {
    values[0]=atomic_load_explicit(&rejected_copy,memory_order_relaxed);
    values[1]=atomic_load_explicit(&rejected_map,memory_order_relaxed);
    values[2]=atomic_load_explicit(&rejected_storage,memory_order_relaxed);
    values[3]=atomic_load_explicit(&allocation_failed,memory_order_relaxed);
}

/* Pinned glCreateShader exhausts its 2048 slots, then indexes slot -1 and
 * writes before the array. glCreateProgram returns UINT_MAX on exhaustion,
 * which can be consumed as a nonzero valid program. Replace only those cold
 * failure arms; successful native object creation has zero extra work. */
__attribute__((used,noinline)) static GLuint gl_object_oom(void) {
    vgl_error=GL_OUT_OF_MEMORY;
    return 0;
}
__attribute__((used,naked)) static void shader_slot_oom(void) {
    __asm__ volatile("pop {r4, lr}\n" "b gl_object_oom\n");
}
__attribute__((used,naked)) static void program_slot_oom(void) {
    __asm__ volatile("ldmia.w sp!, {r4-r9, lr}\n" "b gl_object_oom\n");
}
void mcsm_gl_object_guard_patch(void) {
    static int installed;
    if (installed) return;
    uintptr_t shader=(uintptr_t)glCreateShader&~(uintptr_t)1;
    uintptr_t program=(uintptr_t)glCreateProgram&~(uintptr_t)1;
    const uint16_t *s=(const uint16_t *)shader,*p=(const uint16_t *)program;
    if ((shader&3) || (program&3) || s[0]!=0xb510 || s[0x18/2]!=0x4560 || s[0x1a/2]!=0xd01c ||
        s[0x56/2]!=0xf04f || s[0x58/2]!=0x31ff || s[0x5a/2]!=0x2000 || s[0x5c/2]!=0xe7e4 || s[0x5e/2]!=0xbf00 ||
        p[0]!=0xe92d || p[1]!=0x43f0 || p[0x18/2]!=0x4560 || p[0x1a/2]!=0xd057 ||
        p[0xcc/2]!=0xf04f || p[0xce/2]!=0x30ff || p[0xd0/2]!=0xe8bd || p[0xd2/2]!=0x83f0) {
        _log_print(LT_ERROR,"GL_OBJECT_GUARD: pinned slot layout mismatch; guards not installed");
        return;
    }
    /* Shader's failure arm plus its native alignment padding is ten bytes.
     * One NOP puts the absolute jump and literal on word boundaries. */
    uint32_t destination=(uint32_t)(uintptr_t)shader_slot_oom;
    const uint16_t shader_code[]={0xbf00,0xf8df,0xf000,(uint16_t)destination,(uint16_t)(destination>>16)};
    const uint32_t program_code[]={0xf000f8dfu,(uint32_t)(uintptr_t)program_slot_oom};
    kuKernelCpuUnrestrictedMemcpy((void *)(shader+0x56),shader_code,sizeof(shader_code));
    kuKernelFlushCaches((void *)(shader+0x56),sizeof(shader_code));
    kuKernelCpuUnrestrictedMemcpy((void *)(program+0xcc),program_code,sizeof(program_code));
    kuKernelFlushCaches((void *)(program+0xcc),sizeof(program_code));
    installed=1;
    _log_print(LT_INFO,"GL_OBJECT_GUARD: exhausted shader/program slots return 0 and OOM without metadata writes");
}
