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
#include <string>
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
    bool opened = false;
    void *buffer;
    size_t bufferSize;
} aAsset;

typedef struct aAssetDirState {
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
 * first read/seek/getBuffer, positioned at the asset's logical offset. */
static bool asset_ensure_open(aAsset *a) {
    if (a->opened) return true;
    if (!a->filename) return false;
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
    a->opened = true;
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

static std::string normalize_asset_dir_name(const char *dirName) {
    if (!dirName) return "";
    std::string normalized(dirName);
    while (!normalized.empty() && normalized.front() == '/') normalized.erase(normalized.begin());
    while (!normalized.empty() && normalized.back() == '/') normalized.pop_back();
    return normalized;
}

static int asset_dir_entry_cmp(const void *a, const void *b) {
    const char *lhs = *(const char * const *)a;
    const char *rhs = *(const char * const *)b;
    return strcmp(lhs, rhs);
}

static bool asset_dir_push_entry(aAssetDirState *dir, const char *name) {
    if (dir->count == dir->capacity) {
        if (dir->capacity > SIZE_MAX / sizeof(char *) / 2) return false;
        size_t next = dir->capacity ? dir->capacity * 2 : 16;
        auto **entries = (char **)realloc(dir->entries, next * sizeof(char *));
        if (!entries) return false;
        dir->entries = entries;
        dir->capacity = next;
    }
    dir->entries[dir->count] = strdup(name);
    if (!dir->entries[dir->count]) return false;
    dir->count += 1;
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
    if (n > SIZE_MAX - sizeof(prefix)) return nullptr;
    auto *a = new (std::nothrow) aAsset{};
    if (!a) return nullptr;
    a->filename = (char *)malloc(sizeof(prefix) + n);
    if (!a->filename) { delete a; return nullptr; }
    memcpy(a->filename, prefix, sizeof(prefix) - 1);
    memcpy(a->filename + sizeof(prefix) - 1, filename, n + 1);
    size_t length = 0;
    bool found = asset_stat_size(a->filename, &length);
    if (!found) {
        // Reuse the path allocation for the root-level fallback.
        memcpy(a->filename + sizeof(DATA_PATH) - 1, filename, n + 1);
        found = asset_stat_size(a->filename, &length);
    }
    if (!found) { free(a->filename); delete a; return nullptr; }
    a->fileSize = length;   /* the stream itself opens lazily, see asset_ensure_open */
    return (AAsset *)a;
}

void AAsset_close(AAsset* asset) {
    l_debug("AAsset_close<%p>(%p)", __builtin_return_address(0), asset);
    if (asset) {
        aAsset * a = (aAsset *) asset;
        free(a->filename);
        if (a->opened) {
#ifdef USE_SCELIBC_IO
            sceLibcBridge_fclose(a->f);
#else
            fclose(a->f);
#endif
        }
        if (a->buffer) { free(a->buffer); a->buffer = NULL; a->bufferSize = 0; }
        delete a;
    }
}

int AAsset_read(AAsset* asset, void* buf, size_t count) {
    l_debug("AAsset_read<%p>(%p, %p, %zu)", __builtin_return_address(0), asset, buf, count);
    if (!asset) return -1;
    aAsset * a = (aAsset *) asset;
    if (!count || a->bytesRead >= a->fileSize) return 0;
    if (!buf) return -1;
    if (!asset_ensure_open(a)) return -1;
    if (count > a->fileSize - a->bytesRead) count = a->fileSize - a->bytesRead;
    if (count > INT_MAX) count = INT_MAX;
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
    const long long target = base + (long long)offset;
    if (target < 0 || target > (long long)LONG_MAX) return -1;
    if (a->opened && (size_t)target != a->bytesRead) {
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
    std::string normalizedDirName = normalize_asset_dir_name(dirName);
    std::string realDirPath = std::string(DATA_PATH) + "assets/";
    std::string fallbackDirPath = std::string(DATA_PATH);
    if (!normalizedDirName.empty()) { realDirPath += normalizedDirName + "/"; fallbackDirPath += normalizedDirName + "/"; }

    auto *dir = new (std::nothrow) aAssetDirState{};
    if (!dir) return nullptr;

    DIR *osDir = opendir(realDirPath.c_str());
    bool usingFallbackDir = false;
    if (!osDir) { osDir = opendir(fallbackDirPath.c_str()); usingFallbackDir = osDir != NULL; }
    if (!osDir) {
        l_warn("AAssetManager_openDir<%p>(%p, %s): opendir failed for %s",
               __builtin_return_address(0), mgr, dirName ? dirName : "(null)", realDirPath.c_str());
        return (AAssetDir *)dir;
    }

    struct dirent *entry = NULL;
    while ((entry = readdir(osDir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        std::string assetName = normalizedDirName;
        if (!assetName.empty()) assetName += "/";
        assetName += entry->d_name;
        if (!asset_dir_push_entry(dir, assetName.c_str())) {
            closedir(osDir);
            AAssetDir_close((AAssetDir *)dir);
            return nullptr;
        }
    }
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

void AAssetDir_close(AAssetDir* assetDir) {
    if (assetDir) {
        aAssetDirState *dir = (aAssetDirState *)assetDir;
        for (size_t i = 0; i < dir->count; ++i) free(dir->entries[i]);
        free(dir->entries);
        delete dir;
    }
}

int AAsset_openFileDescriptor(AAsset* asset, off_t* outStart, off_t* outLength) {
    if (!asset) { l_warn("AAsset_openFileDescriptor(%p, %p, %p): asset is null", asset, outStart, outLength); return -1; }
    aAsset * a = (aAsset *) asset;
    if (outStart) *outStart = 0;
    if (outLength) *outLength = a->fileSize;
    if (a->opened) {
#ifdef USE_SCELIBC_IO
        sceLibcBridge_fclose(a->f);
#else
        fclose(a->f);
#endif
        a->opened = false;
        a->f = NULL;
    }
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

    if (!a->opened && a->filename && !asset_ensure_open(a)) {
        l_error("AAsset_getBuffer: failed to open %s", a->filename);
        return NULL;
    }

    if (!a->opened || !a->f) { l_error("AAsset_getBuffer: asset not open and no filename to re-open"); return NULL; }

    if (a->fileSize == 0) {
#ifdef DEBUG_SOLOADER
        if (log_count < 4U) { l_warn("AAsset_getBuffer: asset %s has 0 size", a->filename ? a->filename : "(null)"); log_count++; }
#endif
        return NULL;
    }

    void *buf = malloc(a->fileSize);
    if (!buf) { l_error("AAsset_getBuffer: malloc(%zu) failed for %s", a->fileSize, a->filename ? a->filename : "(null)"); return NULL; }

    const long saved = (long)a->bytesRead;
#ifdef USE_SCELIBC_IO
    if (sceLibcBridge_fseek(a->f, 0, SEEK_SET)) { free(buf); return NULL; }
    size_t nread = sceLibcBridge_fread(buf, 1, a->fileSize, a->f);
    int restored = sceLibcBridge_fseek(a->f, saved, SEEK_SET);
#else
    if (fseek(a->f, 0, SEEK_SET)) { free(buf); return NULL; }
    size_t nread = fread(buf, 1, a->fileSize, a->f);
    int restored = fseek(a->f, saved, SEEK_SET);
#endif
    if (restored != 0) {
        a->bytesRead = nread;
        free(buf);
        return NULL;
    }

    if (nread != a->fileSize) { l_error("AAsset_getBuffer: read %zu/%zu bytes for %s", nread, a->fileSize, a->filename ? a->filename : "(null)"); free(buf); return NULL; }

    a->buffer = buf;
    a->bufferSize = a->fileSize;

#ifdef DEBUG_SOLOADER
    if (log_count < 8U) { l_info("AAsset_getBuffer: %s -> %p (%zu bytes)", a->filename ? a->filename : "(null)", buf, a->fileSize); log_count++; }
#endif
    return buf;
}
