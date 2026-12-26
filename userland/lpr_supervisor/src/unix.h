#pragma once
#include "jobs.h"
#include "../include/lpr_supervisor/unix.h"

int unix_inherit(struct unix_table *, int parent, int child);
int unix_exit(struct unix_table *, int pid);
void unix_exit_wake(struct jobs *, int pid);
void unix_request(struct jobs *, int pid, const struct file_credentials *, unsigned mask, struct ipc_inbox *);
int unix_named(struct unix_table *, const struct file_credentials *, const struct lprs_path *,
               struct lprs_response *);
void unix_path_lengths(const struct unix_table *, uint64_t lengths[2]);
void unix_path_bloom(const struct unix_table *, uint64_t bloom[8]);
