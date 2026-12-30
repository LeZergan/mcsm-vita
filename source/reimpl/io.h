/*
 * Copyright (C) 2021      Andy Nguyen
 * Copyright (C) 2022      Rinnegatamante
 * Copyright (C) 2022-2024 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

/**
 * @file  io.h
 * @brief Wrappers and implementations for some of the IO functions.
 */

#ifndef SOLOADER_IO_H
#define SOLOADER_IO_H

#ifdef __cplusplus
extern "C" {
#endif

/* One-time migration of old generated Android compatibility files. */
void mcsm_android_files_cleanup(void);

#include <stdio.h>
#include <sys/dirent.h>
#include <sys/syslimits.h>
#include <sys/fcntl.h>
#include <utime.h>

/* A caller that already resolved a read-only asset can reuse that exact slice. */
int asset_vfd_open_resolved(const char *physical, off_t base, off_t length);

#ifndef PATH_MAX
#define PATH_MAX 1024
#endif

#ifndef DT_DIR
#define DT_UNKNOWN 0
#define DT_FIFO 1
#define DT_CHR 2
#define DT_DIR 4
#define DT_BLK 6
#define DT_REG 8
#define DT_LNK 10
#define DT_SOCK 12
#define DT_WHT 14
#endif

// Must match the Android/bionic ARM32 `struct stat64` layout byte-for-byte:
// the game reads fields (notably st_size at offset 48) using bionic's layout.
// Do NOT use __packed__ or newlib's nlink_t/uid_t/gid_t (16-bit on vitasdk) -
// that put st_size at offset 38, so the engine read OBB sizes as garbage/0 and
// loaded no archive content. Fixed-width types + natural alignment reproduce the
// real layout (st_size@48, st_blksize@56, st_blocks@64, st_ino@96, sizeof=104).
typedef struct stat64_bionic {
    unsigned long long st_dev;
    unsigned char __pad0[4];
    unsigned long __st_ino;
    unsigned int st_mode;
    unsigned int st_nlink;
    unsigned long st_uid;
    unsigned long st_gid;
    unsigned long long st_rdev;
    unsigned char __pad3[4];
    long long st_size;
    unsigned long st_blksize;
    unsigned long long st_blocks;
    unsigned long st_atime;
    unsigned long st_atime_nsec;
    unsigned long st_mtime;
    unsigned long st_mtime_nsec;
    unsigned long st_ctime;
    unsigned long st_ctime_nsec;
    unsigned long long st_ino;
} stat64_bionic;

/* Android ARM32 uses the same 64-bit directory record for readdir/readdir64.
 * Natural alignment gives offsets 0/8/16/18/19 and a 280-byte record. */
typedef struct dirent64_bionic {
    uint64_t d_ino;
    int64_t d_off;
    uint16_t d_reclen;
    unsigned char d_type;
    char d_name[256];
} dirent64_bionic;

int open_soloader(const char * path, int oflag, ...);

/* Android-path-remapping filesystem wrappers (saves write under remapped paths). */
int mkdir_soloader(const char *path, mode_t mode);
int rename_soloader(const char *oldp, const char *newp);
int unlink_soloader(const char *path);
int remove_soloader(const char *path);
int rmdir_soloader(const char *path);
int access_soloader(const char *path, int amode);
int chmod_soloader(const char *path, mode_t mode);
int truncate_soloader(const char *path, off_t length);
int ftruncate_soloader(int fd, off_t length);
int lstat_soloader(const char *path, stat64_bionic *buf);
char *realpath_soloader(const char *path, char *resolved_path);
int chdir_soloader(const char *path);
int utime_soloader(const char *path, const struct utimbuf *times);

ssize_t read_soloader(int fd, void *buf, size_t count);
ssize_t write_soloader(int fd, const void *buf, size_t count);
/* Record writes performed by wrappers implemented outside io.c (pwrite/writev).
 * Keeps the close-time durability barrier authoritative for every write API. */
void savedata_note_reach_soloader(int fd, off_t reach);
void savedata_note_write_soloader(int fd, ssize_t result, size_t requested,
                                  const char *operation);

/* A snapshot of everything in the I/O layer that fails quietly. Filled by
 * mcsm_io_health_snapshot() and printed as part of the periodic health block, because
 * descriptor exhaustion and a full save-fd table are both invisible until something
 * downstream hangs or a save silently closes without its durability barrier. */
typedef struct McsmIoHealth {
    unsigned emfile_recovered;   /* opens that hit EMFILE/ENFILE and then succeeded  */
    unsigned emfile_failed;      /* opens that hit it and gave up                    */
    unsigned breaker_trips;      /* times the fd-pressure breaker opened             */
    unsigned cached_raw_fds;     /* archive fds currently parked in the cache        */
    unsigned savedata_fds_open;  /* tracked save descriptors open right now          */
    unsigned savedata_files_open;/* tracked save FILE* open right now                */
    int      savedata_overflowed;/* the save-fd table has overflowed at least once   */
} McsmIoHealth;

void mcsm_io_health_snapshot(McsmIoHealth *out);

/* Log how the preference set has actually been used this session: how many times it was
 * opened for reading vs writing, and how many durable closes it has had. `when` names
 * the moment (e.g. "after SavePrefs"). Reading zero READ opens alongside non-zero write
 * opens is the definitive signal that the failure is in the engine's resource lookup
 * rather than anywhere in the write/mirror/filesystem path. */
void mcsm_prefs_io_report(const char *when);

off_t lseek_soloader(int fd, off_t offset, int whence);

int obb_is_fd(int fd);

int asset_vfd_open(const char *path, off_t length);
/* Opens a file for reading; frees cached archive handles when none are left. */
int asset_fd_open(const char *path);
int asset_vfd_is(int fd);
ssize_t asset_vfd_read(int fd, void *buf, size_t count);
ssize_t asset_vfd_pread(int fd, void *buf, size_t count, off_t offset);
off_t asset_vfd_lseek(int fd, off_t offset, int whence);
int asset_vfd_fstat(int fd, stat64_bionic *buf);
int asset_vfd_close(int fd);
void asset_vfd_trim_cached_fds(unsigned int target_open);

FILE * fopen_soloader(const char * filename, const char * mode);
FILE * fdopen_soloader(int fd, const char *mode);
FILE * freopen_soloader(const char *filename, const char *mode, FILE *stream);

DIR *opendir_soloader(char *name);

int stat_soloader(const char * path, stat64_bionic * buf);

int fstat_soloader(int fd, stat64_bionic * buf);

struct dirent64_bionic * readdir_soloader(DIR *dir);

int readdir_r_soloader(DIR * dirp, dirent64_bionic * entry,
                       dirent64_bionic ** result);

int close_soloader(int fd);

int fclose_soloader(FILE *f);

int closedir_soloader(DIR *dir);

int fcntl_soloader(int fd, int cmd, ...);

int ioctl_soloader(int fd, int request, ... /* arg */);

int fsync_soloader(int fd);
void mcsm_save_io_snapshot(unsigned values[7]);

#ifdef __cplusplus
};
#endif

#endif // SOLOADER_IO_H
