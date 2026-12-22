#pragma once
#include "../include/lpr_supervisor/session.h"
#include <pacha/channel.h>
#include <stdbool.h>

/* PID 1 の終了はセッションが回収する。一般プロセスは cookie の下位 1 bit で
 * 要求端と終了通知を区別する。 */
enum notification {
    INIT_READY = 1,
    INIT_EXIT,
    WORKLOAD_EXIT,
    TERMINAL_EVENT,
    PROCESS_BASE = 8,
};

struct process;
struct credentials;
struct jobs {
    struct process *head;
    struct fifo_table *fifos;
    struct unix_table *sockets;
    int set, last_pid, terminal, foreground;
    int terminal_sid;
    unsigned terminal_uid, terminal_gid, terminal_mode;
    char terminal_label[FILE_CONTEXT_BYTES];
    int *init_task;
    bool has_files, control;
};

int jobs_start(struct jobs *, int set, int task, int requests, bool terminal,
               bool has_files, struct credentials *initial);
void jobs_event(struct jobs *, uint64_t key);
