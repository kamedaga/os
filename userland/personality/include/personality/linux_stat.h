#ifndef PERSONALITY_LINUX_STAT_H
#define PERSONALITY_LINUX_STAT_H

#include <stdint.h>

typedef struct lpr_linux_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t __pad0;
    uint64_t st_rdev;
    int64_t st_size;
    int64_t st_blksize;
    int64_t st_blocks;
    int64_t st_atime_sec;
    int64_t st_atime_nsec;
    int64_t st_mtime_sec;
    int64_t st_mtime_nsec;
    int64_t st_ctime_sec;
    int64_t st_ctime_nsec;
    int64_t __unused[3];
} lpr_linux_stat_t;

_Static_assert(sizeof(lpr_linux_stat_t) == 144, "Linux x86-64 stat layout");

typedef struct lpr_linux_statx_timestamp {
    int64_t tv_sec;
    uint32_t tv_nsec;
    int32_t reserved;
} lpr_linux_statx_timestamp_t;

typedef struct lpr_linux_statx {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t reserved0;
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    lpr_linux_statx_timestamp_t stx_atime;
    lpr_linux_statx_timestamp_t stx_btime;
    lpr_linux_statx_timestamp_t stx_ctime;
    lpr_linux_statx_timestamp_t stx_mtime;
    uint32_t stx_rdev_major;
    uint32_t stx_rdev_minor;
    uint32_t stx_dev_major;
    uint32_t stx_dev_minor;
    uint64_t stx_mnt_id;
    uint32_t stx_dio_mem_align;
    uint32_t stx_dio_offset_align;
    uint64_t reserved1[12];
} lpr_linux_statx_t;

_Static_assert(sizeof(lpr_linux_statx_t) == 256, "Linux x86_64 statx layout");

typedef struct lpr_linux_statfs {
    uint64_t f_type;
    uint64_t f_bsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    uint32_t f_fsid[2];
    uint64_t f_namelen;
    uint64_t f_frsize;
    uint64_t f_flags;
    uint64_t f_spare[4];
} lpr_linux_statfs_t;

_Static_assert(sizeof(lpr_linux_statfs_t) == 120, "Linux x86_64 statfs layout");

#endif
