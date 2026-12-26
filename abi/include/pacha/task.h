#ifndef PACHA_ABI_TASK_H
#define PACHA_ABI_TASK_H
#include "base.h"

enum pacha_control_kind { PACHA_STOP = 1, PACHA_RESUME, PACHA_TERMINATE };
enum pacha_clock { PACHA_MONOTONIC, PACHA_REALTIME, PACHA_THREAD_CLOCK, PACHA_TASK_CLOCK };
enum pacha_schedule_field { PACHA_AFFINITY = 1, PACHA_WEIGHT = 2 };
enum pacha_task_state { PACHA_DRAFT, PACHA_LIVE, PACHA_EXITING, PACHA_FINISHED };
struct pacha_control { uint32_t action; int32_t reason; };
struct pacha_reason { int32_t reason; uint32_t reserved; };
struct pacha_task_info { uint32_t state; int32_t result; uint64_t user_ns, kernel_ns; };
struct pacha_ids { uint64_t task, thread; };
struct pacha_initial_fd { int32_t source; uint32_t dest; uint64_t rights; };
struct pacha_new_task {
    struct pacha_create create;
    int32_t job; /* −1 は呼出元の所属を継承する。 */
    uint32_t reserved;
    struct pacha_list initial;
};
struct pacha_context {
    uint64_t rip, rsp, rflags, fs, gs, rax, rbx, rcx, rdx, rdi, rsi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
};
struct pacha_replace { int32_t image; uint32_t reserved; struct pacha_context context; };
struct pacha_context_io { uint32_t write, reserved; struct pacha_context context; };
/* ENTER は鍵0のデータアクセスを禁止して context へ移る。次の SYSCALL は
 * native 操作を行わず、登録時の GS と鍵を復元し handler へ戻る。
 * RCX/R11 は SYSCALL の復帰先とフラグ。RSP と FS は実行側の値。 */
struct pacha_domain { uint64_t handler; struct pacha_context context; };
struct pacha_tls { uint64_t fs, gs; };
/* thread.signal_defer は自スレッドの指定した待機中だけ非同期信号を保留する。
 * 0で既定の取消動作に戻す。終了要求・期限・同期例外には影響しない。 */
enum pacha_signal_defer { PACHA_DEFER_IPC = 1, PACHA_DEFER_WAIT = 2 };
struct pacha_signal { uint64_t number, value; };
/* 登録時はhandlerと代替スタック上端restoreを指定する。handlerが0で
 * restoreが非ゼロなら、配送時にRDIで受け取ったフレームから復帰する。 */
struct pacha_signal_state { uint64_t mask, handler, restore; };
struct pacha_signal_frame {
    uint64_t generation;
    struct pacha_signal signal;
    uint64_t vector, address, error;
    struct pacha_context context;
};
/* CPU集合は64ビット語の列。先頭語の最下位ビットがCPU 0。 */
struct pacha_new_thread {
    struct pacha_create create;
    uint64_t entry, stack;
    struct pacha_list affinity;
};
struct pacha_sched_set { uint32_t fields, weight; struct pacha_list affinity; };
/* 出力の直後にwords個の64ビット語を続ける。 */
struct pacha_sched_info { uint32_t base, effective; uint64_t words; };
struct pacha_time { uint64_t ns, resolution; };
struct pacha_timer { uint64_t first, period; };

struct pacha_futex_wait { uint64_t address, deadline; uint32_t expected, reserved; };
struct pacha_wake { uint64_t address; uint32_t limit, reserved; };
struct pacha_exchange { struct pacha_wake wake; struct pacha_futex_wait wait; };
struct pacha_requeue { uint64_t from, to; uint32_t expected, wake, move, reserved; };
struct pacha_update { uint64_t address; uint32_t expected, value, limit, reserved; };
struct pacha_pi { uint64_t address, deadline; uint32_t owner, release; };
#endif
