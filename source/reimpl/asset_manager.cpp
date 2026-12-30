#include "reimpl/asset_manager.h"
#include "reimpl/io.h"
#include "utils/logger.h"
#include "utils/game_data.h"

#include <malloc.h>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <libc_bridge/libc_bridge.h>
#include <fcntl.h>
#include <cerrno>
#include <climits>
#include <new>

typedef struct assetManager {
    int dummy;
} assetManager;

typedef struct aAsset {
    char * filename;
    off_t base;
    bool mounted;
    FILE* f;
    size_t bytesRead;
    size_t fileSize;
    void *buffer;
} aAsset;

typedef struct aAssetDirState {
    char **entries;
    size_t count;
    size_t cursor;
    size_t capacity;
} aAssetDirState;

/* The manager is opaque and stateless. Publish one static instance without a
 * racy first-use malloc or copying an initialized pthread mutex. */
static assetManager g_AAssetManager = {};

static FILE *asset_fopen(const char *path) {
#ifdef USE_SCELIBC_IO
    return sceLibcBridge_fopen(path, "rb");
#else
    return mcsm_data_fopen(path);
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

static void asset_close_stream(aAsset *a) {
    if (!a->f) return;
#ifdef USE_SCELIBC_IO
    sceLibcBridge_fclose(a->f);
#else
    fclose(a->f);
#endif
    a->f = NULL;
}

static int asset_stream_seek(FILE *f, long offset, int whence) {
#ifdef USE_SCELIBC_IO
    return sceLibcBridge_fseek(f, offset, whence);
#else
    return fseek(f, offset, whence);
#endif
}

static bool asset_ensure_stream(aAsset *a) {
    if (a->f) return true;
    if(a->mounted) {
        int fd=asset_vfd_open_resolved(a->filename,a->base,(off_t)a->fileSize);
        if(fd<0)return false;
        a->f=mcsm_data_fdopen(fd);
        if(!a->f){int error=errno;asset_vfd_close(fd);errno=error;return false;}
    } else a->f = asset_fopen_with_retry(a->filename);
    if (!a->f) return false;
#ifndef USE_SCELIBC_IO
    setvbuf(a->f, NULL, _IOFBF, 32 * 1024);
#endif
    if (a->bytesRead && asset_stream_seek(a->f, (long)a->bytesRead, SEEK_SET)) {
        const int saved_errno = errno;
        asset_close_stream(a);
        errno = saved_errno;
        return false;
    }
    return true;
}

static int asset_dir_entry_cmp(const void *a, const void *b) {
    const char *lhs = *(const char * const *)a;
    const char *rhs = *(const char * const *)b;
    return strcmp(lhs, rhs);
}

static bool asset_dir_push_entry(aAssetDirState *dir, const char *name) {
    if(dir->count==dir->capacity) {
        if(dir->capacity>SIZE_MAX/2/sizeof(char *))return false;
        size_t capacity=dir->capacity?dir->capacity*2:32;
        char **new_entries=(char **)realloc(dir->entries,capacity*sizeof(char *));
        if(!new_entries)return false;
        dir->entries=new_entries;dir->capacity=capacity;
    }
    dir->entries[dir->count] = strdup(name);
    if (!dir->entries[dir->count]) return false;
    dir->count += 1;
    return true;
}

AAssetManager * AAssetManager_create() {
    return (AAssetManager *)&g_AAssetManager;
}

AAssetManager * AAssetManager_fromJava(void *env, void *assetManager) {
    (void)env; (void)assetManager;
    return AAssetManager_create();
}

AAsset* AAssetManager_open(AAssetManager* mgr, const char* filename, int mode) {
    if (!filename) { errno = EINVAL; return NULL; }
    char path[PATH_MAX];
    int path_size = snprintf(path, sizeof(path), DATA_PATH "assets/%s", filename);
    if (path_size < 0 || (size_t)path_size >= sizeof(path)) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    /* Most archives are immediately exported as descriptors. Resolve once
     * per open and retain the slice, without creating a FILE, a 32 KiB buffer
     * and two seeks just to discard them again. No cross-open negative cache:
     * a loose override still wins on the next open. */
    char physical[544];
    off_t base=0,length=0;
    int mounted=mcsm_asset_resolve(path,physical,sizeof(physical),&base,&length);
    if(mounted<0 && (errno==ENOENT || errno==ENOTDIR)) {
        snprintf(path,sizeof(path),DATA_PATH "%s",filename);
        mounted=mcsm_asset_resolve(path,physical,sizeof(physical),&base,&length);
    }
    if(mounted<0)return NULL;
    if(length<0 || (uint64_t)length>INT32_MAX){errno=EOVERFLOW;return NULL;}
    auto *a = new (std::nothrow) aAsset();
    if(!a){errno=ENOMEM;return NULL;}
    a->filename=strdup(mounted ? physical : path);
    if(!a->filename){delete a;errno=ENOMEM;return NULL;}
    a->fileSize=(size_t)length;
    a->base=base;
    a->mounted=mounted!=0;

    l_debug("AAssetManager_open<%p>(%p, %s, %i): %p", __builtin_return_address(0), mgr, path, mode, a);
    return (AAsset *) a;
}

void AAsset_close(AAsset* asset) {
    l_debug("AAsset_close<%p>(%p)", __builtin_return_address(0), asset);
    if (asset) {
        aAsset * a = (aAsset *) asset;
        free(a->filename);
        asset_close_stream(a);
        free(a->buffer);
        delete a;
    }
}

int AAsset_read(AAsset* asset, void* buf, size_t count) {
    l_debug("AAsset_read<%p>(%p, %p, %zu)", __builtin_return_address(0), asset, buf, count);
    if (!asset) return -1;
    aAsset * a = (aAsset *) asset;
    if(!count)return 0;
    if (!buf) { errno = EFAULT; return -1; }
    if (a->bytesRead >= a->fileSize) return 0;
    size_t remaining = a->fileSize - a->bytesRead;
    if (count > remaining) count = remaining;
    if (count > INT_MAX) count = INT_MAX;
    if (a->buffer) {
        memcpy(buf, (const unsigned char *)a->buffer + a->bytesRead, count);
        a->bytesRead += count;
        return (int)count;
    }
    if (!asset_ensure_stream(a)) return -1;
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
    size_t base;
    if (whence == SEEK_SET) base = 0;
    else if (whence == SEEK_CUR) base = a->bytesRead;
    else if (whence == SEEK_END) base = a->fileSize;
    else { errno = EINVAL; return -1; }
    if (offset < -(off_t)base ||
        (offset > 0 && (uint64_t)offset > a->fileSize - base)) {
        errno = EINVAL;
        return -1;
    }
    const size_t pos = (size_t)((off_t)base + offset);
    /* A closed stream (after fd export) can remain lazy. A resident full buffer
     * services seeks and reads directly without any further card I/O. */
    if (a->f && asset_stream_seek(a->f, (long)pos, SEEK_SET)) return -1;
    a->bytesRead = pos;
    return (off_t)pos;
}

off_t AAsset_getRemainingLength(AAsset* asset) {
    if (!asset) return (off_t)-1;
    aAsset * a = (aAsset *) asset;
    return a->bytesRead>=a->fileSize?0:(off_t)(a->fileSize-a->bytesRead);
}

off_t AAsset_getLength(AAsset* asset) {
    if (!asset) return (off_t)-1;
    aAsset * a = (aAsset *) asset;
    return (off_t)a->fileSize;
}

AAssetDir* AAssetManager_openDir(AAssetManager* mgr, const char* dirName) {
    /* The build disables C++ exceptions. Allocating std::string path builders
     * could therefore terminate instead of returning a recoverable OOM. Paths
     * share the same native bound as AAssetManager_open; never truncate them. */
    const char *start=dirName?dirName:"";
    while(*start=='/')++start;
    size_t length=strlen(start);
    while(length && start[length-1]=='/')--length;
    char normalized[PATH_MAX],realDirPath[PATH_MAX],fallbackDirPath[PATH_MAX];
    if(length>=sizeof(normalized)) {errno=ENAMETOOLONG;return NULL;}
    memcpy(normalized,start,length);normalized[length]=0;
    int real_size=snprintf(realDirPath,sizeof(realDirPath),DATA_PATH "assets/%s%s",normalized,length?"/":"");
    int fallback_size=snprintf(fallbackDirPath,sizeof(fallbackDirPath),DATA_PATH "%s%s",normalized,length?"/":"");
    if(real_size<0 || fallback_size<0 || (size_t)real_size>=sizeof(realDirPath) ||
       (size_t)fallback_size>=sizeof(fallbackDirPath)) {errno=ENAMETOOLONG;return NULL;}

    auto *dir = new (std::nothrow) aAssetDirState;
    if (!dir) { errno = ENOMEM; return NULL; }
    dir->entries = NULL; dir->count = 0; dir->cursor = 0; dir->capacity=0;

    McsmDataDirectory *osDir = mcsm_data_opendir(realDirPath);
    bool usingFallbackDir = false;
    if(!osDir && errno!=ENOENT && errno!=ENOTDIR) {
        const int error=errno;AAssetDir_close((AAssetDir *)dir);errno=error;return NULL;
    }
    if (!osDir) { osDir = mcsm_data_opendir(fallbackDirPath); usingFallbackDir = osDir != NULL; }
    if(!osDir && errno!=ENOENT && errno!=ENOTDIR) {
        const int error=errno;AAssetDir_close((AAssetDir *)dir);errno=error;return NULL;
    }
    if (!osDir) {
        l_warn("AAssetManager_openDir<%p>(%p, %s): opendir failed for %s",
               __builtin_return_address(0), mgr, dirName ? dirName : "(null)", realDirPath);
        return (AAssetDir *)dir;
    }

    for (;;) {
        errno=0;
        struct dirent *entry=mcsm_data_readdir(osDir);
        if(!entry) {
            const int error=errno;
            if(error) {mcsm_data_closedir(osDir);AAssetDir_close((AAssetDir *)dir);errno=error;return NULL;}
            break;
        }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        char assetName[PATH_MAX];
        int name_size=snprintf(assetName,sizeof(assetName),"%s%s%s",normalized,length?"/":"",entry->d_name);
        if(name_size<0 || (size_t)name_size>=sizeof(assetName)) {
            mcsm_data_closedir(osDir);AAssetDir_close((AAssetDir *)dir);errno=ENAMETOOLONG;return NULL;
        }
        if (!asset_dir_push_entry(dir, assetName)) {
            l_error("AAssetManager_openDir: incomplete directory, allocation failed: %s",assetName);
            mcsm_data_closedir(osDir);AAssetDir_close((AAssetDir *)dir);errno=ENOMEM;return NULL;
        }
    }
    mcsm_data_closedir(osDir);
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
    asset_close_stream(a);
    int ret = asset_vfd_open_resolved(a->filename, a->base, (off_t)a->fileSize);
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

    if (!asset_ensure_stream(a)) { l_error("AAsset_getBuffer: failed to re-open %s", a->filename); return NULL; }

    if (a->fileSize == 0) {
#ifdef DEBUG_SOLOADER
        if (log_count < 4U) { l_warn("AAsset_getBuffer: asset %s has 0 size", a->filename ? a->filename : "(null)"); log_count++; }
#endif
        return NULL;
    }

    void *buf = malloc(a->fileSize);
    if (!buf) { l_error("AAsset_getBuffer: malloc(%zu) failed for %s", a->fileSize, a->filename ? a->filename : "(null)"); return NULL; }

    if (asset_stream_seek(a->f, 0, SEEK_SET)) { free(buf); return NULL; }
#ifdef USE_SCELIBC_IO
    size_t nread = sceLibcBridge_fread(buf, 1, a->fileSize, a->f);
#else
    size_t nread = fread(buf, 1, a->fileSize, a->f);
#endif

    /* getBuffer does not advance the asset's logical read cursor. Release the
     * now-redundant FILE buffer/fd; any failure reopens at the original cursor. */
    asset_close_stream(a);

    if (nread != a->fileSize) { l_error("AAsset_getBuffer: read %zu/%zu bytes for %s", nread, a->fileSize, a->filename ? a->filename : "(null)"); free(buf); return NULL; }

    a->buffer = buf;

#ifdef DEBUG_SOLOADER
    if (log_count < 8U) { l_info("AAsset_getBuffer: %s -> %p (%zu bytes)", a->filename ? a->filename : "(null)", buf, a->fileSize); log_count++; }
#endif
    return buf;
}
