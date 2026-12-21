/* SPDX-License-Identifier: MIT */
#include "../../kobox2_owner/storage_session.h"
#include "../../storage_boot/src/reader.h"
#include "../../../musl/pachaos/include/pachaos/start.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "Launch failed at line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static int control(void *queue, const void *wire, size_t n, kb2_fs_response_t *reply,
                   void *data, size_t capacity, size_t *used)
{
    return ph_storage_queue_call(queue, wire, n, reply, data, capacity, used);
}

/* FDの種別・権限・個数は正しく、内容だけが不正なパッケージを作る。 */
static int malformed(struct ph_storage_package *pkg, const struct ph_bootfs *archive)
{
    int rc = ph_bootfs_find(archive, "/srv/kobox2/ramfs/sandbox.elf", &pkg->sandbox, &pkg->sandbox_size);
    if (rc) return rc;
    pkg->ram_root = 1;
    pkg->identity.generation = 7;
    pkg->artifact_count = 2;
    pkg->items = calloc(4, sizeof *pkg->items);
    if (!pkg->items) return -ENOMEM;
    for (unsigned i = 0; i < 4; ++i) pkg->items[i].capability.fd = PH_IPC_NO_FD;
    for (unsigned i = 0; i < 4; ++i) {
        struct pacha_alloc alloc = {{PACHA_NO_FD, 0, PH_BOOTSTRAP_BLOB_RIGHTS | PACHA_R_TRANSFER}, 4096};
        int fd = pacha_sys_memory_create(alloc);
        if (fd < 0) return fd;
        pkg->items[i] = (struct ph_bootstrap_item){{fd, PH_BOOTSTRAP_BLOB_RIGHTS}, 4096};
    }
    return 0;
}

int main(void)
{
    struct ph_bootfs archive = {0};
    struct pacha_fd_info module;
    CHECK(!pacha_sys_fd_inspect(PACHA_BOOT_MODULE, &module));
    CHECK(module.type == PACHA_MEMORY && module.rights == (PACHA_R_READ | PACHA_R_INSPECT));
    CHECK(!ph_bootfs_open(&archive, PACHA_BOOT_MODULE, 0));
    CHECK(!pacha_sys_fd_close(PACHA_BOOT_MODULE));
    for (size_t i = archive.size; i < archive.mapped_size; ++i) CHECK(!archive.image[i]);
    struct pacha_value query = {0};
    struct pacha_table_info before, after;
    CHECK(!pacha_sys_fd_table(query, &before));
    struct ph_storage_package package = {0};
    const unsigned char *manifest;
    size_t length;
    int valid = !ph_bootfs_find(&archive, "/srv/kobox2/ramfs/manifest.bin", &manifest, &length);
    if (valid) {
        CHECK(!ph_storage_package_open(&package, &archive, 1));
        CHECK(!ph_storage_grant(&package, 7, -1));
    } else CHECK(!malformed(&package, &archive));
    struct ph_sandbox_config config = {
        .size = sizeof config, .identity = package.identity, .artifact_count = package.artifact_count,
        .fs_channel_id = 1, .fs_owner_channel_id = 2, .fs_root_kind = PH_FS_ROOT_TMPFS,
        .ram_bytes = 384ul << 20, .fs_arena_bytes = 32768, .fs_queue_size = 64,
    };
    struct ph_storage_session session = PH_STORAGE_SESSION_INIT;
    int rc = ph_storage_start(&session, &package, &config);
    CHECK(!ph_storage_package_close(&package));
    CHECK(!ph_bootfs_close(&archive));
    if (valid && !rc) {
        struct ph_vfs reader = {.context = &session.queue, .generation = 7,
                                     .arena = config.fs_arena_bytes, .call = control};
        unsigned char *image = NULL;
        size_t bytes = 0;
        rc = read_root_file(&reader, &image, &bytes);
        CHECK(!image && !bytes);
    }
    int stopped = ph_storage_stop(&session);
    CHECK(valid ? rc == -ENOENT && !stopped : rc == -EBADMSG && stopped == -EIO);
    CHECK(!pacha_sys_fd_table(query, &after) && before.capacity - before.free == after.capacity - after.free);
    puts(valid ? "Kobox2 storage online" : "Kobox2 rejection passed");
    return 0;
}
