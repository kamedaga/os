#include "local.h"
#include <string.h>

extern const int local_instance;
extern const unsigned char local_image[], local_end[];

static int image_fd;
static const void *image;

const struct local_info *local_info(void)
{
    return local_instance ? (const struct local_info *)LOCAL_INFO : NULL;
}

/* 子を起動するためのELFは全階層で同じメモリを参照する。
 * 書き込み用のマッピングは最上位での初期化時だけ作る。 */
int local_prepare(void)
{
    const struct local_info *here = local_info();
    size_t size = here ? here->image_size : (size_t)(local_end - local_image);
    size_t bytes = (size + 4095) & ~(size_t)4095;
    if (!here) {
        if (!size) return 0;
        struct pacha_alloc create = {{-1, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_TRANSFER}, bytes};
        image_fd = pacha_sys_memory_create(create);
        if (image_fd < 0) return image_fd;
        image = local_image;
    } else image_fd = IMAGE_FD;

    unsigned rights = here ? PACHA_VM_READ : PACHA_VM_READ | PACHA_VM_WRITE;
    struct pacha_mapping map = {
        .address = 0x54000000, .bytes = bytes, .placement = PACHA_HINT,
        .source = image_fd, .protection = rights, .ceiling = rights,
    };
    struct pacha_value addr;
    int rc = pacha_sys_memory_map(PACHA_LIBC_SELF, (struct pacha_list){(uintptr_t)&map, 1}, &addr, 1);
    if (rc) return rc;
    if (here) image = (const void *)addr.value;
    else {
        memcpy((void *)addr.value, local_image, size);
        rc = pacha_sys_memory_unmap(PACHA_LIBC_SELF, (struct pacha_range){addr.value, bytes});
    }
    return rc;
}

int local_start(struct local_manager *local, struct session *s, int files, int terminal)
{
    const struct local_info *here = local_info();
    struct local_info info = {
        .image_size = here ? here->image_size : (size_t)(local_end - local_image),
        .files = files >= 0, .terminal = terminal >= 0,
        .network = s->network >= 0,
    };
    strcpy(info.name, s->profile->name);
    struct capsule_blob blob = {LOCAL_INFO, &info, sizeof info};
    const struct capsule_placement *place = &s->workload.placement;
    struct capsule_spec spec = {
        .name = "sessiond", .elf = image, .size = info.image_size, .inherit_affinity = 1,
        .self_rights = PACHA_R_SPAWN, .placement = place, .blobs = &blob, .blob_count = 1,
    };
    int rc = capsule_grant(&spec, place->job, SESSIONS_JOB, SESSIONS_JOB_RIGHTS);
    if (!rc) rc = capsule_grant(&spec, place->factory, SESSIONS_POOL, PACHA_R_DELEGATE | PACHA_R_INSPECT);
    if (!rc) rc = capsule_grant(&spec, image_fd, IMAGE_FD, PACHA_R_READ | PACHA_R_TRANSFER);
    for (int fd = 1; !rc && fd <= 2; ++fd)
        rc = capsule_grant(&spec, fd, fd, PACHA_R_WRITE | PACHA_R_TRANSFER);
    /* 子のファイル構成にかかわらず、監督側の照会経路を維持する。 */
    if (!rc) {
        rc = capsule_grant(&spec, POLICY_GRANT, POLICY_GRANT, PACHA_R_CALL | PACHA_R_TRANSFER);
    }
    if (!rc && info.files) rc = capsule_grant(&spec, files, FILES_GRANT, PACHA_R_CALL | PACHA_R_TRANSFER);
    if (!rc && info.terminal) rc = capsule_grant(&spec, terminal, PTMX_GRANT, PACHA_R_CALL | PACHA_R_TRANSFER);
    if (!rc && info.network) {
        rc = capsule_grant(&spec, s->network, NETWORK_GRANT, PACHA_R_CALL | PACHA_R_TRANSFER);
    }
    if (!rc && info.network) {
        rc = capsule_grant(&spec, network_creator, NETWORK_CREATOR,
                           PACHA_R_CALL | PACHA_R_TRANSFER);
    }
    struct capsule_port ports[] = {
        {SESSIONS_CONTROL, 32, PACHA_R_SEND | PACHA_R_TRANSFER, PACHA_R_RECV | PACHA_R_WAIT},
        {QUERY_PORT, 4, PACHA_R_CALL | PACHA_R_TRANSFER, PACHA_R_RECV | PACHA_R_WAIT},
    };
    int clients[2];
    if (!rc) rc = capsule_service_start(&local->service, &spec, ports, clients, 2);
    if (rc) return rc;
    local->control = clients[0];
    local->query = clients[1];
    uint64_t key = s->id << COOKIE_BITS;
    return capsule_service_watch(events, &local->service, key | LOCAL_READY, key | LOCAL_EXIT);
}

void local_close(struct local_manager *local)
{
    capsule_service_close(&local->service);
    if (local->control >= 0) pacha_sys_fd_close(local->control);
    if (local->query >= 0) pacha_sys_fd_close(local->query);
}
