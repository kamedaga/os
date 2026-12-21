#pragma once
#include <pacha/channel.h>
#include <pachaos/start.h>
#include <stdint.h>

/* 接続ごとに独立した窓を渡す。通常のファイル操作には端点、汎用要求にはkobox2の形式を使う。 */
enum { FILE_WINDOW = 16384, FILE_PATH_MAX = 4096 };

enum file_op {
    FILE_REGISTER,
    FILE_CONNECT,
    FILE_ATTACH,
    FILE_EXCHANGE,
    FILE_OPEN,
    FILE_DUP,
    FILE_EXEC,
    FILE_READ,
    FILE_WRITE,
    FILE_PREAD,
    FILE_SEEK,
    FILE_STAT,
    FILE_SNAPSHOT,
    FILE_SHARED,
    FILE_CLOSE
};

struct file_request {
    uint32_t op, length;
    int64_t offset;
    uint32_t flags, mode;
};

struct file_info {
    uint64_t inode, size, blocks;
    uint32_t mode, uid, gid, links, block_size;
};

struct file_response {
    uint64_t client;
    int64_t result;
    struct file_info info;
};

_Static_assert(sizeof(struct file_response) <= PACHA_IPC_BYTES, "File reply too large");

static inline unsigned char *file_map(int fd)
{
    unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
    struct pacha_mapping m = {.source = fd,
                              .address = 0x60000000,
                              .bytes = FILE_WINDOW,
                              .protection = rw,
                              .ceiling = rw,
                              .placement = PACHA_HINT};
    struct pacha_value addr;
    if (pacha_sys_memory_map(PACHA_LIBC_SELF, (struct pacha_list){(uintptr_t)&m, 1}, &addr, 1))
        return NULL;
    return (void *)addr.value;
}

static inline void file_unmap(void *window)
{
    if (window)
        pacha_sys_memory_unmap(PACHA_LIBC_SELF,
                               (struct pacha_range){(uintptr_t)window, FILE_WINDOW});
}

/* 返信用のFDも含めて余裕を確保する。表の拡張費用は所属Taskが負担する。 */
static inline int file_reserve_fds(unsigned needed)
{
    struct pacha_table_info t;
    int rc = pacha_sys_fd_table((struct pacha_value){0}, &t);
    if (rc || t.free >= needed)
        return rc;
    uint64_t capacity = (uint64_t)t.capacity * 2;
    if (capacity < t.capacity + needed)
        capacity = t.capacity + needed;
    return pacha_sys_fd_table((struct pacha_value){capacity}, &t);
}
