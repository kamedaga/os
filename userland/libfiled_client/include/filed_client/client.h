#include <pacha/abi.h>
/* SPDX-License-Identifier: MIT */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <kobox2/filesystem.h>

int filed_client_sync_root(pacha_fd_t endpoint);

/* One immutable request VMO per control call. Queue sessions use the same raw
 * codec; this helper is also used before a queue can be negotiated. */
int filed_client_call(pacha_fd_t endpoint, const kb2_fs_request_t *request,
                      const void *tail, size_t tail_size,
                      void *output, size_t output_capacity,
                      kb2_fs_response_t *response,
                      const pacha_fd_t *source_fds, size_t source_count,
                      pacha_fd_t *reply_fds, size_t *reply_count);
int filed_client_call_published(pacha_fd_t endpoint, const kb2_fs_request_t *request,
                      const void *tail, size_t tail_size,
                      void *output, size_t output_capacity,
                      kb2_fs_response_t *response,
                      const pacha_fd_t *source_fds, size_t source_count,
                      pacha_fd_t *reply_fds, size_t *reply_count, int *published);
int filedfs_call(pacha_fd_t endpoint, kb2_fs_request_t *request,
                 const char *path, const char *second_path,
                 const void *data, size_t data_size,
                 void *output, size_t output_capacity,
                 kb2_fs_response_t *response,
                 const pacha_fd_t *source_fds, size_t source_count,
                 pacha_fd_t *reply_fds, size_t *reply_count);
