#pragma once
#include <stdbool.h>
#include "filed/runtime.h"
#include "filed/wire.h"

/* 実行用のハンドルは管理端からのみ発行し、一般の名前空間に渡さない。 */
struct filed_file {
    uint64_t handle, lane;
    struct exec_source *source;
    unsigned char *window;
    size_t window_size;
    bool opened, executable, readable, writable;
};

int filed_policy_query(filed_runtime_t *, unsigned char *, unsigned);
int filed_attach(filed_runtime_t *, struct filed_file *, struct ipc_inbox *);
int filed_detach(filed_runtime_t *, struct filed_file *);
int filed_shared(filed_runtime_t *, struct filed_file *, struct file_request, struct ipc_inbox *);
int filed_snapshot(filed_runtime_t *, struct filed_file *, struct file_request, struct ipc_inbox *);
int filed_exec_bundle(filed_runtime_t *, const struct file_inline_open *, struct ipc_inbox *);
int filed_exchange(filed_runtime_t *, struct filed_file *, size_t);
int filed_open_path(filed_runtime_t *, struct filed_file *, struct file_request, const char *);
int filed_file_close(filed_runtime_t *, struct filed_file *);
int64_t
filed_file_request(filed_runtime_t *, struct filed_file *, struct file_request, struct file_info *);
