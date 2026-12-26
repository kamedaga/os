#define _GNU_SOURCE
#include "virtual.h"
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysmacros.h>

/* libudev resolves a device number through /sys/dev/char before reading
 * the event's uevent and its per-device properties. Restrict the synthetic
 * database to the two registered nodes, leaving the rest of /run to FileD. */
#define SYS_INPUT "/sys/devices/virtual/input"
#define INPUT_DATA "/run/udev/data/c13:6"

int input_data_path(const char *path)
{
    return !strcmp(path, INPUT_DATA "4") || !strcmp(path, INPUT_DATA "5");
}

static int link_to(struct virtual_file *v, const char *dest)
{
    v->st.st_mode = S_IFLNK | 0777;
    append_text(v, "%s", dest);
    return v->error;
}

static int event_node(struct virtual_file *v, int index, const char *tail, int follow)
{
    v->st.st_mode = S_IFDIR | 0555;
    if (!*tail) {
        add_entry(v, "dev", DT_REG);
        add_entry(v, "uevent", DT_REG);
        add_entry(v, "subsystem", DT_LNK);
        add_entry(v, "device", DT_LNK);
    } else if (!strcmp(tail, "/subsystem")) {
        if (!follow) return link_to(v, "/sys/bus/input");
    } else if (!strcmp(tail, "/device")) {
        if (!follow) {
            char parent[64];
            snprintf(parent, sizeof parent, SYS_INPUT "/input%d", index);
            return link_to(v, parent);
        }
    } else {
        v->st.st_mode = S_IFREG | 0444;
        if (!strcmp(tail, "/dev")) append_text(v, "13:%d\n", 64 + index);
        else if (!strcmp(tail, "/uevent"))
            append_text(v, "MAJOR=13\nMINOR=%d\nDEVNAME=input/event%d\n", 64 + index, index);
        else return -ENOENT;
    }
    return v->error;
}

int input_node(struct virtual_file *v, int follow)
{
    const char *path = v->path;
    if (!strncmp(path, "/dev/input/event", 16) && (path[16] == '0' || path[16] == '1') && !path[17]) {
        v->device = DEV_INPUT;
        v->st.st_mode = S_IFCHR | 0600;
        v->st.st_rdev = makedev(13, 64 + path[16] - '0');
        return 0;
    }
    if (input_data_path(path)) {
        v->st.st_mode = S_IFREG | 0444;
        append_text(v, "I:1\nE:ID_INPUT=1\nE:ID_INPUT_%s=1\nG:seat\nQ:seat\n",
                    path[sizeof INPUT_DATA - 1] == '4' ? "KEYBOARD" : "MOUSE");
        return v->error;
    }
    if (strncmp(path, "/sys/", 5) && strcmp(path, "/dev/input")) return -ENOENT;
    static const struct { const char *dir, *first, *second; int type; } dirs[] = {
        {"/dev/input", "event0", "event1", DT_CHR},
        {"/sys/bus", "input", NULL, DT_DIR},
        {"/sys/bus/input", NULL, NULL, DT_DIR},
        {"/sys/class/input", "event0", "event1", DT_LNK},
        {SYS_INPUT, "input0", "input1", DT_DIR},
    };
    for (unsigned i = 0; i < sizeof dirs / sizeof *dirs; ++i) {
        if (strcmp(dirs[i].dir, path)) continue;
        v->st.st_mode = S_IFDIR | 0555;
        if (dirs[i].first) add_entry(v, dirs[i].first, dirs[i].type);
        if (dirs[i].second) add_entry(v, dirs[i].second, dirs[i].type);
        return v->error;
    }
    static const char *const aliases[][3] = {
        {SYS_INPUT "/input0/event0", "/sys/dev/char/13:64", "/sys/class/input/event0"},
        {SYS_INPUT "/input1/event1", "/sys/dev/char/13:65", "/sys/class/input/event1"},
    };
    for (int i = 0; i < 2; ++i) {
        for (int j = 0; j < 3; ++j) {
            size_t n = strlen(aliases[i][j]);
            if (strncmp(path, aliases[i][j], n) || (path[n] && path[n] != '/')) continue;
            if (j && !path[n] && !follow) return link_to(v, aliases[i][0]);
            return event_node(v, i, path+n, follow);
        }
        const char *parent = i ? SYS_INPUT "/input1" : SYS_INPUT "/input0";
        size_t n = strlen(parent);
        if (strncmp(path, parent, n)) continue;
        const char *tail = path+n;
        if (!*tail) {
            v->st.st_mode = S_IFDIR | 0555;
            add_entry(v, i ? "event1" : "event0", DT_DIR);
            add_entry(v, "name", DT_REG);
            add_entry(v, "subsystem", DT_LNK);
            add_entry(v, "uevent", DT_REG);
        } else if (!strcmp(tail, "/subsystem")) {
            if (!follow) return link_to(v, "/sys/bus/input");
            v->st.st_mode = S_IFDIR | 0555;
        } else {
            v->st.st_mode = S_IFREG | 0444;
            const char *name = i ? "QEMU Virtio Mouse" : "QEMU Virtio Keyboard";
            if (!strcmp(tail, "/name")) append_text(v, "%s\n", name);
            else if (!strcmp(tail, "/uevent")) append_text(v, "NAME=\"%s\"\n", name);
            else return -ENOENT;
        }
        return v->error;
    }
    return -ENOENT;
}
