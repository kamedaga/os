#pragma once
/* 1 means this path belongs to the virtual filesystem, including failures. */
int lpr_cgroup_path(uint64_t dirfd, const char *path, uint32_t action,
    uint64_t arg, int64_t *result);
int lpr_cgroup_active(uint64_t fd);
int64_t lpr_cgroup_io(const lpr_fd_pin_t *, uint64_t, uint64_t, uint32_t);
int64_t lpr_cgroup_close(lpr_cgroup_backend_t *);
int64_t lpr_cgroup_seek(lpr_cgroup_backend_t *, uint64_t, uint64_t);
int64_t lpr_cgroup_getdents(const lpr_fd_pin_t *, uint64_t, uint64_t);
int64_t lpr_cgroup_poll(uint64_t, uint32_t);
int64_t lpr_cgroup_statfs(uint64_t);
int64_t lpr_cgroup_proc(uint64_t pid, uint64_t fd, unsigned *wait_not_ready);
int64_t lpr_cgroup_mount(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
enum { LPR_CGROUP_OPEN, LPR_CGROUP_STAT, LPR_CGROUP_ACCESS,
    LPR_CGROUP_MKDIR, LPR_CGROUP_UNLINK, LPR_CGROUP_STATFS };
