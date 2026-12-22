#ifndef LPR_SUPERVISOR_SESSION_H
#define LPR_SUPERVISOR_SESSION_H
#include <stdint.h>
#include "../../../filed/include/filed/credentials.h"

/* sessiondから監督役への起動契約。PID 1 のFD表には管理用FDを複製しない。 */
enum {
    LPRS_JOB = 5,
    LPRS_FACTORY = 6,
    LPRS_FILES = 7,
    LPRS_PROCESS = 8,
    LPRS_POLICY = 10,
};
#define LPRS_JOB_RIGHTS (PACHA_R_USE | PACHA_R_WAIT | PACHA_R_CONTROL | PACHA_R_INSPECT)
#define LPRS_HEADER UINT64_C(0x51000000)
#define LPRS_IMAGE (LPRS_HEADER + 4096)
#define LPRS_PACKED UINT64_C(0x59000000)

struct lprs_start {
    uint64_t image_bytes;
    uint32_t uid;
    uint32_t gid;
    uint32_t control;
    uint32_t guest_fd;
    struct file_ticket ticket;
    uint32_t program_size;
    uint32_t loader_size;
    uint32_t terminal; /* FD 0はPTYの呼出端。FD 1, 2はnative診断用。 */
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
};

/* 呼出元は接続ごとに固定する。REGISTERは子Taskと専用の受信端を添付する。 */
/* term_request の下位 16 ビットで通常のプロセス要求と区別する。 */
enum { LPRS_TERMINAL = 0x8000 };

enum lprs_op {
    LPRS_REGISTER = 1, LPRS_EXEC, LPRS_GETPGID, LPRS_SETPGID, LPRS_GETSID,
    LPRS_SETSID, LPRS_GETFG, LPRS_SETFG, LPRS_KILL, LPRS_WAIT, LPRS_WAIT_GROUP,
    LPRS_ACTION, LPRS_CHECK, LPRS_CTTY, LPRS_READ, LPRS_MASK, LPRS_PARENT,
    LPRS_SUBREAPER, LPRS_GET_SUBREAPER, LPRS_VFORK, LPRS_PENDING, LPRS_CONSUME,
    LPRS_SET_ACTION_FLAGS, LPRS_TTY_WRITE, LPRS_ALLOC_TID, LPRS_CREDENTIALS,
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
    LPRS_TTY_CONFIGURE,
    LPRS_TTY_LABEL,
    LPRS_TTY_STAT,
    LPRS_TTY_SID,
    LPRS_TTY_CHOWN,
    LPRS_TTY_CHMOD,
    LPRS_TTY_ATTACH,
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
struct lprs_proc {
    int32_t pid, parent, group, sid, threads, state;
    uint32_t uid;
    uint32_t gid;
    uint64_t user_ns;
    uint64_t kernel_ns;
    char name[16];
};
enum { LPRS_IMAGE_TEXT = 8192 };
struct lprs_path { struct lprs_request request; char path[52]; };
enum fifo_state { FIFO_CONNECTED = 1, FIFO_READERS = 2, FIFO_WRITERS = 4 };
#define LPRS_CHILD_RIGHTS (PACHA_R_INSPECT | PACHA_R_WAIT | PACHA_R_SIGNAL | PACHA_R_CONTROL)
#define LPRS_PORT_RIGHTS (PACHA_R_RECV | PACHA_R_WAIT | PACHA_R_SEND)
#define LPRS_CLIENT (PACHA_R_CALL | PACHA_R_WAIT)
enum lprs_notice { CHILD_CHANGED = 1, SIGNAL_CHANGED = 2, TTY_CHANGED = 4, FIFO_CHANGED = 8, UNIX_CHANGED = 16 };
#endif
