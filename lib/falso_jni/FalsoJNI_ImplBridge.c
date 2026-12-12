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
    for (int i = 0; i < nameToFieldId_size() / sizeof(NameToFieldID); i++) {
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
    const size_t count = nameToMethodId_size() / sizeof(NameToMethodID);
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(name, nameToMethodId[i].name) == 0) {
            return (jmethodID) nameToMethodId[i].id;
        }
    }
    return NULL;
}

jobject methodObjectCall(jmethodID id, va_list args) {
    const size_t count = methodsObject_size() / sizeof(MethodsObject);
    for (size_t i = 0; i < count; ++i) {
        if (methodsObject[i].id == (int)id) {
            return methodsObject[i].Method(id, args);
        }
    }

    fjni_logv_warn("method ID %i not found!", (int)id);
    return NULL;
}

void methodVoidCall(jmethodID id, va_list args) {
    const size_t count = methodsVoid_size() / sizeof(MethodsVoid);
    for (size_t i = 0; i < count; ++i) {
        if (methodsVoid[i].id == (int)id) {
            return methodsVoid[i].Method(id, args);
        }
    }

    fjni_logv_warn("method ID %i not found!", (int)id);
}

jboolean methodBooleanCall(jmethodID id, va_list args) {
    const size_t count = methodsBoolean_size() / sizeof(MethodsBoolean);
    for (size_t i = 0; i < count; ++i) {
        if (methodsBoolean[i].id == (int)id) {
            return methodsBoolean[i].Method(id, args);
        }
    }

    fjni_logv_warn("method ID %i not found!", (int)id);
    return JNI_FALSE;
}

jbyte methodByteCall(jmethodID id, va_list args) {
    const size_t count = methodsByte_size() / sizeof(MethodsByte);
    for (size_t i = 0; i < count; ++i) {
        if (methodsByte[i].id == (int)id) {
            return methodsByte[i].Method(id, args);
        }
    }

    fjni_logv_warn("method ID %i not found!", (int)id);
    return 0;
}

jshort methodShortCall(jmethodID id, va_list args) {
    const size_t count = methodsShort_size() / sizeof(MethodsShort);
    for (size_t i = 0; i < count; ++i) {
        if (methodsShort[i].id == (int)id) {
            return methodsShort[i].Method(id, args);
        }
    }

    fjni_logv_warn("method ID %i not found!", (int)id);
    return 0;
}

jdouble methodDoubleCall(jmethodID id, va_list args) {
    const size_t count = methodsDouble_size() / sizeof(MethodsDouble);
    for (size_t i = 0; i < count; ++i) {
        if (methodsDouble[i].id == (int)id) {
            return methodsDouble[i].Method(id, args);
        }
    }

    fjni_logv_warn("method ID %i not found!", (int)id);
    return 0;
}

jchar methodCharCall(jmethodID id, va_list args) {
    const size_t count = methodsChar_size() / sizeof(MethodsChar);
    for (size_t i = 0; i < count; ++i) {
        if (methodsChar[i].id == (int)id) {
            return methodsChar[i].Method(id, args);
        }
    }

    fjni_logv_warn("method ID %i not found!", (int)id);
    return 0;
}

jlong methodLongCall(jmethodID id, va_list args) {
    const size_t count = methodsLong_size() / sizeof(MethodsLong);
    for (size_t i = 0; i < count; ++i) {
        if (methodsLong[i].id == (int)id) {
            return methodsLong[i].Method(id, args);
        }
    }

    fjni_logv_warn("method ID %i not found!", (int)id);
    return -1;
}

jint methodIntCall(jmethodID id, va_list args) {
    const size_t count = methodsInt_size() / sizeof(MethodsInt);
    for (size_t i = 0; i < count; ++i) {
        if (methodsInt[i].id == (int)id) {
            return methodsInt[i].Method(id, args);
        }
    }

    fjni_logv_warn("method ID %i not found!", (int)id);
    return -1;
}

jfloat methodFloatCall(jmethodID id, va_list args) {
    const size_t count = methodsFloat_size() / sizeof(MethodsFloat);
    for (size_t i = 0; i < count; ++i) {
        if (methodsFloat[i].id == (int)id) {
            return methodsFloat[i].Method(id, args);
        }
    }

    fjni_logv_warn("method ID %i not found!", (int)id);
    return 96.0f;
}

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
