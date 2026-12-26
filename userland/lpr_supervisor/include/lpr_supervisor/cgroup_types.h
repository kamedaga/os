#pragma once
/* One serialized owner for hierarchy and process membership. IDs identify
 * objects, not authority: the authenticated process channel supplies identity. */
enum {
    LPRS_CGROUP_LOOKUP, LPRS_CGROUP_MKDIR, LPRS_CGROUP_RMDIR,
    LPRS_CGROUP_STAT, LPRS_CGROUP_READ, LPRS_CGROUP_WRITE,
    LPRS_CGROUP_LIST, LPRS_CGROUP_PATH, LPRS_CGROUP_MOUNT,
    LPRS_CGROUP_MOUNTED,
};
enum {
    LPRS_CGROUP_DIRECTORY, LPRS_CGROUP_PROCS, LPRS_CGROUP_EVENTS,
    LPRS_CGROUP_CONTROLLERS, LPRS_CGROUP_SUBTREE_CONTROL, LPRS_CGROUP_TYPE,
    LPRS_CGROUP_KIND_COUNT,
};
