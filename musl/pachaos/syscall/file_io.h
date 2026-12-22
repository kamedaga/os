#pragma once
#include "../../../userland/filed/include/filed/client.h"
#include <kobox2/filesystem.h>

extern int __pacha_files_port;
long __pacha_exchange(kb2_fs_request_t request, const void *payload, size_t bytes, void *output,
                      size_t capacity);
long __pacha_file_map(struct open_file *, long, size_t, int, int, long);
long __pacha_sync(uintptr_t, size_t, int);
long __pacha_vm_remove(struct pacha_range, struct pacha_mapping *);
