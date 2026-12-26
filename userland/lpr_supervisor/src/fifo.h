#pragma once
#include "jobs.h"

struct fifo_table {
    struct named_pipe *names;
    struct fifo_ref *refs;
    int last_id;
};

int fifo_request(struct fifo_table *, int pid, const struct file_credentials *, unsigned mask,
                 const struct lprs_path *, struct pacha_message *, struct lprs_response *);
int fifo_inherit(struct fifo_table *, int parent, int child);
bool fifo_exit(struct fifo_table *, int pid);
void fifo_path_lengths(const struct fifo_table *, uint64_t lengths[2]);
void fifo_path_bloom(const struct fifo_table *, uint64_t bloom[8]);
