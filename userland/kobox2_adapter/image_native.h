/* SPDX-License-Identifier: MIT */
#ifndef PACHA_KOBOX_IMAGE_NATIVE_H
#define PACHA_KOBOX_IMAGE_NATIVE_H
#include <stddef.h>
#include <stdint.h>

long ph_map_queue(int fd, size_t bytes);
size_t ph_machine_ram(void);
int ph_ram_create(size_t size);
long ph_window_reserve(uintptr_t requested, size_t size);
long ph_window_reset(uintptr_t address, size_t size);
long ph_map_ram(int fd, uintptr_t address, uint64_t offset, size_t size, unsigned access);
int ph_map_pages(int fd, uintptr_t address, const uint64_t *indices, size_t count, unsigned access);
int ph_set_access(uintptr_t address, size_t size, unsigned access);
int ph_drop_ram(int fd, uint64_t offset, uint64_t size);
#endif
