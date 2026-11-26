#define _POSIX_C_SOURCE 200809L
/* SPDX-License-Identifier: MIT */
#include "supply_namespace.h"
#include <pacha/ipc.h>
#include <netd/ipc_protocol.h>
#include <filed_client/client.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* The sandbox supplies upstream power_supply_uevent records. It never
 * selects a destination path or a filesystem operation. */
static int fs(pacha_fd_t fd, kb2_fs_request_t req, const char *path, const char *other,
              const char *data, size_t len, kb2_fs_response_t *reply)
{
    int err = filedfs_call(fd, &req, path, other, data, len, NULL, 0, reply, NULL, 0, NULL, NULL);
    return err ? err : reply->result < 0 ? (int)reply->result : 0;
}

static int directory(pacha_fd_t fd, const char *path)
{
    kb2_fs_response_t r;
    int err = fs(fd, (kb2_fs_request_t){.opcode = KB2_FILESYSTEM_OP_MKDIRAT, .mode = 0755}, path,
                 NULL, NULL, 0, &r);
    return err == -EEXIST ? 0 : err;
}

static int link_to(pacha_fd_t fd, const char *path, const char *target)
{
    kb2_fs_response_t r;
    int err = fs(fd, (kb2_fs_request_t){.opcode = KB2_FILESYSTEM_OP_SYMLINKAT}, target, path, NULL,
                 0, &r);
    return err == -EEXIST ? 0 : err;
}

static int attribute(pacha_fd_t fd, const char *dir, const char *key, const char *value, size_t len)
{
    char path[256], tmp[256];
    snprintf(tmp, sizeof(tmp), "%s/.update", dir);
    snprintf(path, sizeof(path), "%s/%s", dir, key);
    kb2_fs_response_t r;
    int err = fs(fd,
                 (kb2_fs_request_t){.opcode = KB2_FILESYSTEM_OP_OPENAT2,
                                    .flags = O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW,
                                    .mode = 0644},
                 tmp, NULL, NULL, 0, &r);
    if (err)
        return err;
    uint64_t handle = r.handle;
    err = fs(
        fd, (kb2_fs_request_t){.opcode = KB2_FILESYSTEM_OP_PWRITE, .handle = handle, .length = len},
        NULL, NULL, value, len, &r);
    if (!err && (uint64_t)r.result != len)
        err = -EIO;
    int closed = fs(fd, (kb2_fs_request_t){.opcode = KB2_FILESYSTEM_OP_CLOSE, .handle = handle},
                    NULL, NULL, NULL, 0, &r);
    if (err || closed)
        return err ? err : closed;
    return fs(fd, (kb2_fs_request_t){.opcode = KB2_FILESYSTEM_OP_RENAMEAT2}, tmp, path, NULL, 0,
              &r);
}

int power_publish_supply(pacha_fd_t fd, pacha_fd_t netd, pacha_fd_t vmo, size_t bytes)
{
    char buf[4096], text[4096];
    if (!bytes || bytes > sizeof(buf))
        return -EINVAL;
    void *view = pacha_mmap(vmo, 4096, PACHA_PROT_READ, PACHA_MMAP_SHARED, 0);
    if (!view)
        return -EINVAL;
    memcpy(buf, view, bytes);
    pacha_munmap(view, 4096);
    if (buf[bytes - 1])
        return -EINVAL;
    const char *name = NULL, *type = NULL;
    for (size_t off = 0; off < bytes;) {
        char *line = buf + off;
        size_t len = strlen(line);
        off += len + 1;
        char *eq = strchr(line, '=');
        if (!eq || eq - line <= 13 || eq - line > 60 || strncmp(line, "POWER_SUPPLY_", 13) ||
            strchr(line, '\n') || strchr(line, '\r'))
            return -EINVAL;
        for (char *c = line + 13; c < eq; c++)
            if (!isupper((unsigned char)*c) && !isdigit((unsigned char)*c) && *c != '_')
                return -EINVAL;
        if (!strncmp(line, "POWER_SUPPLY_NAME=", 18))
            name = eq + 1;
        if (!strncmp(line, "POWER_SUPPLY_TYPE=", 18))
            type = eq + 1;
    }
    if (!name || !*name || strlen(name) > 63 || !type ||
        (strcmp(type, "Battery") && strcmp(type, "Mains")))
        return -EINVAL;
    for (const char *c = name; *c; c++)
        if (!isalnum((unsigned char)*c) && *c != '_' && *c != '-')
            return -EINVAL;
    const char *parents[] = {"/sys",
                             "/sys/devices",
                             "/sys/devices/virtual",
                             "/sys/devices/virtual/power_supply",
                             "/sys/class",
                             "/sys/class/power_supply",
                             "/run/udev",
                             "/run/udev/data"};
    for (size_t i = 0; i < sizeof(parents) / sizeof(*parents); i++) {
        int err = directory(fd, parents[i]);
        if (err)
            return err;
    }
    char dir[128], path[192], target[160];
    snprintf(dir, sizeof(dir), "/sys/devices/virtual/power_supply/%s", name);
    int err = directory(fd, dir);
    if (err)
        return err;
    memcpy(text, buf, bytes);
    for (size_t off = 0; off < bytes;) {
        char *line = buf + off, *eq = strchr(line, '=');
        size_t len = strlen(line);
        off += len + 1;
        text[off - 1] = '\n';
        char key[64], value[4096];
        size_t n = (size_t)(eq - (line + 13));
        for (size_t i = 0; i < n; i++)
            key[i] = (char)tolower((unsigned char)line[13 + i]);
        key[n] = 0;
        if (!strcmp(key, "name"))
            continue;
        if (!strcmp(key, "subsystem") || !strcmp(key, "uevent"))
            return -EINVAL;
        n = strlen(eq + 1);
        memcpy(value, eq + 1, n);
        value[n++] = '\n';
        if ((err = attribute(fd, dir, key, value, n)))
            return err;
    }
    if ((err = attribute(fd, dir, "uevent", text, bytes)))
        return err;
    snprintf(path, sizeof(path), "%s/subsystem", dir);
    if ((err = link_to(fd, path, "../../../../class/power_supply")))
        return err;
    snprintf(path, sizeof(path), "+power_supply:%s", name);
    /* An initialized udev record for a device with no major/minor pair. */
    char db_path[256];
    snprintf(db_path, sizeof(db_path), "/run/udev/data/%s", path);
    kb2_fs_response_t reply;
    err = fs(
        fd, (kb2_fs_request_t){.opcode = KB2_FILESYSTEM_OP_OPENAT2, .flags = O_RDONLY | O_NOFOLLOW},
        db_path, NULL, NULL, 0, &reply);
    if (!err) {
        err = fs(fd, (kb2_fs_request_t){.opcode = KB2_FILESYSTEM_OP_CLOSE, .handle = reply.handle},
                 NULL, NULL, NULL, 0, &reply);
    } else if (err == -ENOENT) {
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now))
            return -EIO;
        char initialized[40];
        int len = snprintf(initialized, sizeof(initialized), "I:%llu\n",
                           (unsigned long long)now.tv_sec * 1000000 + now.tv_nsec / 1000);
        err = attribute(fd, "/run/udev/data", path, initialized, len);
    }
    if (err)
        return err;
    snprintf(path, sizeof(path), "/sys/class/power_supply/%s", name);
    snprintf(target, sizeof(target), "../../devices/virtual/power_supply/%s", name);
    err = link_to(fd, path, target);
    if (err || netd < 16)
        return err;
    struct pacha_ipc_fd grant = {.fd = vmo,
                                 .rights = PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_INSPECT |
                                           PACHA_FD_RIGHT_CLOSE};
    struct pacha_ipc_msg change = {.word0 = PACHA_SERVICE_REQUEST_MAGIC,
                                   .word1 = NETD_OP_UEVENT_PUBLISH,
                                   .word2 = NETD_UEVENT_POWER_SUPPLY,
                                   .fds = &grant,
                                   .fd_count = 1};
    return pacha_ipc_send(netd, &change);
}
