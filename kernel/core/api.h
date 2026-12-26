#ifndef PACHA_API_H
#define PACHA_API_H
#include "../../abi/include/pacha/syscall.h"
#include "user_copy.h"
#include "ipc.h"
#include "io.h"
#include "futex.h"

/* 以下の値は実行環境への指示。ユーザーのRAXへ渡してはならない。 */
#define SYS_PENDING INT64_MIN
#define SYS_RESTORED (INT64_MIN + 3) /* execと信号復帰は新文脈のRAXを維持する。 */
#define SYS_EXITED (INT64_MIN + 1)
#define SYS_RELOCK (INT64_MIN + 2) /* 権限の移動前に公開範囲を広げて再検査する。 */

union sys_record {
#define PACHA_LAYOUT(name, bytes, alignment) struct pacha_##name name;
#include "../../abi/include/pacha/layout.def"
#undef PACHA_LAYOUT
    uint64_t words[PACHA_BATCH];
    struct pacha_event events[PACHA_BATCH];
};

struct sys_context;
struct once_link {
    struct sys_context *call;
    struct once_link *next, **previous;
};

struct sys_node;
struct sys_runtime {
    struct vm_pool *vm;
    struct scheduler *scheduler;
    struct device_bus *devices;
    struct futex_domain futexes;
    struct slab nodes, watches;
    /* 課金・Buddy・Slab・liveの公開を保護する。既存FDの利用時は取得不要。 */
    struct klock allocation;
    struct klock retirement;
    struct sys_node *candidates;
    struct sys_node *live;
    struct sys_context *rechecks;
    bool collect, collecting;
    uint64_t next_id;
    /* 実機では待機中もsys_contextとCPU固有の退避領域を一体で保持する。
     * ホスト試験では呼出元が文脈を供給するためサイズは0。 */
    uint64_t epoch_ns;
    size_t execution_bytes;
    void (*notify)(struct thread *);
    /* 実機依存の処理は検査済みの入力を受け取る。未接続ならIOを返す。
     * ブート側が用意したオブジェクトの最後の参照は生成側へ返す。 */
    int64_t (*platform)(struct sys_context *);
    void (*retire)(struct object *);
};

struct sys_context {
    struct sys_runtime *runtime;
    struct thread *thread;
    uint64_t now;
    uint64_t task_id, thread_id;
    uint32_t weight_limit;

    /* 可変長入出力は固定後に用意した領域だけを渡す。コールバック後に破棄する。 */
    const struct io_vec *vectors;
    uint32_t vector_count;
    /* ここから下は一回の呼出し専用。待機中も同じ場所に保持する。 */
    struct pacha_regs regs;
    struct object *target;
    struct lock_guard access;
    union sys_record in;
    /* wait.once は戻り値だけを返し、出力ページの固定と同時には使わない。
     * 固定記録は自己参照を持つので、待機をまたいで領域を移動させない。 */
    union {
        struct {
            union sys_record out;
            struct user_span output;
        };
        struct {
            struct once_link links[PACHA_BATCH];
            struct fd_key keys[PACHA_BATCH];
            struct pacha_watch watches[PACHA_BATCH];
        };
    };
    size_t written;
    uint64_t token, progress;
    struct ipc_result delivery;
    struct fd_table *once_table, *poll_table;
    struct sys_context *recheck_next, **recheck_previous;
    bool pending, local, reap;
};

struct sys_spec {
    uint16_t input, output, target;
    uint64_t rights;
};
int sys_init(struct sys_runtime *, struct vm_pool *, struct scheduler *);
const struct sys_spec *sys_spec(uint64_t group, uint64_t operation);
const struct sys_spec *sys_request(const struct pacha_regs *);
/* 呼出側は所属表と寿命を保護する。対象の保持と出力固定を解いてからユーザーへ復帰。
 * 再開時はnowを更新する。終了で復帰を破棄する場合はThread回収前にsys_abortする。 */
int64_t pacha_syscall(struct sys_context *, const struct pacha_regs *);
/* 参加区間で試行する。NULLは保留中の呼出しの再開。SYS_RELOCKの場合に限り、
 * 参加を解いて編集側から再試行する。回収が必要ならreapをセットする。 */
int64_t sys_parallel(struct sys_context *, const struct pacha_regs *);
bool sys_private_fault(struct sys_runtime *, struct task *, uint64_t va, unsigned access);
int64_t sys_dispatch(struct sys_context *, const struct pacha_regs *);
int64_t sys_resume(struct sys_context *);
/* 編集区間の終了前、通知元のロックを解いてから呼ぶ。 */
void sys_recheck_pending(struct sys_runtime *);
void sys_abort(struct sys_context *);
void sys_collect(struct sys_runtime *);
void sys_collect_deferred(struct sys_runtime *);
#endif
