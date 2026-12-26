#include "boot.h"
#include "../../kobox2_owner/handoff.h"
#include "relocate.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

static int wait_ready(const struct capsule_task *root, int ready)
{
    _Alignas(8) struct pacha_watch watches[] = {{root->task, PACHA_EXITED}, {ready, PACHA_READABLE}};
    struct pacha_once wait = {{(uintptr_t)watches, 2}, UINT64_MAX};
    int rc = pacha_sys_wait_once(wait);
    if (rc < 0) return rc;
    uint64_t count = 0;
    struct pacha_range value = {(uintptr_t)&count, sizeof count};
    struct pacha_list list = {(uintptr_t)&value, 1};
    if (pacha_sys_io_read(ready, list) != sizeof count || count != 1) return -EPROTO;
    fprintf(stderr, "[storage_boot] root ready\n");
    return 0;
}

/* imageの所有権を受け取り、ロード後は常駐中もELFの読取り用バッファを残さない。 */
int start_root(unsigned char *image, size_t size, const struct ph_storage_session *mount)
{
    uint64_t bias;
    int prepared = prepare_root_elf(&image, &size, &bias);
    if (prepared) { free(image); return prepared; }
    struct capsule_spec spec = {
        .name = "root", .inherit_affinity = 1, .load_bias = bias, .elf = image, .size = size, .self_rights = PACHA_R_SPAWN,
    };
    struct capsule_task root = CAPSULE_TASK_INIT;
    struct pacha_event_create event = {
        .create = {PACHA_NO_FD, 0, PACHA_R_TRANSFER | PACHA_R_READ | PACHA_R_WAIT | PACHA_R_WRITE},
    };
    int ready = pacha_sys_io_event(event);
    int rc = ready < 0 ? ready : 0;
    for (int fd = 0; !rc && fd <= 2; ++fd)
        rc = capsule_grant(&spec, fd, fd, PACHA_R_TRANSFER | (fd ? PACHA_R_WRITE : PACHA_R_READ | PACHA_R_WAIT));
    if (!rc) rc = capsule_grant(&spec, ready, PACHA_READY_FD, PACHA_R_WRITE);
    if (!rc) rc = capsule_grant(&spec, PACHA_BOOT_MODULE, PACHA_BOOT_MODULE,
                                 PH_BOOTSTRAP_BLOB_RIGHTS | PACHA_R_TRANSFER);
    if (!rc) rc = capsule_grant(&spec, PACHA_BOOT_STORAGE, PACHA_BOOT_STORAGE,
                                 PH_DEVICE_FUNCTION_RIGHTS | PACHA_R_TRANSFER);
    /* 任意の起動装置。既に同じ番号を再利用した内部 FD は渡さない。 */
    const int optional[] = {PACHA_BOOT_NETWORK, PACHA_BOOT_GPU,
                            PACHA_BOOT_KEYBOARD, PACHA_BOOT_MOUSE};
    int granted[sizeof optional / sizeof *optional];
    unsigned count = 0;
    for (unsigned i = 0; !rc && i < sizeof optional / sizeof *optional; ++i) {
        int fd = optional[i];
        struct pacha_fd_info info;
        int status = pacha_sys_fd_inspect(fd, &info);
        if (status == PACHA_BAD_FD || (!status && info.type != PACHA_DEVICE)) continue;
        if (status) {
            rc = status;
            break;
        }
        granted[count++] = fd;
        rc = capsule_grant(&spec, fd, fd, PH_DEVICE_FUNCTION_RIGHTS | PACHA_R_TRANSFER);
    }
    if (!rc) rc = capsule_grant(&spec, PACHA_BOOT_JOB, PACHA_BOOT_JOB, PACHA_BOOT_JOB_RIGHTS);
    if (!rc) rc = capsule_grant(&spec, PACHA_BOOT_FACTORY, PACHA_BOOT_FACTORY, PACHA_BOOT_FACTORY_RIGHTS);
    if (!rc) rc = capsule_grant(&spec, mount->child.task, PH_MOUNT_TASK, PH_MOUNT_RIGHTS | PACHA_R_TRANSFER);
    if (!rc) rc = capsule_grant(&spec, mount->ipc.fd, PH_MOUNT_PORT, PH_IPC_CHANNEL_RIGHTS | PACHA_R_TRANSFER);
    if (!rc) rc = capsule_task_spawn(&spec, &root);
    free(image);
    pacha_sys_fd_close(PACHA_BOOT_MODULE);
    pacha_sys_fd_close(PACHA_BOOT_STORAGE);
    while (count) pacha_sys_fd_close(granted[--count]);
    if (!rc) rc = wait_ready(&root, ready);
    if (ready >= 0) pacha_sys_fd_close(ready);
    if (root.task < 0) return rc;
    if (rc) capsule_task_terminate(&root, 1);
    int result;
    int waited = capsule_task_wait(&root, UINT64_MAX, &result);
    int closed = capsule_task_close(&root);
    if (rc || waited) return rc ? rc : waited;
    return closed ? closed : result;
}
