#pragma once
#include "jobs.h"
#include "../include/lpr_supervisor/unix.h"

int unix_inherit(struct unix_table *, int parent, int child);
int unix_exit(struct unix_table *, int pid);
bool unix_request(struct unix_table **, int pid, const struct file_credentials *, unsigned mask, struct ipc_inbox *);
int unix_named(struct unix_table *, const struct file_credentials *, const struct lprs_path *,
               struct lprs_response *);
