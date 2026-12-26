#define _GNU_SOURCE
#include "virtual.h"
#include <dirent.h>
#include <string.h>

#define TAG_ROOT "/run/udev/tags"
#define TAGS TAG_ROOT "/"
#define PRIMARY_DB "/run/udev/data/c226:0"
#define CARD "/sys/devices/virtual/drm/card0"

/* logind enumerates the tag index before opening individual device records.
 * Only a profile with the primary endpoint can own a graphical seat. */
int seat_path(const char *path)
{
    if (launch_info()->gpu != 2) return 0;
    return !strcmp(path, TAG_ROOT) || !strcmp(path, PRIMARY_DB) || !strcmp(path, TAGS "seat") ||
           !strcmp(path, TAGS "master-of-seat") || !strcmp(path, TAGS "seat/c226:0") ||
           !strcmp(path, TAGS "master-of-seat/c226:0") ||
           (launch_info()->input && (!strcmp(path, TAGS "seat/c13:64") ||
                                     !strcmp(path, TAGS "seat/c13:65")));
}

static int link_node(struct virtual_file *v, const char *dest)
{
    v->st.st_mode = S_IFLNK | 0777;
    append_text(v, "%s", dest);
    return v->error;
}

int seat_node(struct virtual_file *v, int follow)
{
    const char *path = v->path;
    int primary = launch_info()->gpu == 2;
    int input = launch_info()->input;
    if (!strcmp(path, "/sys/dev")) {
        v->st.st_mode = S_IFDIR | 0555;
        add_entry(v, "char", DT_DIR);
        return v->error;
    }
    if (!strcmp(path, "/sys/dev/char")) {
        v->st.st_mode = S_IFDIR | 0555;
        if (input) {
            add_entry(v, "13:64", DT_LNK);
            add_entry(v, "13:65", DT_LNK);
        }
        if (primary) add_entry(v, "226:0", DT_LNK);
        return v->error;
    }
    if (!strcmp(path, "/sys/class") || !strcmp(path, "/sys/devices/virtual")) {
        v->st.st_mode = S_IFDIR | 0555;
        if (input) add_entry(v, "input", DT_DIR);
        if (primary) add_entry(v, "drm", DT_DIR);
        return v->error;
    }
    if (!primary) return -ENOENT;
    if (seat_path(path)) {
        if (!strcmp(path, TAG_ROOT)) {
            v->st.st_mode = S_IFDIR | 0555;
            add_entry(v, "seat", DT_DIR);
            add_entry(v, "master-of-seat", DT_DIR);
        } else if (!strcmp(path, TAGS "seat") || !strcmp(path, TAGS "master-of-seat")) {
            v->st.st_mode = S_IFDIR | 0555;
            add_entry(v, "c226:0", DT_REG);
            if (launch_info()->input && !strcmp(path, TAGS "seat")) {
                add_entry(v, "c13:64", DT_REG);
                add_entry(v, "c13:65", DT_REG);
            }
        } else {
            v->st.st_mode = S_IFREG | 0444;
            if (!strcmp(path, PRIMARY_DB))
                append_text(v, "I:1\nG:seat\nQ:seat\nG:master-of-seat\nQ:master-of-seat\n");
        }
        return v->error;
    }
    if (strncmp(path, "/sys/", 5)) return -ENOENT;
    int by_class = !strcmp(path, "/sys/class/drm");
    if (by_class || !strcmp(path, "/sys/devices/virtual/drm")) {
        v->st.st_mode = S_IFDIR | 0555;
        add_entry(v, "card0", by_class ? DT_LNK : DT_DIR);
        return v->error;
    }
    const char *aliases[] = {CARD, "/sys/dev/char/226:0", "/sys/class/drm/card0"};
    for (unsigned i = 0; i < sizeof aliases / sizeof *aliases; ++i) {
        size_t n = strlen(aliases[i]);
        if (strncmp(path, aliases[i], n) || (path[n] && path[n] != '/')) continue;
        const char *tail = path + n;
        v->st.st_mode = S_IFDIR | 0555;
        if (!*tail) {
            if (i && !follow) return link_node(v, CARD);
            add_entry(v, "dev", DT_REG);
            add_entry(v, "uevent", DT_REG);
            add_entry(v, "subsystem", DT_LNK);
            add_entry(v, "device", DT_DIR);
        } else if (!strcmp(tail, "/subsystem")) {
            if (!follow) return link_node(v, "/sys/class/drm");
        } else if (!strcmp(tail, "/dev")) {
            v->st.st_mode = S_IFREG | 0444;
            append_text(v, "226:0\n");
        } else if (!strcmp(tail, "/uevent")) {
            v->st.st_mode = S_IFREG | 0444;
            append_text(v, "MAJOR=226\nMINOR=0\nDEVNAME=dri/card0\nDEVTYPE=drm_minor\n");
        } else return -ENOENT;
        return v->error;
    }
    return -ENOENT;
}
