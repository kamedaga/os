#pragma once
#include "plan.h"
#include <pacha/channel.h>
#include <pachaos/start.h>
#include <string.h>

/* 管理要求を送る端点と、一回の完了通知を返す端点。 */
#define CAP_RESULT_GRANT (PACHA_R_WRITE | PACHA_R_TRANSFER)
#define CAP_SEND_GRANT (PACHA_R_SEND | PACHA_R_TRANSFER)
#define CAP_BUFFER_RIGHTS (PACHA_R_READ | PACHA_R_WRITE)
#define CAP_BUFFER_GRANT (CAP_BUFFER_RIGHTS | PACHA_R_TRANSFER)

static inline void *cap_map(int fd, size_t bytes)
{
    if (bytes < sizeof(struct cap_plan) || bytes > CAP_MAX_BYTES || bytes % 4096) return NULL;
    struct pacha_mapping m = {
        .address = 0x60000000, .bytes = bytes, .placement = PACHA_HINT, .source = fd,
        .protection = PACHA_VM_READ | PACHA_VM_WRITE, .ceiling = PACHA_VM_READ | PACHA_VM_WRITE,
    };
    struct pacha_value addr;
    if (pacha_sys_memory_map(PACHA_LIBC_SELF, (struct pacha_list){(uintptr_t)&m, 1}, &addr, 1))
        return NULL;
    return (void *)addr.value;
}

static inline void cap_unmap(void *p, size_t bytes)
{
    pacha_sys_memory_unmap(PACHA_LIBC_SELF, (struct pacha_range){(uintptr_t)p, bytes});
}
