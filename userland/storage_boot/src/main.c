#include "boot.h"
#include "reader.h"
#include <stdio.h>
#include <stdlib.h>

int main(void)
{
    struct ph_storage_session mount = PH_STORAGE_SESSION_INIT;
    struct ph_vfs reader;
    unsigned char *image = NULL;
    size_t size = 0;
    int rc = ph_volume_start(&mount, &reader, NULL);
    if (!rc) rc = read_root_file(&reader, &image, &size);
    if (!rc) {
        fprintf(stderr, "[storage_boot] loaded /sbin/root.elf (%zu bytes)\n", size);
        rc = start_root(image, size, &mount);
    } else free(image);

    /* root の生存中は管理端を使わない。引渡し前の失敗や root 異常終了の
     * 場合だけ、残っている sandbox に停止を要求する。 */
    struct pacha_task_info info;
    if (mount.child.task >= 0 && !capsule_task_inspect(&mount.child, &info) && info.state == PACHA_FINISHED) {
        /* 引渡し後に再起動した世代の成否は root が判定する。 */
        int closed = capsule_task_close(&mount.child);
        if (!rc) rc = closed;
    }
    int stopped = ph_storage_stop(&mount);
    if (!rc) rc = stopped;
    if (rc) fprintf(stderr, "[storage_boot] root startup failed (%d)\n", rc);
    return rc ? 1 : 0;
}
