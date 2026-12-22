#ifndef LPR_SUPERVISOR_SESSION_H
#define LPR_SUPERVISOR_SESSION_H
#include <stdint.h>
#include "../../../filed/include/filed/credentials.h"

/* sessiondから監督役への起動契約。PID 1 のFD表には管理用FDを複製しない。 */
enum { LPRS_JOB = 5, LPRS_FACTORY = 6, LPRS_FILES = 7, LPRS_PROCESS = 8 };
#define LPRS_JOB_RIGHTS (PACHA_R_USE | PACHA_R_WAIT | PACHA_R_CONTROL | PACHA_R_INSPECT)
#define LPRS_HEADER UINT64_C(0x51000000)
#define LPRS_IMAGE (LPRS_HEADER + 4096)
#define LPRS_PACKED UINT64_C(0x59000000)

struct lprs_start {
    uint64_t image_bytes;
    uint32_t uid, gid;
    uint32_t control;
    uint32_t program_size, loader_size;
    uint32_t terminal; /* FD 0はPTYの呼出端。FD 1, 2はnative診断用。 */
    char program[256];
    char arguments[1024]; /* NUL区切りの追加引数。空文字で終端する。 */
};

/* 呼出元は接続ごとに固定する。REGISTERは子Taskと専用の受信端を添付する。 */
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
};
struct lprs_change { int32_t op, syscall; uint32_t args[1 + FILE_GROUPS]; };
struct lprs_identity { int32_t result; struct file_credentials credentials; };

struct lprs_alarm { int32_t op, set; uint64_t first, period; };
struct lprs_request { int32_t op, target, value; };
struct lprs_response {
    int32_t result, status;
    union {
        struct { uint64_t user_ns, kernel_ns; };
        struct { uint64_t first, period; };
    };
    uint32_t uid, gid;
};
/* 列挙と照会は同じ PID 空間を使う。引数列は NUL 区切りのまま分割して渡す。 */
struct lprs_proc {
    int32_t pid, parent, group, sid, threads, state;
    uint32_t uid, gid;
    uint64_t user_ns, kernel_ns;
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
