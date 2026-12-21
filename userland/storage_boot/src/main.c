#include "boot.h"
#include "reader.h"
#include <stdio.h>
#include <stdlib.h>

static int load(unsigned char **image, size_t *size)
{
    struct ph_storage_session session = PH_STORAGE_SESSION_INIT;
    struct ph_vfs reader;
    int rc = ph_volume_start(&session, &reader, NULL);
    if (!rc) rc = read_root_file(&reader, image, size);
    /* 実行用ハンドルを閉じ、アンマウントとDMA解除が完了してから装置をrootへ渡す。 */
    int stopped = ph_storage_stop(&session);
    return rc ? rc : stopped;
}

int main(void)
{
    unsigned char *image = NULL;
    size_t size = 0;
    int rc = load(&image, &size);
    if (!rc) {
        fprintf(stderr, "[storage_boot] loaded /sbin/root.elf (%zu bytes)\n", size);
        rc = start_root(image, size);
    } else free(image);
    if (rc) fprintf(stderr, "[storage_boot] root startup failed (%d)\n", rc);
    return rc ? 1 : 0;
}
