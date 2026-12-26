#ifndef PACHA_EXECUTION_H
#define PACHA_EXECUTION_H
#include "channel.h"

enum task_state { DRAFT, LIVE, EXITING, EXITED };
enum thread_state { NEW, READY, RUNNING, SAVING, BLOCKED, DEAD };
enum wait_state { IDLE, ARMING, ARMED, DONE };
enum save_reason { PREEMPT, YIELD, PARK, STOP, EXIT_THREAD };

struct wait {
    uint64_t token, deadline;
    enum wait_state state;
    int result;
    bool edge;
    uint32_t watched_fd; /* 端点の単一FD待ち列にいる間だけ有効。 */
};

struct thread;
struct cpu;

/* 購読とタイマーの記録は呼出側が用意し、解除するまで保持する。
 * 購読は完了処理後に再利用できる。FD表を破棄する前に必ず解除する。 */
struct subscription {
    struct fd_table *table;
    struct fd_key *keys;
    uint32_t count;
    struct subscription *next;
    struct thread *waiter;
    uint64_t token;
};

struct alarm {
    struct thread *waiter;
    uint64_t token, deadline;
    struct alarm *next;
};

struct timer_queue {
    struct cpu *owner;
    struct io_stream *timers;
    struct alarm *head;
};

/* 非同期通知は同じ番号の先着値を残す。配送中やOOMでも追加の確保を必要としない。 */
struct signal_queue {
    uint64_t bits, values[64];
};
int signal_post(struct signal_queue *, uint64_t number, uint64_t value);
uint64_t signal_visible(const struct signal_queue *, uint64_t mask);
int signal_remove(struct signal_queue *, uint64_t number, uint64_t *value);

struct task {
    struct object object;
    struct job *job;
    struct task *job_next, **job_link;
    struct watch_list watches;
    struct charge body;
    struct fd_table files;
    struct klock access;
    struct thread *threads;
    struct signal_queue pending;
    enum task_state state;
    uint32_t count, handles;
    int result;
    uint64_t user_ns, kernel_ns;
    bool replacing, stopped, time_saturated;
    struct thread *replacement_owner;
    struct task *image;
    struct fd_key image_key;
    struct address_space *space; /* 実行前に接続し、Taskの回収時に下位表を返す。 */
};

struct affinity {
    const uint64_t *words;
    uint32_t count;
};

struct thread {
    struct object object;
    struct watch_list watches;
    struct charge body;
    struct task *task;
    struct thread *next_member;
    struct thread *prev_ready, *next_ready;
    struct cpu *cpu;
    struct affinity allowed;
    /* 完了と退避を同じロックで確定する。通知は実行環境の登録時だけ行う。 */
    struct klock run_lock;
    void (*notify)(struct thread *);
    struct wait wait;
    struct wait_link link;
    struct ipc_call call;
    struct futex *waiting_on, *owned;
    uint32_t base_weight, pi_id;
    enum thread_state state;
    enum save_reason reason;
    uint32_t starts, weight;
    uint64_t vruntime, remainder, lag;
    uint64_t user_ns, kernel_ns;
    int result;
    bool stopped, exiting, parked;
};

struct cpu {
    /* 隣のCPUの期限列を書き換えても、このCPUのキューロックと同じ行を共有しない。 */
    _Alignas(64) uint32_t id;
    uint32_t queued;
    struct klock queue_lock;
    void (*kick)(struct cpu *);
    uint64_t load_hint; /* 候補選択専用。キューへの参照は渡さない。 */
    bool online, in_user;
    struct thread *head, *current, *yielded;
    uint64_t baseline, since, slice_start, save_id;
    uint64_t irq_start, irq_ns, idle_ns;
    uint64_t user_ns, kernel_ns;
    uint32_t irq_depth;
    struct timer_queue deadlines;
};

struct scheduler {
    struct cpu *cpus;
    uint32_t count;
};

/* 呼出側はTaskの所属関係、対象Thread、CPUキューの順に排他する。
 * 初期参照は状態遷移のためにExitedまたはDeadまで保持し、表とキューを外してから返す。
 * 最後の参照を返したときは、回収対象のFactoryをlastで受け取る。 */
int task_create(struct task *, struct factory *);
/* 空間のあるTaskを複製する場合は、子の課金先で作った空の空間を渡す。
 * 成功時だけ子に所有権を移す。失敗時は空のまま呼出側へ返す。 */
int task_attach_space(struct task *, struct address_space *);
int task_clone(struct task *, struct task *source, struct factory *, struct address_space *child_space,
               struct fd_entry *fresh, uint32_t count);
int task_exit(struct task *, int result);
int task_result(const struct task *, int *result);
int task_stop(struct task *, bool stop);
/* 退避中は準備用Taskを保持する。確定時に準備用FDの世代を再検査して消費する。
 * 編集区間で参照を返し、外部所有の最終参照だけをretireへ通知する。管理ノードの回収は呼出側が確定後に行う。 */
int task_replace_begin(struct task *, struct task *image, uint32_t image_fd,
                       struct thread *caller);
int task_replace_finish(struct task *, struct task *image, struct thread *caller,
                        bool commit, void (*retire)(struct object *));
/* 終了後にFDを一つずつ外し、表の排他外でcap_dropする。
 * cursorは0から始め、CLOSEDが返ったら表を破棄できる。 */
int task_drain(struct task *, uint32_t *cursor, struct capability *out);
/* 終了した空間は先に外す。結果を参照するFDが残る間は本体を残してBUSYを返す。 */
int task_reap(struct task *, struct factory **last);

/* 許可CPU集合の配列はThreadが終了するまで保持し、内容を変更しない。 */
int thread_create(struct thread *, struct task *, struct factory *, struct affinity);
int thread_add_start(struct thread *);
void thread_drop_start(struct thread *);
int thread_start(struct cpu *, struct thread *);
int thread_stop(struct thread *, bool stop);
int thread_exit(struct thread *, int result);
bool thread_context_access(const struct thread *);
int thread_reap(struct thread *, struct factory **last);

/* トークンは保持中のThread内で一意。全監視先への登録後に成立条件を再確認する。
 * 完了後は監視先から登録を外してから結果を取り出し、Threadの参照を返す。 */
int wait_begin(struct thread *, uint64_t deadline, uint64_t *token);
int wait_abort(struct thread *, uint64_t token);
int wait_arm(struct thread *, uint64_t token, bool level, uint64_t now);
int wait_complete(struct thread *, uint64_t token, int result);
int wait_expire(struct thread *, uint64_t token, uint64_t now);
int wait_event(struct thread *, uint64_t token, struct fd_key, bool signalled);
int wait_take(struct thread *, uint64_t token, int *result);

/* FD表、待機Threadの順に排他する。keysにはcount件の専用領域を渡す。
 * 表を変更する側も該当する待機者を保護し、完了後の起床か退避完了処理につなぐ。 */
int wait_bind(struct subscription *, struct fd_table *, const uint32_t *numbers,
              struct fd_key *keys, uint32_t count);
int wait_next(struct subscription *, struct thread *, uint64_t deadline, uint64_t *token);
int wait_cancel(struct subscription *);
int wait_finish(struct subscription *, struct thread *, uint64_t token);
int wait_unbind(struct subscription *);

/* タイマーキュー、Threadの順に排他する。登録中は待機者の参照を保持する。
 * 取り出した記録はキューから外れているため、完了時にトークンを再検査する。 */
int timer_arm(struct timer_queue *, struct alarm *, struct thread *);
int timer_disarm(struct timer_queue *, struct alarm *);
struct alarm *timer_pop(struct timer_queue *, uint64_t now);
uint64_t sched_deadline(const struct cpu *, const struct timer_queue *);

/* CPU番号は配列の添字、時刻は単調時計のns。退避完了には元のCPUと要求IDが必要。
 * 待機完了や停止解除で実行可能になったBlockedにはsched_wakeを呼ぶ。 */
#define QUANTUM_NS UINT64_C(2000000)
void sched_init(struct scheduler *, struct cpu *, uint32_t count);
int sched_dispatch(struct cpu *, uint64_t now);
int sched_account(struct cpu *, uint64_t now, bool kernel);
/* 割込み中の切替は最外周の復帰後に行う。kernelは割込み直前の実行モード。 */
int sched_irq_enter(struct cpu *, uint64_t now, bool kernel);
int sched_irq_leave(struct cpu *, uint64_t now);
int sched_weight(struct thread *, uint32_t weight, uint64_t now, bool kernel);
bool sched_due(const struct cpu *, uint64_t now);
int sched_save(struct cpu *, enum save_reason, uint64_t now, bool kernel,
               uint64_t *id);
int sched_saved(struct cpu *, uint64_t id);
int sched_wake(struct cpu *, struct thread *);
int sched_migrate(struct thread *, struct cpu *dest);
/* CPUの参加状態は運転中に変えない。負荷の概算だけで候補を選び、投入時に再検査する。
 * 供給元の排他下で候補を保持し、排他を解いてからThread、CPU番号順に取得し直す。 */
struct cpu *sched_target(struct scheduler *, const struct thread *);
/* 移動可能なThreadがなければ、そのCPUをtriedに記録して次の供給元を探す。 */
struct cpu *sched_donor(struct scheduler *, const struct cpu *idle, struct affinity tried);
struct thread *sched_candidate(struct cpu *source, const struct cpu *idle);
int sched_steal(struct cpu *source, struct cpu *idle, struct thread *candidate);
#endif
