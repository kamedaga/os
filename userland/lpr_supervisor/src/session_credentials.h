#pragma once
#include "jobs.h"
#include "../include/lpr_supervisor/capabilities.h"

/* Supervisor のイベントループだけが参照数を操作する。
 * 共有後は元の写像を変更せず、スレッドごとに参照を取り替える。 */
struct credentials {
    unsigned refs;
    int memory;
    uint64_t registration;
    struct file_credentials *ids;
};

struct credentials *allocate_credentials(unsigned count);
struct credentials *initial_credentials(const struct lprs_start *);
struct credentials *retain_credentials(struct credentials *);
void release_credentials(struct credentials *);
int file_connection(struct credentials *);
void query_credentials(const struct credentials *, struct ipc_inbox *);
void change_credentials(struct credentials **, unsigned *mask, bool has_files, bool threaded,
                        struct ipc_inbox *);
bool in_group(const struct file_credentials *, unsigned gid);
bool can_signal(const struct file_credentials *, const struct file_credentials *);
bool can_open(const struct file_credentials *, unsigned uid, unsigned gid, int mode,
              int flags);

bool may_use_capability(const struct file_credentials *, unsigned cap);
int set_capabilities(struct file_credentials *, uint64_t effective, uint64_t permitted,
                     uint64_t inheritable);
int capability_control(struct file_credentials *, const uint64_t args[5]);
void capabilities_after_uid(struct linux_caps *, struct file_ids, struct file_ids,
                            bool fs_only);
void credentials_after_exec(struct file_credentials *);
