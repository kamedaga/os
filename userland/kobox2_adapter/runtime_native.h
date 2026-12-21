/* SPDX-License-Identifier: MIT */
#ifndef PACHA_KOBOX_RUNTIME_NATIVE_H
#define PACHA_KOBOX_RUNTIME_NATIVE_H

#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>

void ph_console_write(const void *bytes, size_t length);
_Noreturn void ph_exit(int code);
int ph_allocate_private(size_t bytes, void **base);
int ph_unmap(void *base, size_t bytes);
int ph_wait_word(atomic_uint *word, unsigned expected);
int ph_wake_all(atomic_uint *word);

int ph_guard_page(void *base);
int ph_set_tls(uintptr_t fs, uintptr_t gs);
int ph_new_thread(uintptr_t entry, uintptr_t stack, uintptr_t fs);
int ph_start_thread(int fd);
int ph_join_thread(int fd);
_Noreturn void ph_exit_thread(void);
void ph_yield_thread(void);
int ph_wait_until(atomic_uint *word, unsigned expected, uint64_t deadline);
struct ph_clock_scale { uint64_t origin, ticks_per_ms; };
int ph_clock_scale(struct ph_clock_scale *scale);
int ph_read_clock(uint64_t id, uint64_t *ns);
#endif
