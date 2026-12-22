#pragma once
#include <stdint.h>

enum {
    FILE_GROUPS_MAX = 65536,
    FILE_CONTEXT_BYTES = 256
};

struct file_ticket {
    uint64_t first;
    uint64_t second;
};

struct file_ids {
    uint32_t real;
    uint32_t effective;
    uint32_t saved;
    uint32_t fs;
};

/* Linux の資格情報を一つの読み取り専用 Memory で渡す。
 * プロセス内のポインタや PachaOS の権限 FD は含めない。 */
struct linux_caps {
    uint64_t permitted;
    uint64_t effective;
    uint64_t inheritable;
    uint64_t bounding;
    uint64_t ambient;
    uint32_t securebits;
    uint32_t no_new_privs;
};

/* ポリシーを読み込んだ Linux だけが SID を解決する。
 * 他のストレージインスタンスで採番した整数を再利用しない。 */
struct file_security {
    char context[FILE_CONTEXT_BYTES];
    char fscreate[FILE_CONTEXT_BYTES];
};

/* Supervisor がスレッドごとに保管する属性。FileD の登録には
 * 実際の VFS 操作で使う context と fscreate だけを送る。 */
struct process_labels {
    char previous[FILE_CONTEXT_BYTES];
    char exec[FILE_CONTEXT_BYTES];
    char keycreate[FILE_CONTEXT_BYTES];
    char sockcreate[FILE_CONTEXT_BYTES];
};

struct file_credentials {
    struct file_ids user;
    struct file_ids group;
    struct linux_caps caps;
    uint32_t mask;
    uint32_t count;
    struct file_security security;
    struct process_labels labels;
    uint32_t groups[];
};

struct file_identity {
    uint32_t op;
    uint32_t count;
};
