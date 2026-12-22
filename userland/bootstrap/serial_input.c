#include "start.h"

/* 対話試験用の独立した16550。ログ用のCOM1と受信経路を共有しない。
 * 装置の設定権は起動Taskに留め、子にはパイプの読取り端だけを渡す。 */
struct uart { int fd; uint64_t base; };

static int port(const struct uart *u, unsigned reg, int value)
{
    struct pacha_access request = {
        .space = PACHA_PORT_IO, .width = 1, .offset = u->base + reg,
        .write = value >= 0, .value = value >= 0 ? (unsigned)value : 0,
    };
    struct pacha_value result;
    int rc = call(PACHA_SYS_DEVICE, PACHA_DEVICE_ACCESS, u->fd, IN(request), OUT(result));
    if (rc) stop(rc);
    return result.value;
}

static int open_uart(struct uart *u)
{
    struct pacha_cursor cursor = {PACHA_PCI, 0};
    struct pacha_resource device;
    do {
        int rc = call(PACHA_SYS_DEVICE, PACHA_DEVICE_LIST, BUS, IN(cursor), OUT(device));
        if (rc) return rc;
        cursor.cursor = device.next;
        if (device.start != 0x00021b36) continue;
        struct pacha_alloc claim = {{NONE, 0, PACHA_R_CONFIG | PACHA_R_INSPECT}, device.id};
        u->fd = call(PACHA_SYS_DEVICE, PACHA_DEVICE_CLAIM, BUS, IN(claim), EMPTY);
        if (u->fd < 0) return u->fd;
        struct pacha_value index = {0};
        struct pacha_resource bar;
        rc = call(PACHA_SYS_DEVICE, PACHA_DEVICE_INSPECT, u->fd, IN(index), OUT(bar));
        if (rc || bar.kind != PACHA_IO_BAR || bar.bytes < 8) return PACHA_INVALID;
        u->base = bar.start;
        port(u, 3, 3);
        port(u, 1, 0);
        port(u, 2, 7);
        return 0;
    } while (cursor.cursor);
    return PACHA_BAD_FD;
}

int serial_input(int writer, struct pacha_once wait)
{
    struct uart u;
    int rc = open_uart(&u);
    if (rc) {
        LOG_TEXT("PCI serial input unavailable\n");
        return rc;
    }
    LOG_TEXT("PCI serial input ready\n");
    unsigned char bytes[64];
    unsigned used = 0;
    for (;;) {
        while (used < sizeof bytes && (port(&u, 5, -1) & 1))
            bytes[used++] = port(&u, 0, -1);
        if (used) {
            struct pacha_range range = {(uintptr_t)bytes, used};
            struct pacha_list list = {(uintptr_t)&range, 1};
            rc = call(PACHA_SYS_IO, PACHA_IO_WRITE, writer, IN(list), EMPTY);
            if (rc == PACHA_CLOSED) break;
            if (rc < 0 && rc != PACHA_AGAIN) return rc;
            if (rc > 0) {
                used -= rc;
                for (unsigned i = 0; i < used; i++) bytes[i] = bytes[i + rc];
            }
        }
        struct pacha_value clock = {PACHA_MONOTONIC};
        struct pacha_time time;
        rc = call(PACHA_SYS_TIME, PACHA_TIME_READ, NONE, IN(clock), OUT(time));
        if (rc) return rc;
        wait.deadline = time.ns + 2000000;
        rc = call(PACHA_SYS_WAIT, PACHA_WAIT_ONCE, NONE, IN(wait), EMPTY);
        if (rc != PACHA_TIMEOUT && rc != PACHA_AGAIN) break;
    }
    close_fd(u.fd);
    close_fd(writer);
    return rc == PACHA_CLOSED ? 0 : rc;
}
