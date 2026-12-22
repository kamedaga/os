#pragma once
#include "jobs.h"

struct file_credentials initial_credentials(const struct lprs_start *);
int file_connection(const struct file_credentials *);
void change_credentials(struct file_credentials *, struct ipc_inbox *);
bool can_signal(const struct file_credentials *, const struct file_credentials *);
bool can_open(const struct file_credentials *, unsigned uid, unsigned gid, int mode, int flags);
