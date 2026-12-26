#include "driver.h"
#include <errno.h>
#include <kobox2/sha256.h>
#include <pacha/channel.h>
#include <pacha/invoke.h>
#include <pachaos/start.h>
#include <string.h>

static struct ph_storage_session driver = PH_STORAGE_SESSION_INIT;
struct kobox_net_call *backend;
int driver_events = -1;
static uint64_t sequence;

static int exchange(struct ph_ipc_packet *request)
{
    struct ph_ipc *ipc = &driver.ipc;
    request->generation = ipc->generation;
    request->correlation = ++sequence;
    int error = ph_ipc_send(ipc, request);
    if (error) {
        return error;
    }

    struct ph_ipc_packet reply = {0};
    error = ph_ipc_receive_wait(ipc, ipc->generation, &reply, PACHA_FOREVER);
    if (error) {
        return error;
    }
    if (reply.fd_count || reply.operation != request->operation ||
        reply.correlation != request->correlation) {
        ph_ipc_packet_release(&reply);
        return -EPROTO;
    }
    return (int)reply.value;
}

int driver_request(void)
{
    struct ph_ipc_packet request = {.operation = PH_NET_REQUEST};
    return exchange(&request);
}

int driver_command(int operation, int socket, int space)
{
    memset(backend, 0, sizeof *backend);
    backend->message.operation = operation;
    backend->socket = socket;
    backend->space = space;
    return driver_request();
}

static int attach(int memory, const void *policy, size_t size)
{
    const unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
    struct pacha_mapping map = {
        .address = 0x60000000, .bytes = PH_NET_BYTES, .source = memory,
        .placement = PACHA_HINT, .protection = rw, .ceiling = rw,
    };
    struct pacha_list list = {(uintptr_t)&map, 1};
    struct pacha_value address;
    if (pacha_sys_memory_map(PACHA_LIBC_SELF, list, &address, 1)) {
        return -ENOMEM;
    }
    backend = (void *)address.value;

    struct pacha_pair pair;
    int error = ipc_pair(1, PACHA_R_RECV | PACHA_R_WAIT,
                         PACHA_R_SEND | PACHA_R_TRANSFER, &pair);
    if (error) {
        return error;
    }
    driver_events = pair.first;

    /* 最初の要求で認可を有効にしてから、ソケットを公開する。 */
    memcpy(backend->message.data, policy, size);
    backend->message.length = size;
    backend->message.operation = KN_POLICY;
    struct ph_ipc_packet request = {
        .operation = PH_NET_ATTACH,
        .value = PH_NET_BYTES,
        .fd_count = 2,
        .fds = {{memory, PACHA_R_READ | PACHA_R_WRITE}, {pair.second, PACHA_R_SEND}},
    };
    error = exchange(&request);
    pacha_sys_fd_close(pair.second);
    return error;
}

static int connect_driver(const struct ph_bootfs *archive)
{
    const unsigned char *policy;
    size_t size;
    int error = ph_bootfs_find(archive, "/srv/kobox2/network/policy", &policy, &size);
    if (error) {
        return error;
    }
    if (!size || size > sizeof backend->message.data) {
        return -E2BIG;
    }

    uint64_t rights = PACHA_R_READ | PACHA_R_WRITE | PACHA_R_TRANSFER;
    struct pacha_alloc alloc = {{PACHA_NO_FD, 0, rights}, PH_NET_BYTES};
    int memory = pacha_sys_memory_create(alloc);
    if (memory < 0) {
        return -ENOMEM;
    }
    error = attach(memory, policy, size);
    pacha_sys_fd_close(memory);
    return error;
}

static int load_firmware(const struct ph_bootfs *archive, struct ph_storage_package *package,
                         struct ph_sandbox_config *config)
{
    size_t size;
    int error = ph_bootfs_find(archive, "/srv/kobox2/wifi/firmware.bundle",
                               &package->firmware, &size);
    if (error) {
        return error;
    }
    config->ram_bytes = 384ul << 20;
    config->firmware_address = PH_SANDBOX_FIRMWARE_ADDRESS;
    config->firmware_size = size;
    kb2_sha256(package->firmware, size, config->firmware_sha256);
    return 0;
}

static int launch(const struct ph_bootfs *archive)
{
    struct pacha_resource device;
    struct pacha_value query = {PACHA_DMA_INFO};
    int error = pacha_sys_device_inspect(PACHA_BOOT_NETWORK, query, &device);
    if (error) {
        return error;
    }
    if (device.kind != PACHA_DMA_WINDOW || !device.bytes) {
        return -ENODEV;
    }

    struct pacha_access config_read = {.space = PACHA_PCI_CONFIG, .offset = 8, .width = 4};
    uint64_t class_revision;
    error = pacha_invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_ACCESS, PACHA_BOOT_NETWORK,
                         &config_read, sizeof config_read, &class_revision, sizeof class_revision);
    if (error) {
        return error;
    }

    int wireless = (class_revision >> 8) == 0x028000;
    const char *path = wireless ? "/srv/kobox2/wifi" : "/srv/kobox2/network";
    struct ph_storage_package package = {0};
    error = ph_package_open_at(&package, archive, path, 0);
    if (!error) {
        error = ph_storage_grant(&package, 1, PACHA_BOOT_NETWORK);
    }

    if (!error) {
        struct ph_sandbox_config config = {
            .size = sizeof config,
            .identity = package.identity,
            .artifact_count = package.artifact_count,
            .resource_count = 1,
            .device = {
                .generation = package.identity.generation,
                .object_id = 1,
                .slot_id = 1,
                .node_id = 1,
                .native_device = device.id,
            },
        };
        if (wireless) {
            error = load_firmware(archive, &package, &config);
        }
        if (!error) {
            error = ph_driver_start(&driver, &package, &config, "network");
        }
    }

    int closed = ph_storage_package_close(&package);
    return error ? error : closed;
}

int driver_open(void)
{
    struct ph_bootfs archive = {0};
    int error = ph_bootfs_open(&archive, PACHA_BOOT_MODULE, 0);
    if (error) {
        return error;
    }
    error = launch(&archive);
    if (!error) {
        error = connect_driver(&archive);
    }
    int closed = ph_bootfs_close(&archive);
    return error ? error : closed;
}

int driver_close(void)
{
    int error = ph_storage_stop(&driver);
    if (driver_events >= 0) {
        pacha_sys_fd_close(driver_events);
    }
    if (backend) {
        struct pacha_range map = {(uintptr_t)backend, PH_NET_BYTES};
        pacha_sys_memory_unmap(PACHA_LIBC_SELF, map);
    }
    return error;
}
