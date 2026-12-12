#include "reimpl/asset_manager.h"
#include "reimpl/io.h"
#include "utils/logger.h"

#include <pthread.h>
#include <malloc.h>
#include <cstring>
#include <cstdio>
#include <dirent.h>
#include <sys/stat.h>
#include <libc_bridge/libc_bridge.h>
#include <cstdlib>
#include <fcntl.h>
#include <cerrno>
#include <new>
#include <climits>
#include <cstdint>

typedef struct aAsset {
    char * filename;
    FILE* f;
    size_t bytesRead;
    size_t fileSize;
    void *buffer;
} aAsset;

/* Directory names must stay valid until close, even after sorting or
 * growing the pointer array. Pack them into non-moving blocks. */
struct AssetNames {
    AssetNames *next;
    size_t used;
    size_t capacity;
};

typedef struct aAssetDirState {
    AssetNames *names;
    char **entries;
    size_t count;
    size_t capacity;
    size_t cursor;
} aAssetDirState;


static FILE *asset_fopen(const char *path) {
#ifdef USE_SCELIBC_IO
    return sceLibcBridge_fopen(path, "rb");
#else
    return fopen(path, "rb");
#endif
}

static FILE *asset_fopen_with_retry(const char *path) {
    FILE *f = asset_fopen(path);
    if (f) {
        return f;
    }

    int first_errno = errno;
    /* Missing optional assets are normal: the caller immediately probes the
     * fallback path. Trimming the VFD cache on every ENOENT destroyed up to forty
     * hot archive descriptors and repeated the same guaranteed-to-fail open.
     * Recovery is useful only when the descriptor table is actually exhausted. */
    if (first_errno != EMFILE && first_errno != ENFILE) {
#ifdef DEBUG_SOLOADER
        static unsigned int s_fail_log = 0;
        if (s_fail_log++ < 24u) {
            l_warn("AAssetManager_open failed: %s errno=%d", path, first_errno);
        }
#endif
        errno = first_errno;
        return nullptr;
    }

    asset_vfd_trim_cached_fds(8u);
    f = asset_fopen(path);
    if (!f && (errno == EMFILE || errno == ENFILE)) {
        asset_vfd_trim_cached_fds(0u);
        f = asset_fopen(path);
    }

#ifdef DEBUG_SOLOADER
    static unsigned int s_fail_log = 0;
    if (f) {
        if (s_fail_log++ < 24u) {
            l_info("AAssetManager_open retry succeeded after VFD trim: %s", path);
        }
    } else if (s_fail_log++ < 24u) {
        l_warn("AAssetManager_open failed: %s errno=%d", path, first_errno);
    }
#endif
    return f;
}

/* ★ LAZY STDIO. The engine opens every archive as AAssetManager_open +
 * AAsset_openFileDescriptor, and the descriptor path (asset_vfd) opens the file
 * itself. Opening a FILE here as well cost an fopen, a 32KB stdio buffer and
 * three seeks per archive open, all thrown away by openFileDescriptor's fclose.
 * AAssetManager_open now only stats the file; the stream is created on the
 * first stream read, positioned at the logical offset. */
static void asset_close_stream(aAsset *a) {
    if (!a->f) return;
#ifdef USE_SCELIBC_IO
    sceLibcBridge_fclose(a->f);
#else
    fclose(a->f);
#endif
    a->f = nullptr;
}

static bool asset_ensure_open(aAsset *a) {
    if (a->f) return true;
    FILE *f = asset_fopen_with_retry(a->filename);
    if (!f) return false;
#ifdef USE_SCELIBC_IO
    if (a->bytesRead && sceLibcBridge_fseek(f, (long)a->bytesRead, SEEK_SET) != 0) {
        sceLibcBridge_fclose(f);
        return false;
    }
#else
    setvbuf(f, NULL, _IOFBF, 32 * 1024);
    if (a->bytesRead && fseek(f, (long)a->bytesRead, SEEK_SET) != 0) {
        fclose(f);
        return false;
    }
#endif
    a->f = f;
    return true;
}

/* Regular file (or anything not a directory, which fopen would refuse) whose
 * size fits the long offsets stdio uses here. */
static bool asset_stat_size(const char *path, size_t *size_out) {
    struct stat st;
    if (stat(path, &st) != 0 || S_ISDIR(st.st_mode) || st.st_size < 0 ||
        (unsigned long long)st.st_size > (unsigned long long)LONG_MAX) {
        return false;
    }
    *size_out = (size_t)st.st_size;
    return true;
}

static int asset_dir_entry_cmp(const void *a, const void *b) {
    const char *lhs = *(const char * const *)a;
    const char *rhs = *(const char * const *)b;
    return strcmp(lhs, rhs);
}

static bool asset_dir_push_entry(aAssetDirState *dir, const char *prefix,
                                 size_t prefix_len, const char *leaf) {
    if (dir->count == dir->capacity) {
        if (dir->capacity > SIZE_MAX / sizeof(char *) / 2) return false;
        size_t next = dir->capacity ? dir->capacity * 2 : 16;
        auto **entries = (char **)realloc(dir->entries, next * sizeof(char *));
        if (!entries) return false;
        dir->entries = entries;
        dir->capacity = next;
    }
    const size_t leaf_len = strlen(leaf);
    if (leaf_len == SIZE_MAX || prefix_len > SIZE_MAX - leaf_len - 1) return false;
    const size_t bytes = prefix_len + leaf_len + 1;
    AssetNames *b = dir->names;
    if (!b || bytes > b->capacity - b->used) {
        const size_t cap = bytes > 4096 ? bytes : 4096;
        if (cap > SIZE_MAX - sizeof(AssetNames)) return false;
        void *storage = malloc(sizeof(AssetNames) + cap);
        if (!storage) return false;
        b = new (storage) AssetNames{dir->names, 0, cap};
        dir->names = b;
    }
    char *name = reinterpret_cast<char *>(b + 1) + b->used;
    memcpy(name, prefix, prefix_len);
    memcpy(name + prefix_len, leaf, leaf_len + 1);
    b->used += bytes;
    dir->entries[dir->count++] = name;
    return true;
}

AAssetManager * AAssetManager_create() {
    // Opaque identity only. No heap allocation or copying a live mutex.
    static int manager;
    return reinterpret_cast<AAssetManager *>(&manager);
}

AAssetManager * AAssetManager_fromJava(void *env, void *assetManager) {
    (void)env; (void)assetManager;
    return AAssetManager_create();
}

AAsset* AAssetManager_open(AAssetManager* mgr, const char* filename, int mode) {
    if (!filename || !*filename) return nullptr;
    constexpr char prefix[] = DATA_PATH "assets/";
    const size_t n = strlen(filename);
    if (n > SIZE_MAX - sizeof(prefix) - sizeof(aAsset)) return nullptr;
    void *storage = malloc(sizeof(aAsset) + sizeof(prefix) + n);
    if (!storage) return nullptr;
    auto *a = new (storage) aAsset{};
    a->filename = reinterpret_cast<char *>(a + 1);
    memcpy(a->filename, prefix, sizeof(prefix) - 1);
    memcpy(a->filename + sizeof(prefix) - 1, filename, n + 1);
    size_t length = 0;
    bool found = asset_stat_size(a->filename, &length);
    if (!found) {
        // Reuse the path allocation for the root-level fallback.
        memcpy(a->filename + sizeof(DATA_PATH) - 1, filename, n + 1);
        found = asset_stat_size(a->filename, &length);
    }
    if (!found) { free(a); return nullptr; }
    a->fileSize = length;   /* the stream itself opens lazily, see asset_ensure_open */
    return (AAsset *)a;
}

void AAsset_close(AAsset* asset) {
    l_debug("AAsset_close<%p>(%p)", __builtin_return_address(0), asset);
    if (asset) {
        aAsset * a = (aAsset *) asset;
        asset_close_stream(a);
        free(a->buffer);
        free(a);
    }
}

int AAsset_read(AAsset* asset, void* buf, size_t count) {
    l_debug("AAsset_read<%p>(%p, %p, %zu)", __builtin_return_address(0), asset, buf, count);
    if (!asset) return -1;
    aAsset * a = (aAsset *) asset;
    if (!count || a->bytesRead >= a->fileSize) return 0;
    if (!buf) return -1;
    if (count > a->fileSize - a->bytesRead) count = a->fileSize - a->bytesRead;
    if (count > INT_MAX) count = INT_MAX;
    if (a->buffer) {
        memmove(buf, static_cast<const unsigned char *>(a->buffer) + a->bytesRead, count);
        a->bytesRead += count;
        return (int)count;
    }
    if (!asset_ensure_open(a)) return -1;
#ifdef USE_SCELIBC_IO
    size_t ret = sceLibcBridge_fread(buf, 1, count, a->f);
#else
    size_t ret = fread(buf, 1, count, a->f);
#endif
    if (ret > 0) { a->bytesRead += ret; return (int) ret; }
    else {
#ifdef USE_SCELIBC_IO
        if (sceLibcBridge_feof(a->f)) return 0; else return -1;
#else
        if (feof(a->f)) return 0; else return -1;
#endif
    }
}

off_t AAsset_seek(AAsset* asset, off_t offset, int whence) {
    l_debug("AAsset_seek(%p, %lld, %i)", asset, (long long)offset, whence);
    if (!asset) return (off_t)-1;
    aAsset * a = (aAsset *) asset;
    /* The logical offset is tracked here, so the target needs no ftell, and a
     * no-op seek (or any seek before the first read) touches no file at all. */
    long long base;
    switch (whence) {
        case SEEK_SET: base = 0; break;
        case SEEK_CUR: base = (long long)a->bytesRead; break;
        case SEEK_END: base = (long long)a->fileSize; break;
        default: return -1;
    }
    if (offset < -base || offset > (long long)LONG_MAX - base) return -1;
    const long long target = base + (long long)offset;
    if (a->f && (size_t)target != a->bytesRead) {
#ifdef USE_SCELIBC_IO
        if (sceLibcBridge_fseek(a->f, (long)target, SEEK_SET) != 0) return -1;
#else
        if (fseek(a->f, (long)target, SEEK_SET) != 0) return -1;
#endif
    }
    a->bytesRead = (size_t)target;
    return (off_t)target;
}

off_t AAsset_getRemainingLength(AAsset* asset) {
    if (!asset) return (off_t)-1;
    aAsset * a = (aAsset *) asset;
    return a->bytesRead >= a->fileSize ? 0 : (off_t)(a->fileSize - a->bytesRead);
}

off_t AAsset_getLength(AAsset* asset) {
    if (!asset) return (off_t)-1;
    aAsset * a = (aAsset *) asset;
    return (off_t)a->fileSize;
}

AAssetDir* AAssetManager_openDir(AAssetManager* mgr, const char* dirName) {
    /* Trim the two ends once and reuse one path allocation for both
     * probes. No throwing std::string work in this -fno-exceptions build. */
    const char *start = dirName ? dirName : "";
    while (*start == '/') ++start;
    size_t len = strlen(start);
    while (len && start[len - 1] == '/') --len;
    constexpr char root[] = DATA_PATH "assets/";
    if (len > SIZE_MAX - sizeof(root) - 1) return nullptr;
    auto *dir = new (std::nothrow) aAssetDirState{};
    if (!dir) return nullptr;
    char *path = static_cast<char *>(malloc(sizeof(root) + len + 1));
    if (!path) { delete dir; return nullptr; }
    memcpy(path, root, sizeof(root) - 1);
    char *prefix = path + sizeof(root) - 1;
    memcpy(prefix, start, len);
    if (len) prefix[len++] = '/';
    prefix[len] = 0;
    DIR *osDir = opendir(path);
    const bool usingFallbackDir = !osDir;
    if (!osDir) {
        char *alt = path + sizeof(DATA_PATH) - 1;
        memmove(alt, prefix, len + 1);
        prefix = alt;
        osDir = opendir(path);
    }
    if (!osDir) {
        l_warn("AAssetManager_openDir: cannot open %s", path);
        free(path);
        return (AAssetDir *)dir;
    }
    (void)usingFallbackDir;

    struct dirent *entry = NULL;
    while ((entry = readdir(osDir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        if (!asset_dir_push_entry(dir, prefix, len, entry->d_name)) {
            free(path);
            closedir(osDir);
            AAssetDir_close((AAssetDir *)dir);
            return nullptr;
        }
    }
    free(path);
    closedir(osDir);
    if (dir->count > 1) qsort(dir->entries, dir->count, sizeof(char *), asset_dir_entry_cmp);
    l_debug("AAssetManager_openDir<%p>(%p, %s): %zu entries (%s)",
            __builtin_return_address(0), mgr, dirName ? dirName : "(null)", dir->count, usingFallbackDir ? "fallback" : "assets");
    return (AAssetDir *)dir;
}

const char* AAssetDir_getNextFileName(AAssetDir* assetDir) {
    if (!assetDir) return NULL;
    aAssetDirState *dir = (aAssetDirState *)assetDir;
    if (dir->cursor >= dir->count) return NULL;
    const char *name = dir->entries[dir->cursor];
    dir->cursor += 1;
    return name;
}

extern "C" void AAssetDir_rewind(AAssetDir *assetDir) {
    if (assetDir) reinterpret_cast<aAssetDirState *>(assetDir)->cursor = 0;
}

void AAssetDir_close(AAssetDir* assetDir) {
    if (assetDir) {
        aAssetDirState *dir = (aAssetDirState *)assetDir;
        while (dir->names) {
            AssetNames *block = dir->names;
            dir->names = block->next;
            free(block);
        }
        free(dir->entries);
        delete dir;
    }
}

int AAsset_openFileDescriptor(AAsset* asset, off_t* outStart, off_t* outLength) {
    if (!asset) { l_warn("AAsset_openFileDescriptor(%p, %p, %p): asset is null", asset, outStart, outLength); return -1; }
    aAsset * a = (aAsset *) asset;
    if (outStart) *outStart = 0;
    if (outLength) *outLength = a->fileSize;
    asset_close_stream(a);
    int ret = asset_vfd_open(a->filename, (off_t)a->fileSize);
    l_debug("AAsset_openFileDescriptor(%p/\"%s\", %p, %p): ret %i", asset, a->filename, outStart, outLength, ret);
    return ret;
}

const void * AAsset_getBuffer(AAsset* asset) {
#ifdef DEBUG_SOLOADER
    static unsigned log_count = 0;
#endif
    if (!asset) { l_warn("AAsset_getBuffer: asset is null"); return NULL; }

    aAsset * a = (aAsset *) asset;

    if (a->buffer) return a->buffer;

    if (a->fileSize == 0) {
#ifdef DEBUG_SOLOADER
        if (log_count < 4U) { l_warn("AAsset_getBuffer: asset %s has 0 size", a->filename ? a->filename : "(null)"); log_count++; }
#endif
        return NULL;
    }

    void *buf = malloc(a->fileSize);
    if (!buf) { l_error("AAsset_getBuffer: malloc(%zu) failed for %s", a->fileSize, a->filename ? a->filename : "(null)"); return NULL; }

    /* A full read never moves the logical cursor. On failure the next
     * stream read reopens there. On success it reads from memory. */
    const size_t saved = a->bytesRead;
    a->bytesRead = 0;
    bool ready = true;
    if (!a->f) ready = asset_ensure_open(a);
    else {
#ifdef USE_SCELIBC_IO
        ready = sceLibcBridge_fseek(a->f, 0, SEEK_SET) == 0;
#else
        ready = fseek(a->f, 0, SEEK_SET) == 0;
#endif
    }
    a->bytesRead = saved;
    size_t nread = 0;
    if (ready) {
#ifdef USE_SCELIBC_IO
        nread = sceLibcBridge_fread(buf, 1, a->fileSize, a->f);
#else
        nread = fread(buf, 1, a->fileSize, a->f);
#endif
    }
    asset_close_stream(a);

    if (nread != a->fileSize) { l_error("AAsset_getBuffer: read %zu/%zu bytes for %s", nread, a->fileSize, a->filename ? a->filename : "(null)"); free(buf); return NULL; }

    a->buffer = buf;

#ifdef DEBUG_SOLOADER
    if (log_count < 8U) { l_info("AAsset_getBuffer: %s -> %p (%zu bytes)", a->filename ? a->filename : "(null)", buf, a->fileSize); log_count++; }
#endif
    return buf;
}
