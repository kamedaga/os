#pragma once
#include "../include/lpr_supervisor/session.h"
#include <pacha/channel.h>
#include <stdbool.h>

/* ひとつのSupervisorがひとつのPID空間を所有する。cookieの下位1bitは終了通知。 */
enum { TERMINAL_EVENT = 4, PROCESS_BASE = 8 };
struct process;
struct jobs {
    struct process *head;
    struct fifo_table *fifos;
    struct unix_table *sockets;
    int set, last_pid, terminal, foreground;
};

int jobs_start(struct jobs *, int set, int task, int requests, bool terminal);
void jobs_event(struct jobs *, uint64_t key);
