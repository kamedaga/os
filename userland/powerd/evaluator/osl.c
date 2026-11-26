/* SPDX-License-Identifier: GPL-2.0-only */
#include <acpi/acpi.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

/* One synchronous evaluator in the trusted owner. No device event worker
 * or AML Notify is dispatched. A contended wait cannot make progress here. */
struct semaphore { unsigned count, max; };
acpi_status acpi_os_create_semaphore(u32 max, u32 initial, acpi_semaphore *out)
{
    struct semaphore *sem = malloc(sizeof(*sem));
    if (!sem) return AE_NO_MEMORY;
    *sem = (struct semaphore){initial, max};
    *out = sem;
    return AE_OK;
}
acpi_status acpi_os_delete_semaphore(acpi_semaphore sem) { free(sem); return AE_OK; }
acpi_status acpi_os_wait_semaphore(acpi_semaphore handle, u32 units, u16 timeout)
{
    struct semaphore *sem = handle;
    if (!sem || units > sem->count) return AE_TIME;
    sem->count -= units;
    return AE_OK;
}
acpi_status acpi_os_signal_semaphore(acpi_semaphore handle, u32 units)
{
    struct semaphore *sem = handle;
    if (!sem || units > sem->max - sem->count) return AE_LIMIT;
    sem->count += units;
    return AE_OK;
}
acpi_status acpi_os_create_lock(acpi_spinlock *out) { return acpi_os_create_semaphore(1, 1, out); }
void acpi_os_delete_lock(acpi_spinlock lock) { acpi_os_delete_semaphore(lock); }
acpi_cpu_flags acpi_os_acquire_lock(acpi_spinlock lock)
{
    if (ACPI_FAILURE(acpi_os_wait_semaphore(lock, 1, 0))) abort();
    return 0;
}
void acpi_os_release_lock(acpi_spinlock lock, acpi_cpu_flags flags)
{
    if (ACPI_FAILURE(acpi_os_signal_semaphore(lock, 1))) abort();
}

acpi_status acpi_os_initialize(void) { return AE_OK; }
acpi_status acpi_os_terminate(void) { return AE_OK; }
void *acpi_os_allocate(acpi_size bytes) { return malloc(bytes); }
void acpi_os_free(void *p) { free(p); }
acpi_thread_id acpi_os_get_thread_id(void) { return 1; }
void acpi_os_wait_events_complete(void) {}
acpi_status acpi_os_execute(acpi_execute_type type, acpi_osd_exec_callback fn, void *ctx) { return AE_SUPPORT; }
void power_namespace_log(const char *text);
void acpi_os_vprintf(const char *format, va_list ap)
{
    char text[256];
    int n = vsnprintf(text, sizeof(text), format, ap);
    if (n > 0) {
        fputs(text, stderr);
        power_namespace_log(text);
    }
}
void acpi_os_printf(const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    acpi_os_vprintf(format, ap);
    va_end(ap);
}
u64 acpi_os_get_timer(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) abort();
    return (u64)t.tv_sec * 10000000 + t.tv_nsec / 100;
}
void acpi_os_sleep(u64 ms)
{
    struct timespec t = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000};
    nanosleep(&t, NULL);
}
void acpi_os_stall(u32 us)
{
    struct timespec t = {.tv_sec = us / 1000000, .tv_nsec = (us % 1000000) * 1000};
    nanosleep(&t, NULL);
}
acpi_status acpi_os_predefined_override(const struct acpi_predefined_names *name, acpi_string *out)
{ *out = NULL; return AE_OK; }
acpi_status acpi_os_table_override(struct acpi_table_header *table, struct acpi_table_header **out)
{ *out = NULL; return AE_OK; }
acpi_status acpi_os_physical_table_override(struct acpi_table_header *table, acpi_physical_address *out, u32 *bytes)
{ *out = 0; *bytes = 0; return AE_OK; }
acpi_status acpi_os_write_pci_configuration(struct acpi_pci_id *id, u32 reg, u64 v, u32 width) { return AE_ACCESS; }
acpi_status acpi_os_read_memory(acpi_physical_address addr, u64 *v, u32 width) { return AE_ACCESS; }
acpi_status acpi_os_write_memory(acpi_physical_address addr, u64 v, u32 width) { return AE_ACCESS; }
acpi_status acpi_os_read_port(acpi_io_address addr, u32 *v, u32 width) { return AE_ACCESS; }
acpi_status acpi_os_write_port(acpi_io_address addr, u32 v, u32 width) { return AE_ACCESS; }
acpi_status acpi_os_signal(u32 function, void *info) { return AE_SUPPORT; }
