#pragma once
#include <pacha/channel.h>
#include <pachaos/start.h>
#include <stdint.h>
#include "credentials.h"

/* 接続ごとに独立した窓を渡す。通常のファイル操作には端点、汎用要求にはkobox2の形式を使う。 */
enum { FILE_WINDOW = 16384, FILE_IMAGE_WINDOW = 256 * 1024, FILE_PATH_MAX = 4096 };

enum {
    FILE_ALLOW_GETDENTS = 1,
    FILE_ALLOW_REMOVE = 2,
    FILE_ALLOW_RENAME = 4,
    FILE_ALLOW_IDENTITY = 8,
    FILE_ALLOW_SETATTR = 16,
    FILE_ALLOW_SELINUX = 32,
    FILE_ALLOW_POLICY = 64,
};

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
    FILE_CLOSE,
    FILE_DERIVE,
    FILE_SYNC,
    FILE_DERIVE_READONLY,
    FILE_NAMESPACE,
    FILE_DERIVE_EXEC,
    FILE_EXEC_ATTRIBUTES,
    FILE_REVOKE,
    FILE_OFFER,
    FILE_REBIND,
    FILE_INHERIT,
    FILE_DERIVE_SELINUX,
    FILE_FS_TYPE,
    FILE_POLICY_QUERY,
    FILE_DELEGATE,
    FILE_ACCEPT,
    FILE_RX,
    FILE_ADOPT,
    FILE_EXEC_BUNDLE,
};

/* ポリシー照会端ではファイル名やオープンフラグを受け取らない。 */
enum file_policy_node {
    POLICY_STATUS, POLICY_CLASS, POLICY_PERMISSION, POLICY_ACCESS, POLICY_CONTEXT,
};

struct file_policy_query {
    char kind[48];
    char permission[48];
    char question[2 * FILE_CONTEXT_BYTES + 16];
};

struct file_request {
    uint32_t op, length;
    union {
        struct file_ticket ticket;
        struct {
            union {
                int64_t offset;
                /* OPEN では呼出元が共有する現在の umask を指定できる。 */
                struct { uint32_t creation_mask, use_mask; };
                struct { uint32_t no_new_privs, interpreter; };
            };
            uint64_t directory;
        };
    };
    uint32_t flags, mode;
};

/* 短いパスは接続要求と一緒に渡せる。長さは NUL 込み。
 * 実行専用端の FILE_EXEC では結果の窓に実行属性も返す。 */
struct file_inline_open {
    struct file_request request;
    char path[PACHA_IPC_BYTES - sizeof(struct file_request)];
};

struct file_info {
    uint64_t inode, size, blocks;
    uint32_t mode, uid, gid, links, block_size;
};

struct file_response {
    /* REGISTERでは登録番号、OPEN・DUPでは同じ利用者の専用キューで使う番号。 */
    union { uint64_t client, handle; };
    int64_t result;
    struct file_info info;
};

struct file_exec_bundle_reply {
    int32_t result;
    uint32_t size;
    uint32_t rx_offset;
    uint32_t rx_length;
    char interp[32];
};

_Static_assert(sizeof(struct file_response) <= PACHA_IPC_BYTES, "File reply too large");
_Static_assert(sizeof(struct file_exec_bundle_reply) <= PACHA_IPC_BYTES, "Exec reply too large");

static inline unsigned char *file_map_window(int fd, size_t bytes)
{
    unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
    struct pacha_mapping m = {.source = fd,
                              .address = 0x60000000,
                              .bytes = bytes,
                              .protection = rw,
                              .ceiling = rw,
                              .placement = PACHA_HINT};
    struct pacha_value addr;
    if (pacha_sys_memory_map(PACHA_LIBC_SELF, (struct pacha_list){(uintptr_t)&m, 1}, &addr, 1))
        return NULL;
    return (void *)addr.value;
}

static inline void file_unmap_window(void *window, size_t bytes)
{
    if (window)
        pacha_sys_memory_unmap(PACHA_LIBC_SELF,
                               (struct pacha_range){(uintptr_t)window, bytes});
}

static inline unsigned char *file_map(int fd)
{
    return file_map_window(fd, FILE_WINDOW);
}

static inline void file_unmap(void *window)
{
    file_unmap_window(window, FILE_WINDOW);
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

static inline const void *file_readonly_window(int fd, size_t bytes)
{
    struct pacha_mapping map = {
        .source = fd,
        .address = 0x60000000,
        .bytes = bytes,
        .protection = PACHA_VM_READ,
        .ceiling = PACHA_VM_READ,
        .placement = PACHA_HINT,
    };

    struct pacha_list mappings = {(uintptr_t)&map, 1};
    struct pacha_value address;
    int error = pacha_sys_memory_map(PACHA_LIBC_SELF, mappings, &address, 1);
    if (error) {
        return NULL;
    }

    return (const void *)address.value;
}
