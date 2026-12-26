/* SPDX-License-Identifier: MIT */
#pragma once
#include <stddef.h>
#include <stdint.h>

struct ph_page_request { uint64_t id, offset, cookie; };
int ph_pager_open(void);
int ph_pager_close(int fd);
int ph_pager_receive(int port, struct ph_page_request *request);
int ph_pager_supply(int port, uint64_t id, int ram, uint64_t pfn);
int ph_pager_supply_pages(int port, uint64_t id, int ram,
                          const uint64_t *pfns, size_t count);
int ph_pager_fail(int port, uint64_t id, int error);
int ph_view_create(int port, uint64_t cookie, size_t count, uint64_t rights);
int ph_view_dirty(int port, int fd, size_t count, uint64_t *bits);
int ph_view_discard(int fd, size_t count);
int ph_view_retire(int port, int fd, int force);
