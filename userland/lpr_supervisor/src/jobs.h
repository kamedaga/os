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
    PROCESS_BASE = 8,
};

struct process;
struct credentials;
void network_forward(bool, const struct credentials *, struct ipc_inbox *);
/* VT の所有権は個々の PTY の最後の close 後も残る。 */
struct vt_attributes {
    unsigned uid, gid, mode;
};
struct jobs {
    struct process *head;
    struct fifo_table *fifos;
    struct unix_table *sockets;
    int set, last_pid;
    struct terminal *terminals;
    struct tty_file *standard_tty;
    struct vt_attributes consoles[LPRS_VT_COUNT];
    uint64_t tty_sequence;
    bool ptmx;
    int *init_task;
    bool has_files;
    bool network;
    bool control;
    int names_fd;
    struct lprs_names *names;
};

int jobs_start(struct jobs *, int set, int task, int requests, bool terminal,
               bool has_files, struct credentials *initial);
void jobs_event(struct jobs *, uint64_t key);
void jobs_wake_unix(struct jobs *, int pid);
void jobs_sync_names(struct jobs *);
