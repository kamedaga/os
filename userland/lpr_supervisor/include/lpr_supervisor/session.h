#ifndef LPR_SUPERVISOR_SESSION_H
#define LPR_SUPERVISOR_SESSION_H
#include <stdint.h>
#include "cgroup_types.h"
#include "../../../filed/include/filed/credentials.h"

/* sessiondから監督役への起動契約。PID 1 のFD表には管理用FDを複製しない。 */
enum {
    LPRS_JOB = 5,
    LPRS_FACTORY = 6,
    LPRS_FILES = 7,
    LPRS_PROCESS = 8,
    LPRS_POLICY = 10,
    LPRS_NETWORK = 11,
    LPRS_PTMX = 12,
    LPRS_NAMES = 13,
    /* 交代先の LPR が起動時だけ保持する。ゲストの FD 表には渡さない。 */
    LPRS_APP_FILE = 14,
    LPRS_APP_CODE = 15,
    LPRS_LOADER_FILE = 16,
    LPRS_LOADER_CODE = 17,
    LPRS_GPU_RENDER = 18,
    LPRS_GPU_PRIMARY = 19,
    LPRS_INPUT = 20,
};

/* セッション内の名前を Supervisor から LPR へ読み取り専用で公開する。 */
struct lprs_names {
    uint32_t named_active;
    uint32_t hostname_seq;
    char hostname[65];
    char boot_id[37];
    uint64_t cgroup_generation;
    uint64_t mount_generation;
    /* 先頭の / と末尾の NUL を含む長さ。名前自体は Supervisor にだけ置く。 */
    uint64_t path_lengths[2];
    /* bit 0 は公開対応印(1)。上位ビットは p->interrupts != 0 のプロセス数。
     * 値が 1 なら全プロセスで未処理の捕捉済みシグナルがないため LPRS_CHECK を省略できる。 */
    uint64_t interrupt_state;
    /* 512-bit Bloom filter over normalized socket/FIFO paths (no leading '/' or NUL).
     * seqlock: 0 = unsupported, odd = update in progress, even >= 2 = consistent snapshot. */
    uint32_t path_bloom_seq;
    uint32_t path_bloom_pad;
    uint64_t path_bloom[8];
};

static inline void lprs_path_hashes(const unsigned char *p, unsigned len,
                                    unsigned *h1, unsigned *h2)
{
    uint32_t a = 2166136261u;
    uint32_t b = 0x9e3779b9u;
    for (unsigned i = 0; i < len; ++i) {
        a = (a ^ p[i]) * 16777619u;
        b = (b ^ p[i]) * 2246822519u + i;
    }
    *h1 = (a ^ (a >> 16)) & 511u;
    *h2 = (b ^ (b >> 13)) & 511u;
}

static inline void lprs_bloom_record(uint64_t bloom[8], const void *path, unsigned len)
{
    const unsigned char *p = (const unsigned char *)path;
    while (len && *p == '/') { ++p; --len; }
    if (!len) return;
    unsigned h1, h2;
    lprs_path_hashes(p, len, &h1, &h2);
    bloom[h1 >> 6] |= UINT64_C(1) << (h1 & 63);
    bloom[h2 >> 6] |= UINT64_C(1) << (h2 & 63);
}

static inline int lprs_possible_path(const struct lprs_names *names,
                                     const void *path, unsigned len)
{
    if (!names) return 1;
    if (!__atomic_load_n(&names->named_active, __ATOMIC_ACQUIRE)) return 0;
    uint32_t s1 = __atomic_load_n(&names->path_bloom_seq, __ATOMIC_ACQUIRE);
    if (!s1 || (s1 & 1u)) return 1;
    const unsigned char *p = (const unsigned char *)path;
    while (len && *p == '/') { ++p; --len; }
    if (!len) return 0;
    unsigned h1, h2;
    lprs_path_hashes(p, len, &h1, &h2);
    uint64_t w1 = __atomic_load_n(&names->path_bloom[h1 >> 6], __ATOMIC_RELAXED);
    uint64_t w2 = __atomic_load_n(&names->path_bloom[h2 >> 6], __ATOMIC_RELAXED);
    int hit = !!(w1 & (UINT64_C(1) << (h1 & 63))) &&
              !!(w2 & (UINT64_C(1) << (h2 & 63)));
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint32_t s2 = __atomic_load_n(&names->path_bloom_seq, __ATOMIC_RELAXED);
    if (s1 != s2) return 1;
    return hit;
}

static inline void lprs_record_length(uint64_t lengths[2], unsigned bytes)
{
    if (bytes < 128) lengths[bytes / 64] |= UINT64_C(1) << (bytes % 64);
}

static inline int lprs_possible_length(const struct lprs_names *names, unsigned bytes)
{
    if (!names || bytes >= 128) return 1;
    if (!__atomic_load_n(&names->named_active, __ATOMIC_ACQUIRE)) return 0;
    unsigned i = bytes / 64;
    uint64_t word = __atomic_load_n(&names->path_lengths[i], __ATOMIC_ACQUIRE);
    /* 長さを公開しない Supervisor との組合せでは通常の照会に戻す。 */
    if (!word && !__atomic_load_n(&names->path_lengths[1 - i], __ATOMIC_ACQUIRE)) return 1;
    return !!(word & (UINT64_C(1) << (bytes % 64)));
}
#define LPRS_JOB_RIGHTS (PACHA_R_USE | PACHA_R_WAIT | PACHA_R_CONTROL | PACHA_R_INSPECT)
#define LPRS_HEADER UINT64_C(0x51000000)
#define LPRS_IMAGE (LPRS_HEADER + 4096)
#define LPRS_IDENTITY UINT64_C(0x57000000)
#define LPRS_PACKED UINT64_C(0x59000000)

struct lprs_code {
    uint32_t offset, length; /* length が 0 なら検査済み FD はなく、LPR で検査する。 */
};

struct lprs_start {
    uint64_t image_bytes;
    uint32_t uid;
    uint32_t gid;
    uint32_t control;
    uint32_t report_lifecycle;
    uint32_t inherited_identity;
    uint32_t network;
    uint32_t input;
    uint32_t gpu; /* 0: none, 1: render, 2: render + primary */
    uint32_t guest_fd;
    struct file_ticket ticket;
    uint32_t program_size;
    uint32_t loader_size;
    uint32_t terminal; /* FD 0はPTYの呼出端。FD 1, 2はnative診断用。 */
    uint32_t ptmx; /* PTY の作成端は Supervisor だけが保持する。 */
    uint64_t bounding;
    uint64_t permitted;
    uint64_t effective;
    /* 権限遷移で起動した LPR にだけ設定する。 */
    uint32_t exec_pid;
    uint32_t exec_mask;
    uint32_t gained_caps;
    uint64_t signal_mask;
    uint64_t ignored_signals;
    struct file_security security;
    char program[256];
    char arguments[1024]; /* NUL区切りの追加引数。空文字で終端する。 */
    struct lprs_code app_code, loader_code;
};

/* 端末の入出力要求は先頭の 16 ビットで通常のプロセス要求と区別する。 */
enum { LPRS_TERMINAL = 0x8000 };

/* 呼出元は接続ごとに固定する。REGISTERは子Taskと専用の受信端を添付する。 */
enum lprs_op {
    LPRS_REGISTER = 1, LPRS_EXEC, LPRS_GETPGID, LPRS_SETPGID, LPRS_GETSID,
    LPRS_SETSID, LPRS_GETFG, LPRS_SETFG, LPRS_KILL, LPRS_WAIT, LPRS_WAIT_GROUP,
    LPRS_ACTION, LPRS_CHECK, LPRS_MASK = 16, LPRS_PARENT,
    LPRS_SUBREAPER, LPRS_GET_SUBREAPER, LPRS_VFORK, LPRS_PENDING, LPRS_CONSUME,
    LPRS_SET_ACTION_FLAGS, LPRS_ALLOC_TID = 25, LPRS_CREDENTIALS,
    LPRS_FIFO_CREATE, LPRS_FIFO_STAT, LPRS_FIFO_UNLINK, LPRS_FIFO_OPEN,
    LPRS_FIFO_STATE, LPRS_FIFO_CLOSE,
    LPRS_PROC_INFO, LPRS_PROC_NEXT, LPRS_PROC_READ, LPRS_PROC_IDS, LPRS_PROC_WRITE, LPRS_THREAD_EXIT, LPRS_THREAD_NEXT,
    LPRS_UNIX, LPRS_SHM, LPRS_ALARM, LPRS_PIDFD,
    LPRS_LOAD_IMAGE,
    LPRS_REPLACE_IMAGE,
    LPRS_CANCEL_IMAGE,
    LPRS_TAKE_FILE,
    LPRS_STAGE_STREAM,
    LPRS_REGISTER_PIDFD,
    LPRS_SET_ATTRIBUTE,
    LPRS_GET_CAPS,
    LPRS_RAISE_LIMIT,
    LPRS_TTY_LABEL = 54,
    LPRS_TTY_STAT,
    LPRS_TTY_SID,
    LPRS_TTY_CHOWN,
    LPRS_TTY_CHMOD,
    LPRS_TTY_ATTACH,
    LPRS_NET,
    LPRS_PTY_OPEN,
    LPRS_PTY_NEXT,
    LPRS_TTY_DETACH,
    LPRS_TTY_ACCESS,
    LPRS_FORK_FILES,
    LPRS_CGROUP,
    LPRS_SET_PDEATHSIG, LPRS_GET_PDEATHSIG,
    LPRS_PIDFD_INFO,
    LPRS_OOM_GET,
    LPRS_OOM_SET,
    LPRS_SETHOSTNAME,
    LPRS_MOUNT_CHANGED,
    LPRS_SET_COMM,
    LPRS_USER_MAP,
};

/* user namespace は初期空間と、その直下の root 単独の写像だけに限定する。 */
enum {
    USER_MAP_UID = 1,
    USER_MAP_GID = 2,
    USER_MAP_DENY_GROUPS = 4,
    USER_MAP_PRIVATE = 8,
};

struct lprs_pidfd_info {
    int32_t pid, parent, exited, status;
    uint64_t cgroup_inode;
    struct file_ids user, group;
};

/* パスと入出力は添付した 1 ページに置く。権限と PID は呼出端から確認する。 */
struct lprs_cg {
    int32_t op, action, result, pid;
    uint32_t kind, length, removed;
    uint64_t id, offset, anchor, sequence;
};

/* 番号は devpts のパス検索専用。open 後は記述ごとのキーを使い、
 * 寿命用の FD を持つ最後の参照が閉じた時にキーを失効させる。 */
enum { LPRS_PTY_MASTER = -2, LPRS_PTY_CTTY = -1 };
/* devpts と独立した番号空間。仮想端末を /dev/pts/N 経由では開かせない。 */
enum { LPRS_VT_BASE = 1 << 24, LPRS_VT_COUNT = 63 };
static inline int lprs_is_vt(int n)
{
    return n > LPRS_VT_BASE && n <= LPRS_VT_BASE + LPRS_VT_COUNT;
}
#define LPRS_TTY_HANDLE_RIGHTS (PACHA_R_WAIT | PACHA_R_TRANSFER | PACHA_R_INSPECT | PACHA_R_DUP)
struct lprs_tty {
    int32_t op, target, value, number;
    uint64_t key[2];
};

/* IPC 本文の残り 40 バイトには x86_64 の termios も格納できる。 */
struct lprs_tty_io {
    uint16_t operation, size;
    uint32_t command;
    uint64_t key[2];
    unsigned char data[40];
};

enum image_role {
    IMAGE_PROGRAM,
    IMAGE_LOADER,
    IMAGE_SCRIPT_INTERPRETER,
};

enum process_attribute {
    ATTR_CURRENT = 1,
    ATTR_PREVIOUS,
    ATTR_EXEC,
    ATTR_FSCREATE,
    ATTR_KEYCREATE,
    ATTR_SOCKCREATE,
    ATTR_COUNT
};

/* 補助グループの配列と属性の文字列は別の Memory に置く。応答には読取専用の
 * 資格情報と、ファイル接続の変更が必要な場合は利用端を添付する。 */
struct lprs_change {
    int32_t op;
    union {
        int32_t syscall;
        int32_t attribute;
    };
    uint64_t args[5];
};

/* getcap だけが許可された呼出元に他の属性を公開しない。 */
struct lprs_cap_result {
    int32_t result;
    uint64_t effective;
    uint64_t permitted;
    uint64_t inheritable;
};

struct lprs_identity {
    int32_t result;
    uint32_t count;
    uint32_t private_users;
    struct linux_caps local_caps;
};

struct lprs_image_path {
    struct file_ticket directory;
    unsigned flags;
    char name[4096];
};

struct lprs_load_result {
    int result;
    unsigned size;
    unsigned replace;
    unsigned rx_offset;
    unsigned rx_length;
    unsigned loader_size;
    unsigned loader_rx_offset;
    unsigned loader_rx_length;
};

#define LPRS_EXEC_ARGS UINT64_C(0x58000000)
enum { LPRS_ARG_BYTES = 128 * 1024, LPRS_ARG_COUNT = 1024 };

/* 文字列は先頭から、継承する FD は末尾から詰める。 */
struct lprs_exec_file {
    int32_t index;
    int32_t standard;
    uint64_t ofd;
    struct file_ticket ticket;
};

enum inherited_kind {
    INHERIT_FILE,
    INHERIT_STREAM,
    INHERIT_ALIAS,
    INHERIT_WATCH,
    INHERIT_CLOSE,
};

struct lprs_inherited {
    int32_t op;
    int32_t record;
    int32_t kind;
    int32_t token;
    int32_t clock;
    int32_t source;
    uint32_t events;
    uint32_t active;
    uint32_t disabled;
    int32_t index;
    int32_t standard;
    uint64_t ofd;
    uint64_t handle;
};

struct lprs_arguments {
    uint64_t limits[16][2];
    uint64_t blocked;
    uint32_t ofd_sequence;
    unsigned stream_count;
    unsigned file_count;
    unsigned argc;
    unsigned envc;
    char path[4096];
    char cwd[4096];
    char strings[LPRS_ARG_BYTES];
    unsigned seccomp_bytes; /* argv/env と FD の間に置く検証済みフィルター */
};

struct lprs_alarm { int32_t op, set; uint64_t first, period; };
struct lprs_request { int32_t op, target, value; };
struct lprs_response {
    int32_t result, status;
    union {
        struct { uint64_t user_ns, kernel_ns; };
        struct { uint64_t first, period; };
    };
    uint32_t uid;
    uint32_t gid;
};
/* 列挙と照会は同じ PID 空間を使う。引数列は NUL 区切りのまま分割して渡す。 */
enum { LPRS_COMM_BYTES = 16 };
struct lprs_proc {
    int32_t pid, parent, group, sid, threads, state;
    uint32_t uid;
    uint32_t gid;
    uint64_t user_ns;
    uint64_t kernel_ns;
    char name[LPRS_COMM_BYTES];
};
enum { LPRS_IMAGE_TEXT = 8192 };
struct lprs_path { struct lprs_request request; char path[52]; };
enum fifo_state { FIFO_CONNECTED = 1, FIFO_READERS = 2, FIFO_WRITERS = 4 };
#define LPRS_CHILD_RIGHTS (PACHA_R_INSPECT | PACHA_R_WAIT | PACHA_R_SIGNAL | PACHA_R_CONTROL)
#define LPRS_PORT_RIGHTS (PACHA_R_RECV | PACHA_R_WAIT | PACHA_R_SEND)
#define LPRS_CLIENT (PACHA_R_CALL | PACHA_R_WAIT)
enum lprs_notice { CHILD_CHANGED = 1, SIGNAL_CHANGED = 2, TTY_CHANGED = 4, FIFO_CHANGED = 8, UNIX_CHANGED = 16, HOSTNAME_CHANGED = 32, CGROUP_CHANGED = 64, MOUNT_CHANGED = 128 };
#endif
