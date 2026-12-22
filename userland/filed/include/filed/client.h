#pragma once
#include "wire.h"

struct open_file {
    int fd;
    unsigned char *window;
    size_t window_size;
    uint64_t handle;
};

int file_rebind(struct open_file *, int port);
int file_dup(struct open_file *, struct open_file *);
int file_accept(int, struct file_ticket, struct ipc_inbox *, uint64_t *);
int file_inherit(int, struct file_ticket, struct ipc_inbox *, uint64_t *);
int file_export(struct open_file *, struct ipc_inbox *, uint64_t *handle);
int file_send(struct open_file *, int endpoint);
int file_import(struct ipc_inbox *, struct open_file *);
int file_session(int port, struct open_file *);
int file_register_with(int manager, uint32_t subject, unsigned rights, uint64_t *id);
int file_register_id(int manager, uint32_t subject, uint64_t *id);
int file_register(int manager, uint32_t subject);
int file_openat_mask(int port, uint64_t directory, const char *path, int flags, unsigned mode,
                     unsigned mask, struct open_file *);
int file_openat(int port, uint64_t directory, const char *path, int flags, unsigned mode,
                int executable, struct open_file *);
int file_open(
    int port, const char *path, int flags, unsigned mode, int executable, struct open_file *);
long file_call(struct open_file *, struct file_request, struct file_info *);
long file_read(struct open_file *, void *, size_t, int64_t offset);
int file_memory(struct open_file *, struct file_request, uint64_t *start);
int file_close(struct open_file *);
int file_image(int port, const char *path, unsigned char **image, size_t *length);
