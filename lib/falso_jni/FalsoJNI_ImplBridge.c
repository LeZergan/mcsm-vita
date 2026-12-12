/*
 * FalsoJNI_ImplBridge.c
 *
 * Fake Java Native Interface, providing JavaVM and JNIEnv objects.
 *
 * Copyright (C) 2021 Andy Nguyen
 * Copyright (C) 2021 Rinnegatamante
 * Copyright (C) 2022 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "FalsoJNI_Impl.h"
#include "FalsoJNI_Logger.h"

#include "FalsoJNI_ImplBridge.h"

#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <pthread.h>

#include "converter.h"

jfieldID getFieldIdByName(const char* name) {
    if (!name) return NULL;
    const size_t count = nameToFieldId_size() / sizeof(NameToFieldID);
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(name, nameToFieldId[i].name) == 0) {
            return (jfieldID) nameToFieldId[i].id;
        }
    }

    fjni_logv_warn("Unknown field name \"%s\"", name);
    return NULL;
}

const char* fieldTypeToStr(FIELD_TYPE t) {
    switch (t) {
        case FIELD_TYPE_INT:
            return "FIELD_TYPE_INT";
        case FIELD_TYPE_OBJECT:
            return "FIELD_TYPE_OBJECT";
        case FIELD_TYPE_BOOLEAN:
            return "FIELD_TYPE_BOOLEAN";
        case FIELD_TYPE_BYTE:
            return "FIELD_TYPE_BYTE";
        case FIELD_TYPE_CHAR:
            return "FIELD_TYPE_CHAR";
        case FIELD_TYPE_SHORT:
            return "FIELD_TYPE_SHORT";
        case FIELD_TYPE_LONG:
            return "FIELD_TYPE_LONG";
        case FIELD_TYPE_FLOAT:
            return "FIELD_TYPE_FLOAT";
        case FIELD_TYPE_DOUBLE:
            return "FIELD_TYPE_DOUBLE";
        default:
            return "FIELD_TYPE_UNKNOWN";
    }
}

jsize getFieldTypeSize(FIELD_TYPE fieldType) {
    switch (fieldType) {
        case FIELD_TYPE_OBJECT:
            return sizeof(jobject);
        case FIELD_TYPE_BOOLEAN:
            return sizeof(jboolean);
        case FIELD_TYPE_BYTE:
            return sizeof(jbyte);
        case FIELD_TYPE_CHAR:
            return sizeof(jchar);
        case FIELD_TYPE_SHORT:
            return sizeof(jshort);
        case FIELD_TYPE_INT:
            return sizeof(jint);
        case FIELD_TYPE_LONG:
            return sizeof(jlong);
        case FIELD_TYPE_FLOAT:
            return sizeof(jfloat);
        case FIELD_TYPE_DOUBLE:
            return sizeof(jdouble);
        default:
            return sizeof(void *);
    }
}

jobject getObjectFieldValueById(jfieldID id) {
    getFieldValueById(jobject, FIELD_TYPE_OBJECT, FieldsObject, fieldsObject, fieldsObject_size, id, (jobject)0x42424242);
}

jint getIntFieldValueById(jfieldID id) {
    getFieldValueById(jint, FIELD_TYPE_INT, FieldsInt, fieldsInt, fieldsInt_size, id, 1);
}

jboolean getBooleanFieldValueById(jfieldID id) {
    getFieldValueById(jboolean, FIELD_TYPE_BOOLEAN, FieldsBoolean, fieldsBoolean, fieldsBoolean_size, id, JNI_FALSE);
}

jbyte getByteFieldValueById(jfieldID id) {
    getFieldValueById(jbyte, FIELD_TYPE_BYTE, FieldsByte, fieldsByte, fieldsByte_size, id, 'a');
}

jchar getCharFieldValueById(jfieldID id) {
    getFieldValueById(jchar, FIELD_TYPE_CHAR, FieldsChar, fieldsChar, fieldsChar_size, id, 'b');
}

jshort getShortFieldValueById(jfieldID id) {
    getFieldValueById(jshort, FIELD_TYPE_SHORT, FieldsShort, fieldsShort, fieldsShort_size, id, 1);
}

jlong getLongFieldValueById(jfieldID id) {
    getFieldValueById(jlong, FIELD_TYPE_LONG, FieldsLong, fieldsLong, fieldsLong_size, id, 1);
}

jfloat getFloatFieldValueById(jfieldID id) {
    getFieldValueById(jfloat, FIELD_TYPE_FLOAT, FieldsFloat, fieldsFloat, fieldsFloat_size, id, 1.0f);
}

jdouble getDoubleFieldValueById(jfieldID id) {
    getFieldValueById(jdouble, FIELD_TYPE_DOUBLE, FieldsDouble, fieldsDouble, fieldsDouble_size, id, 1);
}

void setObjectFieldValueById(jfieldID id, jobject value) {
    setFieldValueById(jobject, FIELD_TYPE_OBJECT, FieldsObject, fieldsObject, fieldsObject_size, id, value);
}

void setIntFieldValueById(jfieldID id, jint value) {
    setFieldValueById(jint, FIELD_TYPE_INT, FieldsInt, fieldsInt, fieldsInt_size, id, value);
}

void setBooleanFieldValueById(jfieldID id, jboolean value) {
    setFieldValueById(jboolean, FIELD_TYPE_BOOLEAN, FieldsBoolean, fieldsBoolean, fieldsBoolean_size, id, value);
}

void setByteFieldValueById(jfieldID id, jbyte value) {
    setFieldValueById(jbyte, FIELD_TYPE_BYTE, FieldsByte, fieldsByte, fieldsByte_size, id, value);
}

void setCharFieldValueById(jfieldID id, jchar value) {
    setFieldValueById(jchar, FIELD_TYPE_CHAR, FieldsChar, fieldsChar, fieldsChar_size, id, value);
}

void setShortFieldValueById(jfieldID id, jshort value) {
    setFieldValueById(jshort, FIELD_TYPE_SHORT, FieldsShort, fieldsShort, fieldsShort_size, id, value);
}

void setLongFieldValueById(jfieldID id, jlong value) {
    setFieldValueById(jlong, FIELD_TYPE_LONG, FieldsLong, fieldsLong, fieldsLong_size, id, value);
}

void setFloatFieldValueById(jfieldID id, jfloat value) {
    setFieldValueById(jfloat, FIELD_TYPE_FLOAT, FieldsFloat, fieldsFloat, fieldsFloat_size, id, value);
}

void setDoubleFieldValueById(jfieldID id, jdouble value) {
    setFieldValueById(jdouble, FIELD_TYPE_DOUBLE, FieldsDouble, fieldsDouble, fieldsDouble_size, id, value);
}

jmethodID getMethodIdByName(const char* name) {
    if (!name) return NULL;
    static const NameToMethodID *cache[256];
    uint32_t hash = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p)
        hash = (hash ^ *p) * 16777619u;
    const unsigned slot = hash & 255u;
    const NameToMethodID *hit = __atomic_load_n(&cache[slot], __ATOMIC_RELAXED);
    if (hit && !strcmp(name, hit->name)) return (jmethodID)(intptr_t)hit->id;
    const size_t count = nameToMethodId_size() / sizeof(NameToMethodID);
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(name, nameToMethodId[i].name) == 0) {
            __atomic_store_n(&cache[slot], &nameToMethodId[i], __ATOMIC_RELAXED);
            return (jmethodID)(intptr_t)nameToMethodId[i].id;
        }
    }
    return NULL;
}

/* Each return type has its own immutable table. Cache pointers to its
 * entries, never results or arguments. A collision takes the original
 * first-match path. All targets exist before any JNI calls, so these
 * atomic hints need no publication barrier or per-call lock. */
#define LOOKUP_METHOD(Type, method_id) ({ \
    static const Methods##Type *slots[128]; \
    const int key = (int)(intptr_t)(method_id); \
    const unsigned slot = (unsigned)key & 127u; \
    const Methods##Type *hit = __atomic_load_n(&slots[slot], __ATOMIC_RELAXED); \
    if (!hit || hit->id != key) { \
        hit = NULL; \
        const size_t n = methods##Type##_size() / sizeof(Methods##Type); \
        for (size_t k = 0; k < n; ++k) { \
            if (methods##Type[k].id == key) { \
                hit = &methods##Type[k]; \
                __atomic_store_n(&slots[slot], hit, __ATOMIC_RELAXED); \
                break; \
            } \
        } \
    } \
    hit; \
})

jobject methodObjectCall(jmethodID id, va_list args) {
    const MethodsObject *entry = LOOKUP_METHOD(Object, id);
    if (entry) return entry->Method(id, args);
    fjni_logv_warn("method ID %i not found!", (int)id);
    return NULL;
}

void methodVoidCall(jmethodID id, va_list args) {
    const MethodsVoid *entry = LOOKUP_METHOD(Void, id);
    if (entry) { entry->Method(id, args); return; }
    fjni_logv_warn("method ID %i not found!", (int)id);
}

jboolean methodBooleanCall(jmethodID id, va_list args) {
    const MethodsBoolean *entry = LOOKUP_METHOD(Boolean, id);
    if (entry) return entry->Method(id, args);
    fjni_logv_warn("method ID %i not found!", (int)id);
    return JNI_FALSE;
}

jbyte methodByteCall(jmethodID id, va_list args) {
    const MethodsByte *entry = LOOKUP_METHOD(Byte, id);
    if (entry) return entry->Method(id, args);
    fjni_logv_warn("method ID %i not found!", (int)id);
    return 0;
}

jshort methodShortCall(jmethodID id, va_list args) {
    const MethodsShort *entry = LOOKUP_METHOD(Short, id);
    if (entry) return entry->Method(id, args);
    fjni_logv_warn("method ID %i not found!", (int)id);
    return 0;
}

jdouble methodDoubleCall(jmethodID id, va_list args) {
    const MethodsDouble *entry = LOOKUP_METHOD(Double, id);
    if (entry) return entry->Method(id, args);
    fjni_logv_warn("method ID %i not found!", (int)id);
    return 0;
}

jchar methodCharCall(jmethodID id, va_list args) {
    const MethodsChar *entry = LOOKUP_METHOD(Char, id);
    if (entry) return entry->Method(id, args);
    fjni_logv_warn("method ID %i not found!", (int)id);
    return 0;
}

jlong methodLongCall(jmethodID id, va_list args) {
    const MethodsLong *entry = LOOKUP_METHOD(Long, id);
    if (entry) return entry->Method(id, args);
    fjni_logv_warn("method ID %i not found!", (int)id);
    return -1;
}

jint methodIntCall(jmethodID id, va_list args) {
    const MethodsInt *entry = LOOKUP_METHOD(Int, id);
    if (entry) return entry->Method(id, args);
    fjni_logv_warn("method ID %i not found!", (int)id);
    return -1;
}

jfloat methodFloatCall(jmethodID id, va_list args) {
    const MethodsFloat *entry = LOOKUP_METHOD(Float, id);
    if (entry) return entry->Method(id, args);
    fjni_logv_warn("method ID %i not found!", (int)id);
    return 96.0f;
}

#undef LOOKUP_METHOD

JavaDynArray * jda_alloc(jsize len, FIELD_TYPE type) {
    if (len < 0) {
        return NULL;
    }

    const size_t stride = (size_t)getFieldTypeSize(type);
    if (!stride || (size_t)len > SIZE_MAX / stride) return NULL;
    /* Java primitive arrays start zeroed. Keep empty arrays valid even on
     * allocators that return NULL for a zero-size request. */
    void *array = calloc(len ? (size_t)len : 1u, stride);
    if (!array) {
        return NULL;
    }

    JavaDynArray * ret = malloc(sizeof(JavaDynArray));
    if (!ret) {
        free(array);
        return NULL;
    }

    ret->magic = JDA_MAGIC;
    ret->array = array;
    ret->len = len;
    ret->type = type;

    return ret;
}

jsize jda_sizeof(JavaDynArray * jda) {
    if (!jda || jda->magic != JDA_MAGIC)
        return -1;

    return jda->len;
}

jboolean jda_realloc(JavaDynArray * jda, jsize len) {
    if (!jda || jda->magic != JDA_MAGIC || len < 0)
        return JNI_FALSE;

    const size_t stride = (size_t)getFieldTypeSize(jda->type);
    if (!stride || (size_t)len > SIZE_MAX / stride) return JNI_FALSE;
    if (jda->len == len) return JNI_TRUE;
    void *res = realloc(jda->array, (len ? (size_t)len : 1u) * stride);
    if (res == NULL) {
        return JNI_FALSE;
    }

    if (len > jda->len)
        memset((uint8_t *)res + (size_t)jda->len * stride, 0, (size_t)(len - jda->len) * stride);
    jda->array = res;
    jda->len = len;

    return JNI_TRUE;
}

jboolean jda_free(JavaDynArray * jda) {
    if (!jda || jda->magic != JDA_MAGIC) return JNI_FALSE;

    free(jda->array);
    jda->magic = 0;
    free(jda);

    return JNI_TRUE;
}

jboolean jstr_utf16_to_utf8(JavaString * jstr) {
    if (!jstr || !jstr->utf16) return JNI_FALSE;
    /* Strings are immutable. Publish a complete conversion once, even if
     * multiple threads request the first UTF-8 view concurrently. */
    if (__atomic_load_n(&jstr->utf8, __ATOMIC_ACQUIRE)) return JNI_TRUE;
    const utf16_t *src = jstr->utf16->array;
    size_t units = (size_t)jstr->utf16->len;
    if (units > SIZE_MAX / 3u) return JNI_FALSE;
    size_t bytes = utf16_to_utf8(src, units, NULL, 0);
    if (bytes >= INT32_MAX) return JNI_FALSE;
    JavaDynArray *encoded = jda_alloc((jsize)bytes + 1, FIELD_TYPE_BYTE);
    if (!encoded) return JNI_FALSE;
    if (utf16_to_utf8(src, units, encoded->array, bytes) != bytes) {
        jda_free(encoded);
        return JNI_FALSE;
    }
    ((char *)encoded->array)[bytes] = 0;
    JavaDynArray *expected = NULL;
    if (!__atomic_compare_exchange_n(&jstr->utf8, &expected, encoded, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        jda_free(encoded);
    return JNI_TRUE;
}

jboolean jstr_utf8_to_utf16(JavaString *jstr) {
    if (!jstr || !jstr->utf8 || !jstr->utf16 || jstr->utf8->len < 1) return JNI_FALSE;
    /* UTF-8 byte length is an upper bound on decoded UTF-16 units. */
    jsize bytes = jstr->utf8->len - 1;
    if (jstr->utf16->len < bytes && !jda_realloc(jstr->utf16, bytes)) return JNI_FALSE;
    size_t units = utf8_to_utf16(jstr->utf8->array, (size_t)bytes,
                                 jstr->utf16->array, (size_t)bytes);
    jstr->utf16->len = (jsize)units;
    return JNI_TRUE;
}

va_list _AtoV(int dummy, ...) {
    va_list args1;
    va_start(args1, dummy);
    va_list args2;
    va_copy(args2, args1);
    va_end(args1);
    return args2;
}
