/* JNI jvalue[] calls must use the promoted, aligned AAPCS32 argument layout.
 * The buffer belongs to the calling wrapper and stays alive through dispatch.
 * Method IDs remain the existing bridge IDs; conflicting overloads fail safely.
 */
#ifndef FALSOJNI_ARGS_H
#define FALSOJNI_ARGS_H

#define FJNI_ARG_LIMIT 32u
#define FJNI_SIGNATURE_SLOTS 128u
typedef struct {
    uintptr_t id;
    uint8_t count, conflict;
    char types[FJNI_ARG_LIMIT];
} FjniSignature;
static FjniSignature fjni_signatures[FJNI_SIGNATURE_SLOTS];
static atomic_flag fjni_signature_lock = ATOMIC_FLAG_INIT;

static void fjni_lock_signatures(void) {
    while (atomic_flag_test_and_set_explicit(&fjni_signature_lock, memory_order_acquire)) {}
}
static void fjni_unlock_signatures(void) {
    atomic_flag_clear_explicit(&fjni_signature_lock, memory_order_release);
}

/* Consume a bounded JNI field descriptor, including nested arrays. */
static int fjni_descriptor(const char **cursor, const char *end, char *type) {
    const char *p = *cursor;
    int array = 0;
    while (p < end && *p == '[') { array = 1; ++p; }
    if (p >= end) return 0;
    char t = *p++;
    if (t == 'L') {
        const char *start = p;
        while (p < end && *p != ';') ++p;
        if (p == end || p == start) return 0;
        ++p;
    } else if (!strchr("ZBCSIJFD", t)) return 0;
    *type = array ? 'L' : t;
    *cursor = p;
    return 1;
}

static void fjni_record_signature(jmethodID method, const char *sig) {
    if (!method || !sig) return;
    size_t length = strnlen(sig, 512);
    if (length == 512 || length < 3 || sig[0] != '(') return;
    FjniSignature parsed = { .id = (uintptr_t)method };
    const char *p = sig + 1, *end = sig + length;
    while (p < end && *p != ')') {
        if (parsed.count == FJNI_ARG_LIMIT ||
            !fjni_descriptor(&p, end, &parsed.types[parsed.count])) return;
        ++parsed.count;
    }
    if (p == end || *p++ != ')' || p == end) return;
    char result;
    if (*p == 'V') ++p;
    else if (!fjni_descriptor(&p, end, &result)) return;
    if (p != end) return;
    fjni_lock_signatures();
    unsigned slot = (parsed.id * 2654435761u) & (FJNI_SIGNATURE_SLOTS - 1u);
    for (unsigned n = 0; n < FJNI_SIGNATURE_SLOTS; ++n) {
        FjniSignature *entry = &fjni_signatures[(slot + n) & (FJNI_SIGNATURE_SLOTS - 1u)];
        if (!entry->id) { *entry = parsed; break; }
        if (entry->id == parsed.id) {
            if (entry->count != parsed.count ||
                memcmp(entry->types, parsed.types, parsed.count)) entry->conflict = 1;
            break;
        }
    }
    fjni_unlock_signatures();
}

static int fjni_args_prepare(jmethodID method, const jvalue *args,
                             uint64_t storage[FJNI_ARG_LIMIT], va_list *list) {
    _Static_assert(sizeof(va_list) == sizeof(void *), "requires AAPCS32 va_list");
    _Static_assert(sizeof(void *) == 4, "requires 32-bit JNI bridge");
    FjniSignature signature = {0};
    uintptr_t id = (uintptr_t)method;
    if (!id) return 0;
    fjni_lock_signatures();
    unsigned slot = (id * 2654435761u) & (FJNI_SIGNATURE_SLOTS - 1u);
    for (unsigned n = 0; n < FJNI_SIGNATURE_SLOTS; ++n) {
        const FjniSignature *entry = &fjni_signatures[(slot + n) & (FJNI_SIGNATURE_SLOTS - 1u)];
        if (!entry->id) break;
        if (entry->id == id) { signature = *entry; break; }
    }
    fjni_unlock_signatures();
    if (!signature.id || signature.conflict || (signature.count && !args)) return 0;
    uint8_t *bytes = (uint8_t *)storage;
    size_t offset = 0;
    for (unsigned n = 0; n < signature.count; ++n) {
        char t = signature.types[n];
        if (t == 'J' || t == 'D' || t == 'F') {
            offset = (offset + 7u) & ~7u;
            if (t == 'J') memcpy(bytes + offset, &args[n].j, 8);
            else {
                double value = t == 'F' ? (double)args[n].f : args[n].d;
                memcpy(bytes + offset, &value, 8);
            }
            offset += 8;
        } else {
            int32_t value;
            switch (t) {
                case 'Z': value = args[n].z; break;
                case 'B': value = args[n].b; break;
                case 'C': value = args[n].c; break;
                case 'S': value = args[n].s; break;
                case 'L': value = (intptr_t)args[n].l; break;
                default: value = args[n].i; break;
            }
            memcpy(bytes + offset, &value, 4);
            offset += 4;
        }
    }
    void *cursor = storage;
    memcpy(list, &cursor, sizeof(cursor));
    return 1;
}

#define FJNI_CALL_A(dispatch) do { \
    uint64_t storage[FJNI_ARG_LIMIT]; va_list native; \
    if (!fjni_args_prepare(methodID, args, storage, &native)) return 0; \
    return dispatch(methodID, native); \
} while (0)
#define FJNI_CALL_VOID_A() do { \
    uint64_t storage[FJNI_ARG_LIMIT]; va_list native; \
    if (fjni_args_prepare(methodID, args, storage, &native)) methodVoidCall(methodID, native); \
} while (0)
#endif
