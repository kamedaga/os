#ifndef WIN7_LPR_VFS_H
#define WIN7_LPR_VFS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "process-image.h"

bool win7_vfs_init(const wchar_t *elf_path, const wchar_t *directory, bool read_only,
                  const wchar_t *initial_cwd, const struct win7_exec_image *replacement);
struct win7_file;
int win7_vfs_prepare_exec(const char *path, HANDLE supervisor, struct win7_exec_image *image,
                          struct win7_file **sockets);
int win7_vfs_export_sockets(struct win7_exec_image *image, struct win7_file *const *sockets,
                           DWORD target);
void win7_vfs_release_exec_sockets(struct win7_file *const *sockets);
uint32_t win7_vfs_umask(uint32_t mask);
struct win7_vfs;
struct win7_vfs *win7_vfs_clone(void);
void win7_vfs_destroy(struct win7_vfs *vfs);
void win7_vfs_retire_initial(void);
struct win7_syscall_frame;
int64_t win7_vfs_ppoll(void *fds, uint64_t count, void *time, const uint64_t *mask,
                       uint64_t sigsetsize, struct win7_syscall_frame *frame);
int win7_vfs_poll_until(void *fds, uint64_t count, uint64_t deadline);
int64_t win7_vfs_syscall(uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f);

int64_t win7_vfs_mmap(uint64_t hint, uint64_t size, uint64_t prot, uint64_t flags,
                      uint64_t fd, uint64_t offset);
bool win7_vfs_munmap(uint64_t address, uint64_t size, int64_t *result);

struct win7_futex_key;
bool win7_vfs_shared_futex_key(uintptr_t address, struct win7_futex_key *key);
int win7_vfs_open_image(const char *path, HANDLE *file);
bool win7_vfs_mapping_contains(uintptr_t address, uint64_t length, bool private_only);
int64_t win7_vfs_remap_anonymous(uint64_t address, uint64_t size, uint64_t prot);

struct win7_fork_memory;
bool win7_vfs_fork_save(struct win7_fork_memory *memory);
bool win7_vfs_fork_load(struct win7_fork_memory *memory, const struct win7_exec_image *image);
int64_t win7_vfs_map_shared_anonymous(uint64_t size, uint64_t protection);

int win7_vfs_prepare_fork(HANDLE supervisor, struct win7_exec_image *image,
                          struct win7_file **sockets);

#endif
