/* Exercise the shipped, unmodified libdrm against gpud's generated tree.
 * Only device-node stat is simulated: the host needs no GPU or mknod rights. */
#define _GNU_SOURCE
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <xf86drm.h>
#include <libudev.h>

static int check_udev(int primary)
{
    struct udev *udev = udev_new();
    struct udev_enumerate *scan = udev_enumerate_new(udev);
    if (!udev || !scan) return 0;
    udev_enumerate_add_match_subsystem(scan, "drm");
    udev_enumerate_scan_devices(scan);
    int count = 0, cards = 0, ok = 1;
    struct udev_list_entry *entry;
    udev_list_entry_foreach(entry, udev_enumerate_get_list_entry(scan)) {
        struct udev_device *node = udev_device_new_from_syspath(udev,
            udev_list_entry_get_name(entry));
        if (!node) { ok = 0; continue; }
        const char *name = udev_device_get_sysname(node);
        const char *devnode = udev_device_get_devnode(node);
        struct udev_device *pci = udev_device_get_parent_with_subsystem_devtype(node, "pci", NULL);
        int card = name && !strcmp(name, "card0");
        ok &= name && (card || !strcmp(name, "renderD128")) &&
            devnode && !strcmp(devnode, card ? "/dev/dri/card0" : "/dev/dri/renderD128") &&
            pci && !strcmp(udev_device_get_sysname(pci), "0000:2d:00.0");
        ++count;
        cards += card;
        udev_device_unref(node);
    }
    ok &= count == 1 + primary && cards == primary;
    if (!ok) fprintf(stderr, "libudev GPU enumeration: nodes=%d cards=%d expected=%d\n",
        count, cards, 1 + primary);
    udev_enumerate_unref(scan);
    udev_unref(udev);
    return ok;
}

int stat(const char *path, struct stat *st)
{
    int rc = syscall(SYS_newfstatat, AT_FDCWD, path, st, 0);
    if (!rc && (!strcmp(path, "/dev/dri/renderD128") || !strcmp(path, "/dev/dri/card0"))) {
        st->st_mode = S_IFCHR | 0660;
        st->st_rdev = makedev(226, !strcmp(path, "/dev/dri/card0") ? 0 : 128);
    }
    return rc;
}
int fstat(int fd, struct stat *st)
{
    int rc = syscall(SYS_fstat, fd, st);
    char proc[64], path[128];
    snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
    ssize_t size = readlink(proc, path, sizeof(path) - 1);
    if (!rc && size >= 0) {
        path[size] = 0;
        if (!strcmp(path, "/dev/dri/renderD128") || !strcmp(path, "/dev/dri/card0")) {
            st->st_mode = S_IFCHR | 0660;
            st->st_rdev = makedev(226, !strcmp(path, "/dev/dri/card0") ? 0 : 128);
        }
    }
    return rc;
}
int main(int argc, char **argv)
{
    (void)argv;
    const int primary = argc > 1;
    if (!check_udev(primary)) return 1;
    dev_t node=makedev(226,128);
    int type=drmGetNodeTypeFromDevId(node);
    if(type!=DRM_NODE_RENDER) { fprintf(stderr,"node type=%d\n",type); return 1; }
    drmDevicePtr d=NULL;
    int rc=drmGetDeviceFromDevId(node,DRM_DEVICE_GET_PCI_REVISION,&d);
    if(rc || !d) { fprintf(stderr,"discovery status=%d\n",rc); return 1; }
    int ok=d->bustype==DRM_BUS_PCI && d->businfo.pci->bus==0x2d &&
        d->deviceinfo.pci->vendor_id==0x5678 && d->deviceinfo.pci->device_id==0x1234 &&
        d->deviceinfo.pci->subvendor_id==0x6789 && d->deviceinfo.pci->subdevice_id==0x2345 &&
        d->deviceinfo.pci->revision_id==0x91 &&
        d->available_nodes==((1<<DRM_NODE_RENDER) | (primary ? 1<<DRM_NODE_PRIMARY : 0));
    drmFreeDevice(&d);
    const char *nodes[] = {"/dev/dri/renderD128", "/dev/dri/card0"};
    for (int i = 0; i < 1 + primary; ++i) {
        int fd = open(nodes[i], O_RDONLY | O_CLOEXEC);
        if (fd < 0) return 1;
        char *name = drmGetDeviceNameFromFd2(fd);
        if (!name || strcmp(name, nodes[i])) {
            fprintf(stderr, "DRI3 fd pathname missing: %s -> %s\n", nodes[i], name ? name : "NULL");
            ok = 0;
        }
        free(name);
        close(fd);
    }
    puts(ok ? "unmodified libudev/libdrm: GPU enumeration, PCI discovery and DRI3 fd path resolution PASS" : "DRM discovery mismatch");
    return !ok;
}
