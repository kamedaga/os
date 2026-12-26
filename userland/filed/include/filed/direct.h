#pragma once
#include "client.h"
#include "../../../kobox2_owner/storage_queue.h"

struct file_binding {
    struct ph_fs_channel_config config;
    uint64_t client, credential;
};

/* channel が自身の領域を参照するので、接続後は構造体を移動しない。 */
struct file_direct {
    struct open_file session;
    struct file_binding binding;
    struct ph_storage_queue queue;
    int bell;
};

int file_direct_open(int port, struct file_direct *);
int file_direct_close(struct file_direct *);
int file_direct_call(struct file_direct *, const void *, size_t, void *, size_t, size_t *);
int file_direct_call_split(struct file_direct *, const void *, size_t, kb2_fs_response_t *,
                           void *, size_t, size_t *);

/* 一つの write で受け付けるファイル用。キューに収まらない入力を分割しない。 */
long file_write_once(int port, uint64_t handle, const void *data, size_t length);
