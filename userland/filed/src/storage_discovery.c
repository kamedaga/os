#include "storage_discovery.h"
#include "filed/storage.h"
#include <pacha/native.h>
#include <pachaos/start.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>

/* ストレージの起動時にデバイス FD が移るため、公開する値だけ先に読む。 */
static int config_word(unsigned offset, uint32_t *out)
{
    struct pacha_access access = {.space = PACHA_PCI_CONFIG, .offset = offset, .width = 4};
    struct pacha_value word;
    int rc = pacha_sys_device_access(PACHA_BOOT_STORAGE, access, &word);
    if (!rc) *out = word.value;
    return rc;
}

int storage_identify(struct storage_pci *pci)
{
    struct pacha_resource resource;
    int rc = pacha_sys_device_inspect(PACHA_BOOT_STORAGE,
                                       (struct pacha_value){PACHA_DMA_INFO}, &resource);
    if (rc) return rc;
    pci->address = resource.id;
    rc = config_word(0, &pci->identity);
    if (!rc) rc = config_word(8, &pci->class_revision);
    return rc;
}

static int directory(filed_runtime_t *rt, const char *path)
{
    size_t n = strlen(path) + 1;
    kb2_fs_request_t req = {.opcode = KB2_FILESYSTEM_OP_MKDIRAT, .mode = 0755,
                            .path = {KB2_FILESYSTEM_REQUEST_SIZE, n}};
    kb2_fs_response_t reply;
    int rc = filed_storage_request(rt, &req, path, n, &reply, NULL, 0);
    return rc == -EEXIST ? 0 : rc;
}

static int attribute(filed_runtime_t *rt, const char *dir, const char *name, const char *text)
{
    char path[128];
    if (snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path)
        return -ENAMETOOLONG;
    uint64_t handle;
    int rc = filed_storage_open(rt, 0, path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW,
                                0444, 0022, &handle);
    if (rc) return rc;
    size_t n = strlen(text);
    kb2_fs_request_t req = {.opcode = KB2_FILESYSTEM_OP_WRITE, .handle = handle,
                            .length = n, .data = {KB2_FILESYSTEM_REQUEST_SIZE, n}};
    kb2_fs_response_t reply;
    rc = filed_storage_request(rt, &req, text, n, &reply, NULL, 0);
    if (!rc && reply.result != (int64_t)n) rc = -EIO;
    int closed = filed_storage_close(rt, handle);
    return rc ? rc : closed;
}

/* /sys はマウントごとの tmpfs。属性が揃った関数だけバスから参照できる。 */
int storage_publish(filed_runtime_t *rt, const struct storage_pci *pci)
{
    unsigned segment = pci->address >> 16, bus = pci->address >> 8 & 255;
    char parent[40], slot[20], dir[64];
    snprintf(parent, sizeof parent, "/sys/devices/pci%04x:%02x", segment, bus);
    snprintf(slot, sizeof slot, "%04x:%02x:%02x.%x", segment, bus,
             pci->address >> 3 & 31, pci->address & 7);
    snprintf(dir, sizeof dir, "%s/%s", parent, slot);
    const char *dirs[] = {"/sys/devices", parent, dir, "/sys/bus", "/sys/bus/pci",
                          "/sys/bus/pci/devices"};
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs; ++i) {
        int rc = directory(rt, dirs[i]);
        if (rc) return rc;
    }

    unsigned vendor = pci->identity & 65535, device = pci->identity >> 16;
    unsigned class = pci->class_revision >> 8;
    char text[128];
    snprintf(text, sizeof text, "0x%04x\n", vendor);
    int rc = attribute(rt, dir, "vendor", text);
    snprintf(text, sizeof text, "0x%04x\n", device);
    if (!rc) rc = attribute(rt, dir, "device", text);
    snprintf(text, sizeof text, "0x%06x\n", class);
    if (!rc) rc = attribute(rt, dir, "class", text);
    snprintf(text, sizeof text, "0x%02x\n", pci->class_revision & 255);
    if (!rc) rc = attribute(rt, dir, "revision", text);
    snprintf(text, sizeof text, "PCI_CLASS=%X\nPCI_ID=%04X:%04X\nPCI_SLOT_NAME=%s\n",
             class, vendor, device, slot);
    if (!rc) rc = attribute(rt, dir, "uevent", text);
    if (rc) return rc;

    char paths[160];
    size_t first = snprintf(paths, sizeof paths, "../../..%s", dir + strlen("/sys")) + 1;
    size_t second = snprintf(paths + first, sizeof paths - first, "/sys/bus/pci/devices/%s", slot) + 1;
    kb2_fs_request_t req = {.opcode = KB2_FILESYSTEM_OP_SYMLINKAT,
                            .path = {KB2_FILESYSTEM_REQUEST_SIZE, first},
                            .second_path = {KB2_FILESYSTEM_REQUEST_SIZE + first, second}};
    kb2_fs_response_t reply;
    return filed_storage_request(rt, &req, paths, first + second, &reply, NULL, 0);
}
