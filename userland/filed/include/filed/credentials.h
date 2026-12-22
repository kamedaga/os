#pragma once
#include <stdint.h>

/* 一回の IPC で本人の全資格情報を送る。部分的な変更は公開しない。 */
enum { FILE_GROUPS = 5 };
struct file_ids {
    uint32_t real, effective, saved, fs;
};
struct file_credentials {
    struct file_ids user, group;
    uint32_t mask, count, groups[FILE_GROUPS];
};
struct file_identity {
    uint32_t op;
    struct file_credentials credentials;
};
