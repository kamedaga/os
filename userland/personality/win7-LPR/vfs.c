#include "fork-memory.h"
#include <windows.h>
#include <personality/linux_lpr.h>
#include <personality/linux_stat.h>
#include <personality/lpr_shebang.h>
#include "lpr_vfs/open_flags.h"
#include "vfs.h"
#include "console.h"
#include "patch.h"
#include "process.h"
#include "signal.h"
#include "thread.h"
#include "syscall-frame.h"
#include "socket.h"
#include "file-metadata.h"
#include "guest-memory.h"
#include "lpr_fd/table.h"
#include <winioctl.h>
#include <winternl.h>
#include <ntstatus.h>

enum {
    LINUX_AT_FDCWD = -100,
    LINUX_AT_SYMLINK_NOFOLLOW = 0x100,
    LINUX_AT_EMPTY_PATH = 0x1000,
    LINUX_ENOENT = 2, LINUX_EIO = 5, LINUX_EBADF = 9,
    LINUX_ENOMEM = 12, LINUX_EACCES = 13, LINUX_EFAULT = 14, LINUX_ENOTDIR = 20,
    LINUX_EISDIR = 21, LINUX_EINVAL = 22, LINUX_EMFILE = 24,
    LINUX_ESPIPE = 29, LINUX_EROFS = 30, LINUX_ERANGE = 34,
    LINUX_ENAMETOOLONG = 36, LINUX_ENOSYS = 38, LINUX_ELOOP = 40,
    LINUX_EILSEQ = 84, LINUX_EEXIST = 17, LINUX_ENOTEMPTY = 39,
    LINUX_EPERM = 1, LINUX_ENOSPC = 28, LINUX_EXDEV = 18, LINUX_EAGAIN = 11,
    LINUX_EOPNOTSUPP = 95,
    LINUX_S_IFLNK = 0120000,
    LINUX_S_IFIFO = 0010000, LINUX_S_IFCHR = 0020000,
    LINUX_S_IFDIR = 0040000, LINUX_S_IFREG = 0100000,
    FD_COUNT = WIN7_FD_COUNT,
};

struct win7_vfs {
    wchar_t root[MAX_PATH];
    unsigned root_length;
    bool writable_root, persistent_permissions;
    const char *permissions_manifest;
    size_t permissions_bytes;
    uint32_t file_creation_mask;
    HANDLE cwd_handle;
    SRWLOCK cwd_lock, fd_lock;
    lpr_fd_table_t table;
    lpr_fd_entry_t entries[FD_COUNT];
    lpr_ofd_t descriptions[FD_COUNT];
    lpr_backend_record_t records[FD_COUNT];
};

static struct win7_vfs initial_vfs = {.file_creation_mask = 022};
static uint32_t fd_concurrency = 2;

static struct win7_vfs *current_vfs(void)
{
    struct win7_vfs *vfs = win7_current_process()->vfs;
    return vfs ? vfs : &initial_vfs;
}

struct win7_eventfd_state {
    uint64_t counter;
    uint32_t status_flags;
    bool semaphore;
};

struct win7_directory_state {
    uint32_t status_flags;
    bool restart, exhausted, without_file_ids;
    uint32_t used, offset;
    int64_t cursor;
    _Alignas(8) unsigned char batch[4096];
};

struct win7_file {
    HANDLE handle;
    HANDLE writable_event;
    HANDLE eventfd_section, eventfd_mutex;
    struct win7_eventfd_state *eventfd;
    HANDLE status_section;
    uint32_t *status_flags;
    HANDLE directory_mutex;
    HANDLE positioned_handle;
    HANDLE tty_output;
    bool directory;
    bool socket;
    bool guest_pipe;
    bool console_input, console_output;
    bool tty;
    uint64_t flags;
    uint32_t refs;
};
typedef NTSTATUS (NTAPI *query_directory_fn)(HANDLE, HANDLE, PIO_APC_ROUTINE, void *,
                                             PIO_STATUS_BLOCK, void *, ULONG, FILE_INFORMATION_CLASS,
                                             BOOLEAN, PUNICODE_STRING, BOOLEAN);
static query_directory_fn query_directory;
static __typeof__(&NtQueryInformationFile) query_file;
static ULONG (NTAPI *directory_status_to_error)(NTSTATUS);
static NTSTATUS (NTAPI *map_section)(HANDLE, HANDLE, void **, ULONG_PTR, SIZE_T,
                                    LARGE_INTEGER *, SIZE_T *, unsigned, ULONG, ULONG);
#define VFS_ROOT (current_vfs()->root)
#define VFS_ROOT_LENGTH (current_vfs()->root_length)
#define VFS_WRITE (current_vfs()->writable_root)
#define VFS_PERMISSIONS (current_vfs()->persistent_permissions)
#define VFS_MASK (current_vfs()->file_creation_mask)
#define VFS_FDS (current_vfs()->table)
#define VFS_ENTRIES (current_vfs()->entries)
#define VFS_DESCRIPTIONS (current_vfs()->descriptions)
#define VFS_RECORDS (current_vfs()->records)

static const DWORD sharing = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

static uint32_t *file_status_flags(struct win7_file *file)
{
    return file->eventfd ? &file->eventfd->status_flags : file->status_flags;
}

static int error_from_win32(DWORD error);

static HANDLE reopen_for_positioned_io(const struct win7_file *file)
{
    uint64_t mode = file->flags & LPR_LINUX_O_ACCMODE;
    DWORD access = (mode != LPR_LINUX_O_WRONLY ? FILE_READ_DATA : 0) |
                   (mode != LPR_LINUX_O_RDONLY ? FILE_WRITE_DATA : 0);
    return ReOpenFile(file->handle, access, sharing, 0);
}

static int bind_file(lpr_fd_table_t *table, struct win7_file *file, int slot, uint16_t fd_flags)
{
    uint64_t flags = file->flags;
    lpr_fd_install_t spec = {
        .ops_id = LPR_FD_OPS_FILED,
        .fd_flags = fd_flags,
        .access_mode = flags & LPR_LINUX_O_ACCMODE,
        .status_flags = __atomic_load_n(file_status_flags(file), __ATOMIC_ACQUIRE),
        .rights = LPR_FD_RIGHT_DUP | LPR_FD_RIGHT_STAT | LPR_FD_RIGHT_MMAP |
                  ((flags & LPR_LINUX_O_ACCMODE) != LPR_LINUX_O_WRONLY ? LPR_FD_RIGHT_READ : 0) |
                  ((flags & LPR_LINUX_O_ACCMODE) != LPR_LINUX_O_RDONLY ? LPR_FD_RIGHT_WRITE : 0),
        .backend_state = file,
        .backend_state_bytes = sizeof(*file),
    };
    lpr_linux_fd_t fd;
    int status;
    if (slot >= 0) {
        fd = slot;
        status = lpr_fd_table_install_at(table, fd, &spec);
    } else {
        status = lpr_fd_table_alloc(table, 0, &spec, &fd);
    }
    return status ? -LINUX_EMFILE : fd;
}

static int install_file_locked(struct win7_vfs *vfs, const struct win7_file *init, int slot)
{
    struct win7_file *file = HeapAlloc(GetProcessHeap(), 0, sizeof(*file));
    if (!file) return -12;
    *file = *init;
    file->refs = 1;
    if (!file->eventfd) {
        DWORD bytes = file->directory ? sizeof(struct win7_directory_state) : sizeof(*file->status_flags);
        if (!file->status_section)
            file->status_section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                                       0, bytes, NULL);
        if (file->status_section)
            file->status_flags = MapViewOfFile(file->status_section, FILE_MAP_WRITE, 0, 0, bytes);
        if (file->status_flags && file->directory && !file->directory_mutex)
            file->directory_mutex = CreateMutexW(NULL, FALSE, NULL);
        if (!file->status_flags || (file->directory && !file->directory_mutex)) {
            int result = error_from_win32(GetLastError());
            if (file->status_flags) UnmapViewOfFile(file->status_flags);
            if (!init->status_section && file->status_section) CloseHandle(file->status_section);
            HeapFree(GetProcessHeap(), 0, file);
            return result;
        }
        if (!init->status_section)
            *file->status_flags = ((file->flags & LPR_LINUX_O_APPEND) ? LPR_OFD_APPEND : 0) |
                                  ((file->flags & LPR_LINUX_O_NONBLOCK) ? LPR_OFD_NONBLOCK : 0);
        if (!file->directory && !file->socket && !file->positioned_handle &&
            GetFileType(file->handle) == FILE_TYPE_DISK) {
            /* Reopen before a guest unlink can mark the file for deletion. */
            HANDLE positioned = reopen_for_positioned_io(file);
            if (positioned != INVALID_HANDLE_VALUE) file->positioned_handle = positioned;
        }
    }
    int status = bind_file(&vfs->table, file, slot,
                           file->flags & LPR_LINUX_O_CLOEXEC ? LPR_FD_ENTRY_CLOEXEC : 0);
    if (status < 0) {
        if (file->status_flags) UnmapViewOfFile(file->status_flags);
        if (!init->status_section && file->status_section) CloseHandle(file->status_section);
        if (!init->directory_mutex && file->directory_mutex) CloseHandle(file->directory_mutex);
        if (!init->positioned_handle && file->positioned_handle) CloseHandle(file->positioned_handle);
        HeapFree(GetProcessHeap(), 0, file);
    }
    return status;
}

static int install_file(const struct win7_file *init, int slot)
{
    struct win7_vfs *vfs = current_vfs();
    AcquireSRWLockExclusive(&vfs->fd_lock);
    int result = install_file_locked(vfs, init, slot);
    ReleaseSRWLockExclusive(&vfs->fd_lock);
    return result;
}

static void discard_file(const lpr_fd_drop_t *drop);

struct file_pin {
    lpr_fd_table_t *table;
    lpr_fd_pin_t pin;
};

static struct file_pin pin_file(uint64_t fd)
{
    struct file_pin file = {.table = &VFS_FDS};
    if (fd < FD_COUNT) lpr_fd_table_pin(file.table, fd, &file.pin);
    return file;
}

static void unpin_file(struct file_pin *file)
{
    if (!file->pin.state) return;
    lpr_fd_drop_t drop;
    lpr_fd_table_unpin(file->table, &file->pin, &drop);
    discard_file(&drop);
}

#define PIN_FILE(name, fd) \
    struct file_pin name##_pin __attribute__((cleanup(unpin_file))) = pin_file(fd); \
    struct win7_file *name = name##_pin.pin.state

static void release_file(struct win7_file *file)
{
    if (__atomic_sub_fetch(&file->refs, 1, __ATOMIC_ACQ_REL)) return;
    if (file->eventfd) {
        UnmapViewOfFile(file->eventfd);
        CloseHandle(file->eventfd_section);
        CloseHandle(file->eventfd_mutex);
        CloseHandle(file->writable_event);
    }
    if (file->directory_mutex) CloseHandle(file->directory_mutex);
    if (file->positioned_handle) CloseHandle(file->positioned_handle);
    if (file->tty_output) CloseHandle(file->tty_output);
    if (file->status_flags) UnmapViewOfFile(file->status_flags);
    if (file->status_section) CloseHandle(file->status_section);
    if (file->socket) win7_socket_close((uintptr_t)file->handle);
    else CloseHandle(file->handle);
    HeapFree(GetProcessHeap(), 0, file);
}

static void discard_file(const lpr_fd_drop_t *drop)
{
    if (drop->ready) release_file(drop->state);
}

void win7_vfs_destroy(struct win7_vfs *vfs)
{
    if (!vfs) return;
    for (unsigned fd = 0; fd < FD_COUNT; ++fd) {
        lpr_fd_drop_t drop;
        if (lpr_fd_table_close(&vfs->table, fd, &drop) == 0) discard_file(&drop);
    }
    if (vfs->cwd_handle) CloseHandle(vfs->cwd_handle);
    if (vfs != &initial_vfs) HeapFree(GetProcessHeap(), 0, vfs);
}

void win7_vfs_retire_initial(void)
{
    win7_vfs_destroy(&initial_vfs);
}

struct win7_vfs *win7_vfs_clone(void)
{
    struct win7_vfs *source = current_vfs();
    struct win7_vfs *child = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*child));
    if (!child) return NULL;
    __builtin_memcpy(child->root, source->root, sizeof(child->root));
    child->root_length = source->root_length;
    child->writable_root = source->writable_root;
    child->persistent_permissions = source->persistent_permissions;
    child->permissions_manifest = source->permissions_manifest;
    child->permissions_bytes = source->permissions_bytes;
    child->file_creation_mask = __atomic_load_n(&source->file_creation_mask, __ATOMIC_RELAXED);
    lpr_fd_table_init(&child->table, child->entries, FD_COUNT, child->descriptions,
                      FD_COUNT, child->records, FD_COUNT);
    lpr_fd_table_configure_lock(&child->table, &fd_concurrency, NULL, NULL);
    AcquireSRWLockShared(&source->cwd_lock);
    HANDLE self = GetCurrentProcess();
    bool ok = !source->cwd_handle ||
        DuplicateHandle(self, source->cwd_handle, self, &child->cwd_handle, 0, FALSE, DUPLICATE_SAME_ACCESS);
    ReleaseSRWLockShared(&source->cwd_lock);

    struct win7_file *opened[FD_COUNT] = {0};
    AcquireSRWLockShared(&source->fd_lock);
    for (unsigned fd = 0; ok && fd < FD_COUNT; ++fd) {
        lpr_fd_pin_t pin;
        if (lpr_fd_table_pin(&source->table, fd, &pin) != 0) continue;
        struct win7_file *file = pin.state;
        unsigned first = 0;
        while (first < fd && opened[first] != file) ++first;
        if (first != fd) {
            ok = lpr_fd_table_dup_at(&child->table, first, fd, pin.fd_flags) == 0;
        } else {
            __atomic_fetch_add(&file->refs, 1, __ATOMIC_RELAXED);
            ok = bind_file(&child->table, file, fd, pin.fd_flags) >= 0;
            if (!ok) __atomic_fetch_sub(&file->refs, 1, __ATOMIC_RELAXED);
        }
        opened[fd] = file;
        lpr_fd_drop_t drop;
        lpr_fd_table_unpin(&source->table, &pin, &drop);
        discard_file(&drop);
    }
    ReleaseSRWLockShared(&source->fd_lock);
    if (ok) return child;
    win7_vfs_destroy(child);
    return NULL;
}

static int error_from_win32(DWORD error)
{
    switch (error) {
    case ERROR_SUCCESS: return 0;
    case ERROR_OPERATION_ABORTED: return -4;
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND: return -LINUX_ENOENT;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS: return -LINUX_EEXIST;
    case ERROR_DIR_NOT_EMPTY: return -LINUX_ENOTEMPTY;
    case ERROR_DISK_FULL: return -LINUX_ENOSPC;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
    case ERROR_COMMITMENT_LIMIT: return -LINUX_ENOMEM;
    case ERROR_NOT_SAME_DEVICE: return -LINUX_EXDEV;
    case ERROR_EAS_NOT_SUPPORTED:
    case ERROR_NOT_SUPPORTED: return -LINUX_EOPNOTSUPP;
    case ERROR_WRITE_PROTECT: return -LINUX_EROFS;
    case ERROR_PRIVILEGE_NOT_HELD: return -LINUX_EPERM;
    case ERROR_CANT_RESOLVE_FILENAME: return -LINUX_ELOOP;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION: return -LINUX_EACCES;
    case ERROR_INVALID_HANDLE: return -LINUX_EBADF;
    case ERROR_INVALID_NAME:
    case ERROR_INVALID_PARAMETER:
    case ERROR_NEGATIVE_SEEK: return -LINUX_EINVAL;
    case ERROR_DIRECTORY: return -LINUX_ENOTDIR;
    case ERROR_FILENAME_EXCED_RANGE: return -LINUX_ENAMETOOLONG;
    default: return -LINUX_EIO;
    }
}

static size_t path_length(const char *path)
{
    size_t length = 0;
    while (length < MAX_PATH && path[length]) ++length;
    return length;
}

static int change_directory(const char *path);
static int duplicate_fd(uint64_t from, uint64_t to, int flags, bool replace);
static const DWORD std_ids[] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
enum { CONSOLE_TTY = 3 };

static HANDLE open_console(const wchar_t *path)
{
    return CreateFileW(path, GENERIC_READ | GENERIC_WRITE, sharing, NULL, OPEN_EXISTING, 0, NULL);
}

static int install_tty(uint64_t flags, HANDLE section, int slot)
{
    if (!section && win7_process_terminal_group(0, false) < 0) return -6;
    uint64_t mode = flags & LPR_LINUX_O_ACCMODE;
    bool input = mode != LPR_LINUX_O_WRONLY;
    HANDLE handle = open_console(input ? L"CONIN$" : L"CONOUT$");
    if (handle == INVALID_HANDLE_VALUE) return error_from_win32(GetLastError());
    HANDLE output = NULL;
    int fd;
    if (mode == LPR_LINUX_O_RDWR && (output = open_console(L"CONOUT$")) == INVALID_HANDLE_VALUE)
        fd = error_from_win32(GetLastError());
    else fd = install_file(&(struct win7_file){
        .handle = handle, .tty_output = output, .tty = true, .console_input = input,
        .console_output = mode != LPR_LINUX_O_RDONLY, .flags = flags, .status_section = section,
    }, slot);
    if (fd < 0) {
        if (output && output != INVALID_HANDLE_VALUE) CloseHandle(output);
        CloseHandle(handle);
    }
    return fd;
}

static int install_socket(uintptr_t socket, uint64_t flags, HANDLE section, int slot)
{
    struct win7_file file = {
        .handle = (HANDLE)socket, .flags = flags, .socket = true, .status_section = section,
    };
    int fd = install_file(&file, slot);
    if (fd < 0) {
        if (section) CloseHandle(section);
        win7_socket_close(socket);
    }
    return fd;
}

static bool import_descriptors(const struct win7_exec_image *image)
{
    if (image) VFS_MASK = image->mask;
    int count = image ? FD_COUNT : 3;
    for (int fd = 0; fd < count; ++fd) {
        const struct win7_exec_fd *record = image ? &image->fds[fd] : NULL;
        if (record && record->kind == WIN7_EXEC_FD_CLOSED) continue;
        if (record && record->kind == WIN7_EXEC_FD_DUP) {
            int flags = record->flags & LPR_LINUX_O_CLOEXEC ? LPR_FD_ENTRY_CLOEXEC : 0;
            if (duplicate_fd(record->index, fd, flags, true) < 0) return false;
            continue;
        }
        if (record && record->kind == WIN7_EXEC_FD_SOCKET) {
            int64_t native = win7_socket_import(&record->socket_info);
            if (native < 0 || install_socket(native, record->flags, record->handles[0], fd) < 0) return false;
            continue;
        }
        if (record && record->kind == WIN7_EXEC_FD_CONSOLE && record->index == CONSOLE_TTY) {
            if (install_tty(record->flags, record->handles[0], fd) < 0) return false;
            continue;
        }
        HANDLE handle = record && record->kind != WIN7_EXEC_FD_CONSOLE ? record->handles[0] :
            GetStdHandle(std_ids[record ? record->index : (unsigned)fd]);
        if (!handle || handle == INVALID_HANDLE_VALUE) {
            if (image) return false;
            continue;
        }
        uint32_t flags = record ? record->flags : fd == 0 ? LPR_LINUX_O_RDONLY : LPR_LINUX_O_WRONLY;
        DWORD console_mode;
        bool console = GetConsoleMode(handle, &console_mode) != 0;
        struct win7_file file = {
            .handle = handle,
            .flags = flags,
            .directory = record && record->directory,
            .guest_pipe = record && record->guest_pipe,
            .directory_mutex = record && record->directory ? record->handles[2] : NULL,
            .positioned_handle = record && record->kind == WIN7_EXEC_FD_FILE && !record->directory
                ? record->handles[2] : NULL,
            .status_section = record && record->kind != WIN7_EXEC_FD_EVENTFD
                ? record->handles[record->kind == WIN7_EXEC_FD_CONSOLE ? 0 : 1] : NULL,
            .console_input = console && (flags & LPR_LINUX_O_ACCMODE) == LPR_LINUX_O_RDONLY,
            .console_output = console && (flags & LPR_LINUX_O_ACCMODE) != LPR_LINUX_O_RDONLY,
        };
        if (record && record->kind == WIN7_EXEC_FD_EVENTFD) {
            file.writable_event = record->handles[1];
            file.eventfd_section = record->handles[2];
            file.eventfd_mutex = record->handles[3];
            file.eventfd = MapViewOfFile(file.eventfd_section, FILE_MAP_WRITE, 0, 0,
                                         sizeof(*file.eventfd));
            if (!file.eventfd) return false;
        }
        if (install_file(&file, fd) < 0) {
            if (file.eventfd) UnmapViewOfFile(file.eventfd);
            return false;
        }
    }
    return true;
}

static bool load_permissions_manifest(struct win7_vfs *vfs)
{
    static const wchar_t name[] = L".lpr-permissions";
    if (vfs->root_length + sizeof(name) / sizeof(name[0]) > MAX_PATH) return true;
    wchar_t path[MAX_PATH];
    __builtin_memcpy(path, vfs->root, vfs->root_length * sizeof(*path));
    __builtin_memcpy(path + vfs->root_length, name, sizeof(name));
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    DWORD size = GetFileSize(file, NULL);
    if (!size || size > 256 * 1024) {
        CloseHandle(file);
        return false;
    }
    char *data = HeapAlloc(GetProcessHeap(), 0, size);
    DWORD got;
    bool ok = data && ReadFile(file, data, size, &got, NULL) && got == size && data[size - 1] == 0;
    CloseHandle(file);
    if (!ok) {
        if (data) HeapFree(GetProcessHeap(), 0, data);
        return false;
    }
    vfs->permissions_manifest = data;
    vfs->permissions_bytes = size;
    return true;
}

bool win7_vfs_init(const wchar_t *elf_path, const wchar_t *directory, bool read_only,
                  const wchar_t *initial_cwd, const struct win7_exec_image *replacement)
{
    HMODULE native = GetModuleHandleA("ntdll.dll");
    query_directory = (query_directory_fn)GetProcAddress(native, "NtQueryDirectoryFile");
    query_file = (__typeof__(query_file))GetProcAddress(native, "NtQueryInformationFile");
    directory_status_to_error = (__typeof__(directory_status_to_error))GetProcAddress(native, "RtlNtStatusToDosError");
    map_section = (__typeof__(map_section))GetProcAddress(native, "NtMapViewOfSection");
    if (!query_directory || !query_file || !directory_status_to_error || !map_section) return false;
    wchar_t *filename;
    DWORD length = GetFullPathNameW(directory ? directory : elf_path, MAX_PATH, VFS_ROOT, &filename);
    if (!length || length >= MAX_PATH - 1 || VFS_ROOT[1] != L':') return false;
    if (directory) {
        DWORD attrs = GetFileAttributesW(VFS_ROOT);
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) ||
            (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
        VFS_ROOT_LENGTH = length;
        if (VFS_ROOT[VFS_ROOT_LENGTH - 1] != L'\\') VFS_ROOT[VFS_ROOT_LENGTH++] = L'\\';
        VFS_WRITE = !read_only;
    } else {
        if (!filename) return false;
        VFS_ROOT_LENGTH = filename - VFS_ROOT;
    }
    VFS_ROOT[VFS_ROOT_LENGTH] = 0;
    wchar_t drive[] = {VFS_ROOT[0], L':', L'\\', 0}, filesystem[16];
    if (GetVolumeInformationW(drive, NULL, 0, NULL, NULL, NULL, filesystem, 16)) {
        VFS_PERMISSIONS = lstrcmpiW(filesystem, L"NTFS") == 0;
        if (lstrcmpiW(filesystem, L"CDFS") == 0 && !load_permissions_manifest(current_vfs()))
            return false;
    }
    if (VFS_PERMISSIONS && !win7_metadata_init()) return false;
    lpr_fd_table_init(&VFS_FDS, VFS_ENTRIES, FD_COUNT, VFS_DESCRIPTIONS, FD_COUNT, VFS_RECORDS, FD_COUNT);
    lpr_fd_table_configure_lock(&VFS_FDS, &fd_concurrency, NULL, NULL);
    if (!import_descriptors(replacement)) return false;
    if (!initial_cwd) return true;
    char cwd[MAX_PATH];
    return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, initial_cwd, -1,
                               cwd, sizeof(cwd), NULL, NULL) && !change_directory(cwd);
}

static int guest_from_host(const wchar_t *host, char *guest)
{
    if (host[0] == L'\\' && host[1] == L'\\' && host[2] == L'?' && host[3] == L'\\')
        host += 4;
    unsigned length = VFS_ROOT_LENGTH;
    unsigned host_length = 0;
    while (host[host_length]) ++host_length;
    if (host_length < length - 1 ||
        CompareStringOrdinal(host, length - 1, VFS_ROOT, length - 1, TRUE) != CSTR_EQUAL)
        return -LINUX_EXDEV;
    if (host[length - 1] && host[length - 1] != L'\\') return -LINUX_EXDEV;
    guest[0] = '/';
    if (!host[length - 1]) {
        guest[1] = 0;
        return 0;
    }
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, host + length, -1,
                             guest + 1, MAX_PATH - 1, NULL, NULL))
        return -LINUX_ENAMETOOLONG;
    for (char *c = guest + 1; *c; ++c)
        if (*c == '\\') *c = '/';
    return 0;
}

static int guest_from_handle(HANDLE handle, char *guest)
{
    wchar_t name[MAX_PATH + 4];
    DWORD size = GetFinalPathNameByHandleW(handle, name, MAX_PATH + 4, FILE_NAME_NORMALIZED);
    if (!size) size = GetFinalPathNameByHandleW(handle, name, MAX_PATH + 4, FILE_NAME_OPENED);
    if (!size) return error_from_win32(GetLastError());
    if (size >= MAX_PATH + 4) return -LINUX_ENAMETOOLONG;
    return guest_from_host(name, guest);
}

static int cwd_name(char *guest)
{
    struct win7_vfs *vfs = current_vfs();
    guest[0] = '/';
    guest[1] = 0;
    AcquireSRWLockShared(&vfs->cwd_lock);
    int status = vfs->cwd_handle ? guest_from_handle(vfs->cwd_handle, guest) : 0;
    ReleaseSRWLockShared(&vfs->cwd_lock);
    return status;
}

static void replace_cwd(HANDLE handle)
{
    struct win7_vfs *vfs = current_vfs();
    AcquireSRWLockExclusive(&vfs->cwd_lock);
    HANDLE old = vfs->cwd_handle;
    vfs->cwd_handle = handle;
    ReleaseSRWLockExclusive(&vfs->cwd_lock);
    if (old) CloseHandle(old);
}

static int encode_host_path(const char *guest, wchar_t *host)
{
    for (unsigned i = 0; i < VFS_ROOT_LENGTH; ++i) host[i] = VFS_ROOT[i];
    if (guest[1] == 0) {
        /* Keep the separator for a drive root such as E:\. */
        host[VFS_ROOT_LENGTH > 3 ? VFS_ROOT_LENGTH - 1 : VFS_ROOT_LENGTH] = 0;
        return 0;
    }
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, guest + 1, -1,
                             host + VFS_ROOT_LENGTH, MAX_PATH - VFS_ROOT_LENGTH))
        return GetLastError() == ERROR_INSUFFICIENT_BUFFER ? -LINUX_ENAMETOOLONG : -LINUX_EILSEQ;
    for (wchar_t *p = host + VFS_ROOT_LENGTH; *p; ++p)
        if (*p == L'/') *p = L'\\';
    return 0;
}

/* FILE_ATTRIBUTE_REPARSE_POINT also covers junctions. Decode only NTFS
   symbolic links and translate only absolute targets inside this root. */
static int read_target(HANDLE handle, char *target)
{
    union {
        uint32_t align;
        unsigned char bytes[MAXIMUM_REPARSE_DATA_BUFFER_SIZE];
    } data;
    DWORD got;
    if (!DeviceIoControl(handle, FSCTL_GET_REPARSE_POINT, NULL, 0,
                         data.bytes, sizeof(data.bytes), &got, NULL))
        return error_from_win32(GetLastError());
    if (got < 20 || data.align != IO_REPARSE_TAG_SYMLINK) return -LINUX_ELOOP;
    const uint16_t *locations = (const void *)(data.bytes + 8);
    uint32_t flags = *(const uint32_t *)(data.bytes + 16);
    unsigned offset = locations[0], length = locations[1];
    if ((offset | length) & 1 || offset + length > got - 20 || length / 2 >= MAX_PATH)
        return -LINUX_EINVAL;
    const wchar_t *source = (const void *)(data.bytes + 20 + offset);
    wchar_t name[MAX_PATH];
    for (unsigned i = 0; i < length / 2; ++i) name[i] = source[i];
    name[length / 2] = 0;
    if (!(flags & 1)) {
        const wchar_t *absolute = name;
        if (length >= 8 && name[0] == L'\\' && name[1] == L'?' &&
            name[2] == L'?' && name[3] == L'\\') absolute += 4;
        return guest_from_host(absolute, target);
    }
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, name, -1,
                             target, MAX_PATH, NULL, NULL))
        return -LINUX_ENAMETOOLONG;
    for (char *c = target; *c; ++c)
        if (*c == '\\') *c = '/';
    return 0;
}

static HANDLE path_handle(const wchar_t *path, DWORD access, DWORD disposition)
{
    if (VFS_PERMISSIONS) access |= FILE_READ_EA;
    return CreateFileW(path, access, sharing, NULL, disposition,
                       FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
}

uint32_t win7_vfs_umask(uint32_t mask)
{
    return __atomic_exchange_n(&VFS_MASK, mask & 0777, __ATOMIC_RELAXED);
}

static int read_permissions(HANDLE file, DWORD attributes, struct win7_permissions *permissions)
{
    if (VFS_PERMISSIONS) {
        DWORD error = win7_metadata_read(file, permissions);
        if (!error) {
            if (permissions->mode & ~07777u) return -LINUX_EIO;
            return 0;
        }
        if (error != ERROR_FILE_NOT_FOUND) return error_from_win32(error);
    }
    uint32_t mode = attributes & FILE_ATTRIBUTE_DIRECTORY ? 0555 : 0444;
    if (!(attributes & FILE_ATTRIBUTE_READONLY)) mode |= 0222;
    const struct win7_vfs *vfs = current_vfs();
    if (vfs->permissions_manifest && !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        char guest[MAX_PATH];
        if (guest_from_handle(file, guest) == 0) {
            size_t length = path_length(guest + 1);
            const char *entry = vfs->permissions_manifest;
            const char *end = entry + vfs->permissions_bytes;
            while (entry < end) {
                unsigned value = 0, digits = 0;
                const char *path = entry;
                while (*path >= '0' && *path <= '7' && digits < 4) {
                    value = (value << 3) | (*path++ - '0');
                    ++digits;
                }
                const char *next = path;
                while (*next) ++next;
                if (digits && *path == ' ' && (size_t)(next - path - 1) == length) {
                    size_t i = 0;
                    while (i < length && path[i + 1] == guest[i + 1]) ++i;
                    if (i == length) {
                        mode = value;
                        break;
                    }
                }
                entry = next + 1;
            }
        }
    }
    *permissions = (struct win7_permissions){mode, WIN7_GUEST_UID, WIN7_GUEST_GID};
    return 0;
}

static int check_permissions(const struct win7_permissions *permissions, unsigned requested)
{
    unsigned shift = permissions->uid == WIN7_GUEST_UID ? 6 :
                     permissions->gid == WIN7_GUEST_GID ? 3 : 0;
    return ((permissions->mode >> shift) & requested) == requested ? 0 : -LINUX_EACCES;
}

static int path_permissions(const wchar_t *path, unsigned requested,
                            struct win7_permissions *permissions)
{
    HANDLE file = path_handle(path, FILE_READ_ATTRIBUTES, OPEN_EXISTING);
    if (file == INVALID_HANDLE_VALUE) return error_from_win32(GetLastError());
    BY_HANDLE_FILE_INFORMATION info;
    int status = GetFileInformationByHandle(file, &info) ?
        read_permissions(file, info.dwFileAttributes, permissions) : error_from_win32(GetLastError());
    CloseHandle(file);
    return status ? status : check_permissions(permissions, requested);
}

static int handle_permissions(HANDLE file, unsigned requested)
{
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(file, &info)) return error_from_win32(GetLastError());
    struct win7_permissions permissions;
    int status = read_permissions(file, info.dwFileAttributes, &permissions);
    return status ? status : check_permissions(&permissions, requested);
}

static int parent_permissions(wchar_t *host, unsigned requested, struct win7_permissions *permissions)
{
    size_t length = lstrlenW(host);
    while (length > 3 && host[length - 1] != L'\\') --length;
    if (length > 3) --length;
    wchar_t saved = host[length];
    host[length] = 0;
    int status = path_permissions(host, requested, permissions);
    host[length] = saved;
    return status;
}

static int make_file(wchar_t *host, DWORD access, uint32_t mode, bool directory, HANDLE *file)
{
    if (!VFS_PERMISSIONS) return -LINUX_EOPNOTSUPP;
    struct win7_permissions parent;
    int status = parent_permissions(host, 3, &parent);
    if (status) return status;
    struct win7_permissions permissions = {
        .uid = WIN7_GUEST_UID,
        .gid = parent.mode & 02000 ? parent.gid : WIN7_GUEST_GID,
        .mode = (mode & 07777) & ~__atomic_load_n(&VFS_MASK, __ATOMIC_RELAXED),
    };
    if (parent.mode & 02000 && directory) permissions.mode |= 02000;
    if (!directory && permissions.gid != WIN7_GUEST_GID) permissions.mode &= ~02000u;
    return error_from_win32(win7_metadata_create(host, access | FILE_READ_EA, sharing,
                                                directory, &permissions, file));
}

/* Canonical guest names use only '/', and '..' at the guest root stays there. */
static int resolve_inner(int32_t dirfd, const char *path, char *guest, wchar_t *host,
                         bool follow, unsigned depth)
{
    if (depth == 16) return -LINUX_ELOOP;
    if (!path) return -LINUX_EFAULT;
    if (!*path) return -LINUX_ENOENT;
    if (path_length(path) == MAX_PATH) return -LINUX_ENAMETOOLONG;

    size_t used = 1;
    guest[0] = '/';
    if (*path != '/') {
        int status = 0;
        if (dirfd == LINUX_AT_FDCWD) {
            status = cwd_name(guest);
        } else {
            PIN_FILE(dir, (uint32_t)dirfd);
            if (!dir) return -LINUX_EBADF;
            if (!dir->directory) return -LINUX_ENOTDIR;
            status = guest_from_handle(dir->handle, guest);
        }
        if (status) return status;
        used = path_length(guest);
    }
    if (VFS_PERMISSIONS) {
        guest[used] = 0;
        int status = encode_host_path(guest, host);
        if (status) return status;
        struct win7_permissions permissions;
        status = path_permissions(host, 1, &permissions);
        if (status) return status;
    }
    while (*path) {
        while (*path == '/') ++path;
        const char *part = path;
        while (*path && *path != '/') {
            if (*path == '\\' || *path == ':' || *path == '?' || *path == '*')
                return -LINUX_EINVAL;
            ++path;
        }
        size_t length = path - part;
        if (!length || (length == 1 && part[0] == '.')) continue;
        if (length == 2 && part[0] == '.' && part[1] == '.') {
            while (used > 1 && guest[used - 1] != '/') --used;
            if (used > 1) --used;
            continue;
        }
        if (part[length - 1] == '.' || part[length - 1] == ' ') return -LINUX_EINVAL;
        if (used + (used > 1) + length >= MAX_PATH) return -LINUX_ENAMETOOLONG;
        size_t parent = used;
        if (used > 1) guest[used++] = '/';
        for (size_t i = 0; i < length; ++i) guest[used++] = part[i];
        if (*path == '/' || follow) {
            guest[used] = 0;
            int status = encode_host_path(guest, host);
            if (status) return status;
            DWORD attrs = GetFileAttributesW(host);
            if (attrs == INVALID_FILE_ATTRIBUTES) {
                DWORD error = GetLastError();
                if (*path || (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND))
                    return error_from_win32(error);
            } else if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
                HANDLE link = path_handle(host, FILE_READ_ATTRIBUTES, OPEN_EXISTING);
                if (link == INVALID_HANDLE_VALUE) return error_from_win32(GetLastError());
                char target[MAX_PATH], next[MAX_PATH];
                status = read_target(link, target);
                CloseHandle(link);
                if (status) return status;
                size_t next_used = 0, length = path_length(target), suffix = path_length(path);
                if (target[0] != '/') {
                    for (size_t i = 0; i < parent; ++i) next[next_used++] = guest[i];
                    if (parent > 1) next[next_used++] = '/';
                }
                if (next_used + length + suffix >= MAX_PATH) return -LINUX_ENAMETOOLONG;
                for (size_t i = 0; i < length; ++i) next[next_used++] = target[i];
                for (size_t i = 0; i <= suffix; ++i) next[next_used + i] = path[i];
                return resolve_inner(LINUX_AT_FDCWD, next, guest, host, follow, depth + 1);
            } else if (*path) {
                if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) return -LINUX_ENOTDIR;
                if (VFS_PERMISSIONS) {
                    struct win7_permissions permissions;
                    status = path_permissions(host, 1, &permissions);
                    if (status) return status;
                }
            }
        }
    }
    guest[used] = 0;
    return encode_host_path(guest, host);
}

static int resolve(int32_t dirfd, const char *path, char *guest, wchar_t *host)
{
    return resolve_inner(dirfd, path, guest, host, true, 0);
}

static int open_path(const wchar_t *path, DWORD access, HANDLE *handle,
                     BY_HANDLE_FILE_INFORMATION *info, bool link_ok)
{
    *handle = path_handle(path, access, OPEN_EXISTING);
    if (*handle == INVALID_HANDLE_VALUE) return error_from_win32(GetLastError());
    if (GetFileInformationByHandle(*handle, info)) {
        if (link_ok || !(info->dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return 0;
        CloseHandle(*handle);
        return -LINUX_ELOOP;
    }
    int status = error_from_win32(GetLastError());
    CloseHandle(*handle);
    return status;
}

static int open_executable(const char *path, wchar_t *host, HANDLE *file)
{
    char guest[MAX_PATH];
    int result = resolve(LINUX_AT_FDCWD, path, guest, host);
    if (result) return result;
    BY_HANDLE_FILE_INFORMATION info;
    result = open_path(host, GENERIC_READ, file, &info, false);
    if (result) return result;
    struct win7_permissions permissions;
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || GetFileType(*file) != FILE_TYPE_DISK)
        result = -LINUX_EACCES;
    else if (!(result = read_permissions(*file, info.dwFileAttributes, &permissions))) {
        result = check_permissions(&permissions, 1);
        if (!result && (permissions.mode & 06000)) result = -LINUX_EOPNOTSUPP;
    }
    if (result) CloseHandle(*file);
    return result;
}

int win7_vfs_open_image(const char *path, HANDLE *file)
{
    wchar_t host[MAX_PATH];
    return open_executable(path, host, file);
}

static void linux_time(int64_t ticks, int64_t *seconds, int64_t *nanoseconds)
{
    int64_t unix_ticks = ticks - INT64_C(116444736000000000);
    *seconds = unix_ticks / 10000000;
    int64_t fraction = unix_ticks % 10000000;
    if (fraction < 0) {
        --*seconds;
        fraction += 10000000;
    }
    *nanoseconds = fraction * 100;
}

static int fill_stat(HANDLE handle, const BY_HANDLE_FILE_INFORMATION *info,
                     lpr_linux_stat_t *out)
{
    FILE_BASIC_INFO times;
    if (!GetFileInformationByHandleEx(handle, FileBasicInfo, &times, sizeof(times)))
        return error_from_win32(GetLastError());
    bool directory = (info->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    uint64_t size = ((uint64_t)info->nFileSizeHigh << 32) | info->nFileSizeLow;
    bool link = (info->dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    struct win7_permissions permissions;
    int status = read_permissions(handle, info->dwFileAttributes, &permissions);
    if (status) return status;
    if (link) {
        char target[MAX_PATH];
        int status = read_target(handle, target);
        if (status) return status;
        size = path_length(target);
    }
    *out = (lpr_linux_stat_t) {
        .st_dev = info->dwVolumeSerialNumber,
        .st_ino = ((uint64_t)info->nFileIndexHigh << 32) | info->nFileIndexLow,
        .st_nlink = info->nNumberOfLinks,
        .st_mode = (link ? LINUX_S_IFLNK : directory ? LINUX_S_IFDIR : LINUX_S_IFREG) |
                   (link ? 0777 : permissions.mode),
        .st_uid = permissions.uid, .st_gid = permissions.gid,
        .st_size = size, .st_blksize = 4096, .st_blocks = (size + 511) / 512,
    };
    linux_time(times.LastAccessTime.QuadPart, &out->st_atime_sec, &out->st_atime_nsec);
    linux_time(times.LastWriteTime.QuadPart, &out->st_mtime_sec, &out->st_mtime_nsec);
    linux_time(times.ChangeTime.QuadPart, &out->st_ctime_sec, &out->st_ctime_nsec);
    return 0;
}

static int export_descriptors(HANDLE supervisor, struct win7_exec_image *image,
                              struct win7_file **sockets, bool for_fork)
{
    HANDLE self = GetCurrentProcess();
    char cwd[MAX_PATH] = "/";
    int status;
    if ((status = cwd_name(cwd)) != 0) return status;
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, cwd, -1, image->cwd, MAX_PATH))
        return -LINUX_EILSEQ;
    for (unsigned i = 0; i <= VFS_ROOT_LENGTH; ++i) image->root[i] = VFS_ROOT[i];
    image->read_only = !VFS_WRITE;
    image->mask = __atomic_load_n(&VFS_MASK, __ATOMIC_RELAXED);

    lpr_fd_pin_t pinned[FD_COUNT] = {0};
    struct win7_vfs *vfs = current_vfs();
    AcquireSRWLockShared(&vfs->fd_lock);
    for (unsigned fd = 0; fd < FD_COUNT; ++fd) {
        lpr_fd_pin_t *pin = &pinned[fd];
        if (lpr_fd_table_pin(&VFS_FDS, fd, pin) != 0) continue;
        bool cloexec = (pin->fd_flags & LPR_FD_ENTRY_CLOEXEC) != 0;
        if (cloexec && !for_fork) continue;
        uint32_t flags = pin->access_mode | (cloexec ? LPR_LINUX_O_CLOEXEC : 0);
        struct win7_file *file = pin->state;
        struct win7_exec_fd *record = &image->fds[fd];
        unsigned first = 0;
        while (first < fd && (pinned[first].state != file || image->fds[first].kind == WIN7_EXEC_FD_CLOSED))
            ++first;
        if (first != fd) {
            *record = (struct win7_exec_fd){.kind = WIN7_EXEC_FD_DUP, .index = first, .flags = flags};
            continue;
        }
        record->flags = flags;
        record->directory = file->directory;
        record->guest_pipe = file->guest_pipe;
        DWORD mode;
        if (file->socket) {
            if (!DuplicateHandle(self, file->status_section, supervisor, &record->handles[0],
                                 0, TRUE, DUPLICATE_SAME_ACCESS)) {
                status = error_from_win32(GetLastError());
                break;
            }
            record->kind = WIN7_EXEC_FD_SOCKET;
            image->has_sockets = true;
            __atomic_fetch_add(&file->refs, 1, __ATOMIC_RELAXED);
            sockets[fd] = file;
        } else if (file->eventfd) {
            record->kind = WIN7_EXEC_FD_EVENTFD;
            HANDLE handles[] = {file->handle, file->writable_event, file->eventfd_section, file->eventfd_mutex};
            for (unsigned i = 0; i < sizeof(handles) / sizeof(*handles); ++i) {
                if (DuplicateHandle(self, handles[i], supervisor, &record->handles[i],
                                    0, TRUE, DUPLICATE_SAME_ACCESS)) continue;
                status = error_from_win32(GetLastError());
                break;
            }
            if (status) break;
        } else if (GetConsoleMode(file->handle, &mode)) {
            unsigned slot = 0;
            if (file->tty) slot = CONSOLE_TTY;
            else while (slot < 3 && file->handle != GetStdHandle(std_ids[slot])) ++slot;
            if (slot == 3 && !file->tty) {
                status = -LINUX_EOPNOTSUPP;
                break;
            }
            record->kind = WIN7_EXEC_FD_CONSOLE;
            record->index = slot;
        } else if (DuplicateHandle(self, file->handle, supervisor, &record->handles[0],
                                   0, TRUE, DUPLICATE_SAME_ACCESS)) {
            record->kind = WIN7_EXEC_FD_FILE;
        } else {
            status = error_from_win32(GetLastError());
            break;
        }
        if (!file->socket && !file->eventfd &&
            !DuplicateHandle(self, file->status_section, supervisor,
                             &record->handles[record->kind == WIN7_EXEC_FD_CONSOLE ? 0 : 1],
                             0, TRUE, DUPLICATE_SAME_ACCESS)) {
            status = error_from_win32(GetLastError());
            break;
        }
        HANDLE auxiliary = file->directory ? file->directory_mutex : file->positioned_handle;
        if (auxiliary &&
            !DuplicateHandle(self, auxiliary, supervisor, &record->handles[2],
                             0, TRUE, DUPLICATE_SAME_ACCESS)) {
            status = error_from_win32(GetLastError());
            break;
        }
    }
    for (unsigned fd = 0; fd < FD_COUNT; ++fd) {
        if (!pinned[fd].state) continue;
        lpr_fd_drop_t drop;
        lpr_fd_table_unpin(&VFS_FDS, &pinned[fd], &drop);
        discard_file(&drop);
    }
    ReleaseSRWLockShared(&vfs->fd_lock);
    return status;
}

static int script_header(HANDLE file, char *interpreter, char *option)
{
    unsigned char header[LPR_SHEBANG_PREFIX_BYTES];
    DWORD got;
    if (!ReadFile(file, header, sizeof(header), &got, NULL)) return error_from_win32(GetLastError());
    LARGE_INTEGER start = {0};
    if (!SetFilePointerEx(file, start, NULL, FILE_BEGIN)) return error_from_win32(GetLastError());
    return lpr_parse_shebang(header, got, interpreter, LPR_SHEBANG_PREFIX_BYTES,
                             option, LPR_SHEBANG_PREFIX_BYTES);
}

static size_t exec_string_size(const char *text)
{
    size_t size = 1;
    while (*text++) ++size;
    return size;
}

static int insert_script_args(struct win7_exec_image *image, const char *interpreter,
                              const char *option, const char *script)
{
    size_t old_arg0 = exec_string_size(image->strings);
    size_t interpreter_size = exec_string_size(interpreter);
    size_t option_size = option ? exec_string_size(option) : 0;
    size_t script_size = exec_string_size(script);
    size_t prefix = interpreter_size + option_size + script_size;
    size_t used = image->used - old_arg0 + prefix;
    unsigned argc = image->argc + 1 + (option != NULL);
    if (used + (argc + image->envc) * sizeof(uintptr_t) > WIN7_EXEC_ARGUMENT_BYTES) return -7;

    __builtin_memmove(image->strings + prefix, image->strings + old_arg0, image->used - old_arg0);
    __builtin_memcpy(image->strings, interpreter, interpreter_size);
    if (option_size) __builtin_memcpy(image->strings + interpreter_size, option, option_size);
    __builtin_memcpy(image->strings + interpreter_size + option_size, script, script_size);
    image->argc = argc;
    image->used = used;
    return 0;
}

int win7_vfs_prepare_exec(const char *path, HANDLE supervisor, struct win7_exec_image *image,
                          struct win7_file **sockets)
{
    enum { MAX_SCRIPT_DEPTH = 5 };
    char current[MAX_PATH];
    __builtin_memcpy(current, path, exec_string_size(path));
    for (unsigned depth = 0;; ++depth) {
        HANDLE executable;
        int result = open_executable(current, image->host, &executable);
        if (result) return result;

        char interpreter[LPR_SHEBANG_PREFIX_BYTES], option[LPR_SHEBANG_PREFIX_BYTES];
        result = script_header(executable, interpreter, option);
        if (!result && !DuplicateHandle(GetCurrentProcess(), executable, supervisor, &image->executable,
                                        0, TRUE, DUPLICATE_SAME_ACCESS))
            result = error_from_win32(GetLastError());
        CloseHandle(executable);
        if (result <= 0) return result ? result : export_descriptors(supervisor, image, sockets, false);
        if (depth == MAX_SCRIPT_DEPTH) return -LINUX_ELOOP;
        result = insert_script_args(image, interpreter, *option ? option : NULL, current);
        if (result) return result;
        __builtin_memcpy(current, interpreter, exec_string_size(interpreter));
    }
}

int win7_vfs_export_sockets(struct win7_exec_image *image, struct win7_file *const *sockets,
                           DWORD target)
{
    for (unsigned fd = 0; fd < FD_COUNT; ++fd) {
        if (!sockets[fd]) continue;
        int status = win7_socket_export((uintptr_t)sockets[fd]->handle, target,
                                       &image->fds[fd].socket_info);
        if (status) return status;
    }
    return 0;
}

void win7_vfs_release_exec_sockets(struct win7_file *const *sockets)
{
    for (unsigned fd = 0; fd < FD_COUNT; ++fd)
        if (sockets[fd]) release_file(sockets[fd]);
}

static int stat_fd(uint64_t fd, lpr_linux_stat_t *out)
{
    PIN_FILE(file, fd);
    if (!file) return -LINUX_EBADF;
    if (!out) return -LINUX_EFAULT;
    HANDLE handle = file->handle;
    DWORD type = file->socket ? 0 : GetFileType(handle);
    if (file->socket || file->eventfd || type == FILE_TYPE_CHAR || type == FILE_TYPE_PIPE) {
        *out = (lpr_linux_stat_t) {
            .st_mode = (file->socket ? 0140000 : file->eventfd ? 0 : type == FILE_TYPE_CHAR ? LINUX_S_IFCHR : LINUX_S_IFIFO) | 0600,
            .st_nlink = 1, .st_uid = 1000, .st_gid = 1000, .st_blksize = 4096,
        };
        return 0;
    }
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(handle, &info)) return error_from_win32(GetLastError());
    return fill_stat(handle, &info, out);
}

static int stat_path(int32_t dirfd, const char *path, lpr_linux_stat_t *out, uint64_t flags)
{
    if (flags & ~(LINUX_AT_SYMLINK_NOFOLLOW | LINUX_AT_EMPTY_PATH)) return -LINUX_EINVAL;
    if (!out || !path) return -LINUX_EFAULT;
    if (!*path && (flags & LINUX_AT_EMPTY_PATH) && dirfd != LINUX_AT_FDCWD)
        return stat_fd((uint64_t)dirfd, out);
    if (!*path && (flags & LINUX_AT_EMPTY_PATH)) path = ".";
    char guest[MAX_PATH];
    wchar_t host[MAX_PATH];
    bool follow = !(flags & LINUX_AT_SYMLINK_NOFOLLOW);
    int status = resolve_inner(dirfd, path, guest, host, follow, 0);
    if (status) return status;
    HANDLE handle;
    BY_HANDLE_FILE_INFORMATION info;
    status = open_path(host, FILE_READ_ATTRIBUTES, &handle, &info, !follow);
    if (status) return status;
    size_t length = path_length(path);
    if (path[length - 1] == '/' && !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        status = -LINUX_ENOTDIR;
    else
        status = fill_stat(handle, &info, out);
    CloseHandle(handle);
    return status;
}

static int open_fd(int32_t dirfd, const char *path, uint64_t flags, uint32_t create_mode)
{
    uint64_t mode = flags & LPR_LINUX_O_ACCMODE;
    if (mode == 3 || (flags & LPR_LINUX___O_TMPFILE)) return -LINUX_EINVAL;
    if (flags & ~LPR_LINUX_VALID_OPEN_FLAGS) return -LINUX_EINVAL;
    if (flags & (LPR_LINUX_O_PATH | LPR_LINUX_O_DIRECT)) return -LINUX_EINVAL;
    if (path && path_length(path) == 8 && !__builtin_memcmp(path, "/dev/tty", 8)) {
        if (flags & LPR_LINUX_O_DIRECTORY) return -LINUX_ENOTDIR;
        if ((flags & (LPR_LINUX_O_CREAT | LPR_LINUX_O_EXCL)) ==
            (LPR_LINUX_O_CREAT | LPR_LINUX_O_EXCL)) return -LINUX_EEXIST;
        return install_tty(flags, NULL, -1);
    }
    bool modify = mode != LPR_LINUX_O_RDONLY || (flags & (LPR_LINUX_O_CREAT | LPR_LINUX_O_TRUNC));
    if (modify && !VFS_WRITE) return -LINUX_EROFS;
    char guest[MAX_PATH];
    wchar_t host[MAX_PATH];
    bool follow = !(flags & LPR_LINUX_O_NOFOLLOW) &&
                  (flags & (LPR_LINUX_O_CREAT | LPR_LINUX_O_EXCL)) !=
                  (LPR_LINUX_O_CREAT | LPR_LINUX_O_EXCL);
    int status = resolve_inner(dirfd, path, guest, host, follow, 0);
    if (status) return status;
    bool require_directory = (flags & LPR_LINUX_O_DIRECTORY) || path[path_length(path) - 1] == '/';
    if (require_directory && (flags & (LPR_LINUX_O_CREAT | LPR_LINUX_O_TRUNC)))
        return -LINUX_ENOTDIR;
    DWORD access = FILE_READ_ATTRIBUTES;
    if (mode != LPR_LINUX_O_WRONLY) access |= GENERIC_READ;
    if (mode != LPR_LINUX_O_RDONLY || (flags & LPR_LINUX_O_TRUNC)) access |= GENERIC_WRITE;
    HANDLE handle = INVALID_HANDLE_VALUE;
    bool created = false;
    if (flags & LPR_LINUX_O_CREAT) {
        /* Open an existing inode without requiring write access to its parent.
           The native create operation installs permissions as part of creation. */
        if (!(flags & LPR_LINUX_O_EXCL)) {
            handle = path_handle(host, access, OPEN_EXISTING);
            if (handle == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_NOT_FOUND)
                return error_from_win32(GetLastError());
        }
        if (handle == INVALID_HANDLE_VALUE) {
            status = make_file(host, access, create_mode, false, &handle);
            if (!status) created = true;
            else if (status != -LINUX_EEXIST || (flags & LPR_LINUX_O_EXCL)) return status;
        }
    }
    if (handle == INVALID_HANDLE_VALUE) handle = path_handle(host, access, OPEN_EXISTING);
    if (handle == INVALID_HANDLE_VALUE) return error_from_win32(GetLastError());
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(handle, &info)) status = error_from_win32(GetLastError());
    else if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) status = -LINUX_ELOOP;
    else {
        bool directory = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (directory && modify) status = -LINUX_EISDIR;
        else if (require_directory && !directory) status = -LINUX_ENOTDIR;
        else {
            status = 0;
            if (!created) {
                struct win7_permissions permissions;
                status = read_permissions(handle, info.dwFileAttributes, &permissions);
                unsigned requested = mode == LPR_LINUX_O_RDONLY ? 4 :
                                     mode == LPR_LINUX_O_WRONLY ? 2 : 6;
                if (flags & LPR_LINUX_O_TRUNC) requested |= 2;
                if (!status) status = check_permissions(&permissions, requested);
            }
            if (!status && (flags & LPR_LINUX_O_TRUNC) && !SetEndOfFile(handle))
                status = error_from_win32(GetLastError());
            if (!status)
                status = install_file(&(struct win7_file){.handle = handle, .directory = directory,
                                                          .flags = flags}, -1);
            if (status >= 0) return status;
        }
    }
    CloseHandle(handle);
    return status;
}

static int create_eventfd(uint64_t initial, uint64_t flags)
{
    if (initial > UINT32_MAX ||
        flags & ~(LPR_LINUX_O_CLOEXEC | LPR_LINUX_O_NONBLOCK | UINT64_C(1)))
        return -LINUX_EINVAL;
    struct win7_file file = {
        .flags = (flags & ~UINT64_C(1)) | LPR_LINUX_O_RDWR,
    };
    file.handle = CreateEventW(NULL, TRUE, initial != 0, NULL);
    if (file.handle) file.writable_event = CreateEventW(NULL, TRUE, TRUE, NULL);
    if (file.writable_event) file.eventfd_mutex = CreateMutexW(NULL, FALSE, NULL);
    if (file.eventfd_mutex)
        file.eventfd_section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                                  0, sizeof(*file.eventfd), NULL);
    if (file.eventfd_section)
        file.eventfd = MapViewOfFile(file.eventfd_section, FILE_MAP_WRITE, 0, 0, sizeof(*file.eventfd));

    int fd;
    if (file.eventfd) {
        *file.eventfd = (struct win7_eventfd_state){
            .counter = initial,
            .status_flags = (flags & LPR_LINUX_O_NONBLOCK) ? LPR_OFD_NONBLOCK : 0,
            .semaphore = (flags & 1) != 0,
        };
        fd = install_file(&file, -1);
        if (fd >= 0) return fd;
        UnmapViewOfFile(file.eventfd);
    } else {
        fd = error_from_win32(GetLastError());
    }
    if (file.eventfd_section) CloseHandle(file.eventfd_section);
    if (file.eventfd_mutex) CloseHandle(file.eventfd_mutex);
    if (file.writable_event) CloseHandle(file.writable_event);
    if (file.handle) CloseHandle(file.handle);
    return fd;
}

static void eventfd_update_events(struct win7_file *file)
{
    uint64_t counter = file->eventfd->counter;
    if (counter) SetEvent(file->handle);
    else ResetEvent(file->handle);
    if (counter < UINT64_MAX - 1) SetEvent(file->writable_event);
    else ResetEvent(file->writable_event);
}

static bool eventfd_lock_file(struct win7_file *file)
{
    DWORD result = WaitForSingleObject(file->eventfd_mutex, INFINITE);
    if (result == WAIT_ABANDONED) eventfd_update_events(file);
    return result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
}

static int eventfd_io(struct win7_file *file, void *buf, uint64_t size, bool write, bool nonblocking)
{
    if (size < sizeof(uint64_t)) return -LINUX_EINVAL;
    if (!win7_guest_memory(buf, sizeof(uint64_t), !write)) return -LINUX_EFAULT;
    uint64_t value = 0;
    if (write) {
        __builtin_memcpy(&value, buf, sizeof(value));
        if (value == UINT64_MAX) return -LINUX_EINVAL;
    }
    for (;;) {
        if (!eventfd_lock_file(file)) return error_from_win32(GetLastError());
        uint64_t counter = file->eventfd->counter;
        bool ready = write ? value <= UINT64_MAX - 1 - counter : counter != 0;
        if (ready) {
            if (!write) value = file->eventfd->semaphore ? 1 : counter;
            uint64_t next = write ? counter + value : counter - value;
            /* Publish newly ready events before the counter and reset stale
               events afterward. If the owner dies, waiters can still wake
               and repair an abandoned mutex's events against the counter. */
            if (!counter && next) SetEvent(file->handle);
            if (counter == UINT64_MAX - 1 && next < counter) SetEvent(file->writable_event);
            file->eventfd->counter = next;
            if (counter && !next) ResetEvent(file->handle);
            if (next == UINT64_MAX - 1 && counter < next) ResetEvent(file->writable_event);
            ReleaseMutex(file->eventfd_mutex);
            if (!write) __builtin_memcpy(buf, &value, sizeof(value));
            return sizeof(uint64_t);
        }
        ReleaseMutex(file->eventfd_mutex);
        if (nonblocking) return -LINUX_EAGAIN;
        /* POLLOUT only promises room for 1. If it is already signaled,
           a larger blocked increment must recheck the available space. */
        bool partial_room = write && counter < UINT64_MAX - 1;
        HANDLE event = partial_room ? NULL : write ? file->writable_event : file->handle;
        int result = win7_process_wait_io(event, partial_room ? 10 : INFINITE);
        if (result == -4) return WIN7_RESTART_SYSCALL;
        if (result && result != -110) return result;
    }
}

enum { LINUX_PIPE_BUF = 4096, PIPE_CAPACITY = 65536, PIPE_CONNECTED = 3 };

struct pipe_local_info {
    ULONG type, configuration, max_instances, instances;
    ULONG inbound_quota, readable, outbound_quota, writable, state, end;
};

static int pipe_info(HANDLE pipe, struct pipe_local_info *info)
{
    IO_STATUS_BLOCK io;
    NTSTATUS status = query_file(pipe, &io, info, sizeof(*info), (FILE_INFORMATION_CLASS)24);
    if (status == STATUS_PIPE_CLOSING || status == STATUS_PIPE_DISCONNECTED ||
        status == STATUS_PIPE_BROKEN) {
        *info = (struct pipe_local_info){0};
        return 0;
    }
    return status == STATUS_SUCCESS ? 0 : error_from_win32(directory_status_to_error(status));
}

static int create_pipe(int *fds, uint64_t flags)
{
    if (flags & ~(LPR_LINUX_O_CLOEXEC | LPR_LINUX_O_NONBLOCK)) return -LINUX_EINVAL;
    if (!win7_guest_memory(fds, 2 * sizeof(*fds), true)) return -LINUX_EFAULT;

    static volatile LONG sequence;
    static const wchar_t digits[] = L"0123456789abcdef";
    wchar_t name[48] = L"\\\\.\\pipe\\win7-lpr-";
    unsigned end = lstrlenW(name);
    uint64_t prefix = (uint64_t)GetCurrentProcessId() << 32 | (uint32_t)InterlockedIncrement(&sequence);
    uint64_t tick = GetTickCount64();
    for (unsigned i = 0; i < 16; ++i) name[end++] = digits[(prefix >> (60 - i * 4)) & 15];
    for (unsigned i = 0; i < 8; ++i) name[end++] = digits[(tick >> (28 - i * 4)) & 15];
    name[end] = 0;
    /* Native message writes are all-or-nothing in PIPE_NOWAIT; the read
       endpoint uses byte-stream mode, so messages are invisible to guests. */
    HANDLE reader = CreateNamedPipeW(name, PIPE_ACCESS_INBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_BYTE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 0, PIPE_CAPACITY, 0, NULL);
    if (reader == INVALID_HANDLE_VALUE) return error_from_win32(GetLastError());
    HANDLE writer = CreateFileW(name, GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0, NULL, OPEN_EXISTING, 0, NULL);
    DWORD mode = PIPE_NOWAIT;
    if (writer == INVALID_HANDLE_VALUE || !SetNamedPipeHandleState(writer, &mode, NULL, NULL)) {
        int error = error_from_win32(GetLastError());
        if (writer != INVALID_HANDLE_VALUE) CloseHandle(writer);
        CloseHandle(reader);
        return error;
    }

    struct win7_vfs *vfs = current_vfs();
    AcquireSRWLockExclusive(&vfs->fd_lock);
    int read_fd = install_file_locked(vfs, &(struct win7_file){
        .handle = reader, .flags = flags | LPR_LINUX_O_RDONLY, .guest_pipe = true,
    }, -1);
    int write_fd = read_fd < 0 ? read_fd : install_file_locked(vfs, &(struct win7_file){
        .handle = writer, .flags = flags | LPR_LINUX_O_WRONLY, .guest_pipe = true,
    }, -1);
    if (write_fd < 0 && read_fd >= 0) {
        lpr_fd_drop_t drop;
        if (lpr_fd_table_close(&vfs->table, read_fd, &drop) == 0) discard_file(&drop);
    }
    ReleaseSRWLockExclusive(&vfs->fd_lock);
    if (write_fd < 0) {
        if (read_fd < 0) CloseHandle(reader);
        CloseHandle(writer);
        return write_fd;
    }
    fds[0] = read_fd;
    fds[1] = write_fd;
    return 0;
}

static int pipe_broken(bool write)
{
    if (!write) return 0;
    lpr_linux_siginfo_t info = {.si_signo = LPR_LINUX_SIGPIPE};
    info.payload[0] = (uint64_t)WIN7_GUEST_UID << 32 | win7_process_pid();
    win7_signal_enqueue(win7_current_signals(), &info);
    return -32; /* EPIPE */
}

static int64_t pipe_io(const struct win7_file *file, void *buffer, uint64_t size,
                       bool write, bool nonblocking, bool atomic_write)
{
    if (!size) return 0;
    if (!win7_guest_memory(buffer, size, !write)) return -LINUX_EFAULT;
    uint64_t done = 0;
    while (done < size) {
        DWORD request = size - done > LINUX_PIPE_BUF && write ? LINUX_PIPE_BUF : (DWORD)(size - done);
        struct pipe_local_info info;
        int status = pipe_info(file->handle, &info);
        if (status < 0) return done ? (int64_t)done : status;
        if (info.state != PIPE_CONNECTED && (write || !info.readable)) {
            int broken = pipe_broken(write);
            return done ? (int64_t)done : broken;
        }
        if (write && !atomic_write && request > info.writable) request = info.writable;
        if ((write && request && request <= info.writable) || (!write && info.readable)) {
            DWORD transferred;
            void *bytes = (char *)buffer + done;
            BOOL ok = write ? WriteFile(file->handle, bytes, request, &transferred, NULL) :
                              ReadFile(file->handle, bytes, request, &transferred, NULL);
            if (ok && transferred) {
                done += transferred;
                if (!write) return done;
                continue;
            }
            if (!ok) {
                DWORD error = GetLastError();
                if (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED) {
                    int broken = pipe_broken(write);
                    return done ? (int64_t)done : broken;
                }
                if (error != ERROR_NO_DATA && error != ERROR_PIPE_BUSY)
                    return done ? (int64_t)done : error_from_win32(error);
            }
        }
        if (nonblocking) return done ? (int64_t)done : -LINUX_EAGAIN;
        win7_process_checkpoint();
        win7_process_collect_remote_signals();
        if (win7_signal_pending()) return done ? (int64_t)done : WIN7_RESTART_SYSCALL;
        Sleep(4);
    }
    return done;
}

struct linux_pollfd { int32_t fd; int16_t events, revents; };
enum { LINUX_POLLIN = 1, LINUX_POLLOUT = 4, LINUX_POLLERR = 8, LINUX_POLLHUP = 16, LINUX_POLLNVAL = 32 };

static int poll_pinned(struct linux_pollfd *list, uint64_t count, DWORD timeout,
                       const lpr_fd_pin_t *pins)
{
    HANDLE handles[FD_COUNT];
    uint64_t start = GetTickCount64();
    for (;;) {
        unsigned ready = 0, waiting = 0;
        bool rescan = false;
        for (unsigned i = 0; i < count; ++i) {
            struct linux_pollfd *item = &list[i];
            item->revents = 0;
            if (item->fd < 0) continue;
            struct win7_file *file = pins[i].state;
            if (!file) item->revents = LINUX_POLLNVAL;
            else if (file->socket) {
                rescan = true;
                item->revents = win7_socket_events((uintptr_t)file->handle, item->events);
            } else if (file->guest_pipe) {
                rescan = true;
                struct pipe_local_info info;
                int status = pipe_info(file->handle, &info);
                bool writer = (file->flags & LPR_LINUX_O_ACCMODE) == LPR_LINUX_O_WRONLY;
                if (status) item->revents = LINUX_POLLERR;
                else if (writer) {
                    if (info.state != PIPE_CONNECTED) item->revents = LINUX_POLLERR;
                    else if (info.writable >= LINUX_PIPE_BUF) item->revents = item->events & LINUX_POLLOUT;
                } else {
                    if (info.state != PIPE_CONNECTED) item->revents |= LINUX_POLLHUP;
                    if (info.readable) item->revents |= item->events & LINUX_POLLIN;
                }
            } else if (file->eventfd) {
                if (!eventfd_lock_file(file)) return error_from_win32(GetLastError());
                uint64_t counter = file->eventfd->counter;
                if (counter) item->revents |= item->events & LINUX_POLLIN;
                if (counter < UINT64_MAX - 1) item->revents |= item->events & LINUX_POLLOUT;
                if (!item->revents) {
                    if (item->events & LINUX_POLLIN) handles[waiting++] = file->handle;
                    else if (item->events & LINUX_POLLOUT) handles[waiting++] = file->writable_event;
                }
                ReleaseMutex(file->eventfd_mutex);
            } else {
                DWORD type = GetFileType(file->handle);
                if (type == FILE_TYPE_DISK) item->revents = item->events & (LINUX_POLLIN | LINUX_POLLOUT);
                else {
                    if ((file->flags & LPR_LINUX_O_ACCMODE) != LPR_LINUX_O_RDONLY)
                        item->revents |= item->events & LINUX_POLLOUT;
                    if ((item->events & LINUX_POLLIN) && type == FILE_TYPE_CHAR) {
                        HANDLE input = file->console_input ? win7_process_console_input() : NULL;
                        if (input) rescan = true;
                        else input = file->handle;
                        if (WaitForSingleObject(input, 0) == WAIT_OBJECT_0)
                            item->revents |= LINUX_POLLIN;
                        else handles[waiting++] = input;
                    }
                }
            }
            if (item->revents) ++ready;
        }
        if (ready || !timeout) return ready;
        win7_process_checkpoint();
        win7_process_collect_remote_signals();
        if (win7_signal_pending()) return -4;
        DWORD delay = timeout;
        if (timeout != INFINITE) {
            uint64_t elapsed = GetTickCount64() - start;
            if (elapsed >= timeout) return 0;
            delay = timeout - (DWORD)elapsed;
        }
        if (rescan && delay > 4) delay = 4;
        if (!waiting) {
            if (!rescan) {
                int result = win7_process_wait_io(NULL, delay);
                return result == -110 ? 0 : result;
            }
            Sleep(delay);
            continue;
        }
        /* The same OFD can appear more than once in a poll array. */
        unsigned unique = 0;
        for (unsigned i = 0; i < waiting; ++i) {
            unsigned j = 0;
            while (j < unique && handles[j] != handles[i]) ++j;
            if (j == unique) handles[unique++] = handles[i];
        }
        if (unique == 1) {
            int result = win7_process_wait_io(handles[0], delay);
            if (result && result != -110) return result;
        } else {
            if (delay > 20) delay = 20;
            DWORD status = WaitForMultipleObjects(unique, handles, FALSE, delay);
            if (status == WAIT_FAILED) return error_from_win32(GetLastError());
        }
    }
}

static int poll_files(struct linux_pollfd *list, uint64_t count, DWORD timeout)
{
    if (count > FD_COUNT) return -LINUX_EINVAL;
    if (count && !win7_guest_memory(list, count * sizeof(*list), true)) return -LINUX_EFAULT;
    lpr_fd_pin_t pins[FD_COUNT] = {0};
    for (unsigned i = 0; i < count; ++i) {
        if (list[i].fd >= 0 && list[i].fd < FD_COUNT)
            lpr_fd_table_pin(&VFS_FDS, list[i].fd, &pins[i]);
    }
    int result = poll_pinned(list, count, timeout, pins);
    for (unsigned i = 0; i < count; ++i) {
        if (!pins[i].state) continue;
        lpr_fd_drop_t drop;
        lpr_fd_table_unpin(&VFS_FDS, &pins[i], &drop);
        discard_file(&drop);
    }
    return result;
}

int win7_vfs_poll_until(void *fds, uint64_t count, uint64_t deadline)
{
    uint64_t now = GetTickCount64();
    DWORD wait = deadline == UINT64_MAX ? INFINITE : deadline > now ? (DWORD)(deadline - now) : 0;
    int result = poll_files(fds, count, wait);
    if (result != -4) return result;
    win7_save_poll_restart(fds, (uint32_t)count, deadline);
    return WIN7_RESTART_BLOCK;
}

static int64_t windows_file_io(HANDLE handle, void *buffer, DWORD size, bool write, OVERLAPPED *position)
{
    DWORD count;
    BOOL ok = write ? WriteFile(handle, buffer, size, &count, position) :
                      ReadFile(handle, buffer, size, &count, position);
    if (ok) return count;
    DWORD error = GetLastError();
    if (!write && (error == ERROR_BROKEN_PIPE || error == ERROR_HANDLE_EOF)) return 0;
    return error_from_win32(error);
}

static int64_t io_file(struct win7_file *file, uint32_t flags, void *buffer, uint64_t size, bool write)
{
    uint64_t mode = file->flags & LPR_LINUX_O_ACCMODE;
    if (write ? mode == LPR_LINUX_O_RDONLY : mode == LPR_LINUX_O_WRONLY)
        return -LINUX_EBADF;
    if (file->directory) return -LINUX_EISDIR;
    if (file->eventfd) return eventfd_io(file, buffer, size, write, (flags & LPR_OFD_NONBLOCK) != 0);
    if (file->guest_pipe)
        return pipe_io(file, buffer, size > 0x7ffff000u ? 0x7ffff000u : size,
                       write, (flags & LPR_OFD_NONBLOCK) != 0, size <= LINUX_PIPE_BUF);
    HANDLE handle = write && file->tty_output ? file->tty_output : file->handle;
    if (file->socket)
        return win7_socket_io((uintptr_t)handle, buffer, size, 0, write,
                              (flags & LPR_OFD_NONBLOCK) != 0);
    if (!size) return 0;
    if (!buffer) return -LINUX_EFAULT;
    DWORD request = size > 0x7ffff000u ? 0x7ffff000u : (DWORD)size;
    if (win7_process_console_input()) {
        if (!write && file->console_input)
            return win7_process_read_console(buffer, request, (flags & LPR_OFD_NONBLOCK) != 0);
        if (write && file->console_output) return win7_console_write(handle, buffer, request);
    }
    OVERLAPPED end = {.Offset = MAXDWORD, .OffsetHigh = MAXDWORD};
    bool append = write && (flags & LPR_OFD_APPEND) && GetFileType(handle) == FILE_TYPE_DISK;
    return windows_file_io(handle, buffer, request, write, append ? &end : NULL);
}

static int64_t io(uint64_t fd, void *buffer, uint64_t size, bool write)
{
    PIN_FILE(file, fd);
    if (!file) return -LINUX_EBADF;
    return io_file(file, __atomic_load_n(file_status_flags(file), __ATOMIC_ACQUIRE), buffer, size, write);
}

static int change_directory(const char *path)
{
    char guest[MAX_PATH];
    wchar_t host[MAX_PATH];
    int status = resolve(LINUX_AT_FDCWD, path, guest, host);
    if (status) return status;
    HANDLE handle;
    BY_HANDLE_FILE_INFORMATION info;
    status = open_path(host, FILE_READ_ATTRIBUTES, &handle, &info, false);
    if (status) return status;
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        CloseHandle(handle);
        return -LINUX_ENOTDIR;
    }
    status = handle_permissions(handle, 1);
    if (status) {
        CloseHandle(handle);
        return status;
    }
    replace_cwd(handle);
    return 0;
}

static int fchange_directory(uint64_t fd)
{
    PIN_FILE(file, fd);
    if (!file) return -LINUX_EBADF;
    if (!file->directory) return -LINUX_ENOTDIR;
    int status = handle_permissions(file->handle, 1);
    if (status) return status;
    HANDLE copy;
    HANDLE process = GetCurrentProcess();
    if (!DuplicateHandle(process, file->handle, process, &copy, 0, FALSE, DUPLICATE_SAME_ACCESS))
        return error_from_win32(GetLastError());
    replace_cwd(copy);
    return 0;
}

static int64_t seek_directory(struct win7_file *file, int64_t distance, uint64_t whence);

static int64_t seek_fd(uint64_t fd, int64_t distance, uint64_t whence)
{
    PIN_FILE(file, fd);
    if (!file) return -LINUX_EBADF;
    if (file->directory) return seek_directory(file, distance, whence);
    if (GetFileType(file->handle) != FILE_TYPE_DISK) return -LINUX_ESPIPE;
    if (whence > 2) return -LINUX_EINVAL;
    LARGE_INTEGER move = {.QuadPart = distance}, offset;
    return SetFilePointerEx(file->handle, move, &offset, (DWORD)whence)
        ? offset.QuadPart : error_from_win32(GetLastError());
}

static int64_t positioned_io(uint64_t fd, void *buf, uint64_t size, int64_t offset, bool write)
{
    if (offset < 0) return -LINUX_EINVAL;
    PIN_FILE(file, fd);
    if (!file) return -LINUX_EBADF;
    uint64_t mode = file->flags & LPR_LINUX_O_ACCMODE;
    if (write ? mode == LPR_LINUX_O_RDONLY : mode == LPR_LINUX_O_WRONLY) return -LINUX_EBADF;
    if (file->directory) return -LINUX_EISDIR;
    if (file->socket || file->eventfd || GetFileType(file->handle) != FILE_TYPE_DISK) return -LINUX_ESPIPE;
    if (!size) return 0;
    if (!buf) return -LINUX_EFAULT;
    uint32_t flags = __atomic_load_n(file_status_flags(file), __ATOMIC_ACQUIRE);
    uint64_t at = write && (flags & LPR_OFD_APPEND) ? UINT64_MAX : (uint64_t)offset;
    OVERLAPPED position = {.Offset = (DWORD)at, .OffsetHigh = (DWORD)(at >> 32)};
    HANDLE handle = file->positioned_handle;
    if (!handle) handle = reopen_for_positioned_io(file);
    if (handle == INVALID_HANDLE_VALUE) return error_from_win32(GetLastError());
    DWORD request = size > 0x7ffff000u ? 0x7ffff000u : (DWORD)size;
    int64_t result = windows_file_io(handle, buf, request, write, &position);
    if (!file->positioned_handle) CloseHandle(handle);
    return result;
}

struct linux_iovec { uintptr_t base; uint64_t len; };

static int64_t pipe_vector_io(struct win7_file *file, const struct linux_iovec *iov,
                              unsigned count, bool write, bool nonblocking)
{
    uint64_t total = 0;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t remaining = 0x7ffff000u - total;
        uint64_t size = iov[i].len < remaining ? iov[i].len : remaining;
        if (size && !win7_guest_memory((void *)iov[i].base, size, !write)) return -LINUX_EFAULT;
        total += size;
    }
    if (!total) return 0;
    if (!write) {
        unsigned limit = total < PIPE_CAPACITY ? (unsigned)total : PIPE_CAPACITY;
        unsigned char *buffer = HeapAlloc(GetProcessHeap(), 0, limit);
        if (!buffer) return -LINUX_ENOMEM;
        int64_t read = pipe_io(file, buffer, limit, false, nonblocking, false);
        for (uint64_t copied = 0, i = 0; read > 0 && copied < (uint64_t)read; ++i) {
            uint64_t size = (uint64_t)read - copied;
            if (size > iov[i].len) size = iov[i].len;
            if (size) __builtin_memcpy((void *)iov[i].base, buffer + copied, size);
            copied += size;
        }
        HeapFree(GetProcessHeap(), 0, buffer);
        return read;
    }
    unsigned char buffer[LINUX_PIPE_BUF];
    unsigned index = 0;
    uint64_t written = 0, offset = 0;
    while (written < total) {
        unsigned length = total - written < sizeof(buffer) ? total - written : sizeof(buffer);
        for (unsigned filled = 0; filled < length;) {
            uint64_t size = iov[index].len - offset;
            if (size > length - filled) size = length - filled;
            if (size) __builtin_memcpy(buffer + filled, (const void *)(iov[index].base + offset), size);
            filled += size;
            offset += size;
            if (offset == iov[index].len) {
                ++index;
                offset = 0;
            }
        }
        int64_t result = pipe_io(file, buffer, length, true, nonblocking, total <= LINUX_PIPE_BUF);
        if (result < 0) return written ? (int64_t)written : result;
        written += result;
        if ((uint64_t)result < length) break;
    }
    return written;
}

static int64_t vector_file_io(struct win7_file *file, const struct linux_iovec *iov,
                              uint64_t count, bool write)
{
    uint32_t flags = __atomic_load_n(file_status_flags(file), __ATOMIC_ACQUIRE);
    if (file->guest_pipe) return pipe_vector_io(file, iov, count, write, (flags & LPR_OFD_NONBLOCK) != 0);
    int64_t total = 0;
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t len = iov[i].len;
        uint64_t remaining = 0x7ffff000u - (uint64_t)total;
        if (len > remaining) len = remaining;
        int64_t n = io_file(file, flags, (void *)iov[i].base, len, write);
        if (n < 0) return total ? total : n;
        total += n;
        if ((uint64_t)n < iov[i].len) break;
    }
    return total;
}

static int64_t vector_io(uint64_t fd, const struct linux_iovec *iov, uint64_t count, bool write)
{
    if (count > 1024) return -LINUX_EINVAL;
    if (count && !win7_guest_memory(iov, count * sizeof(*iov), false)) return -LINUX_EFAULT;
    PIN_FILE(file, fd);
    if (!file) return -LINUX_EBADF;
    uint64_t mode = file->flags & LPR_LINUX_O_ACCMODE;
    if (write ? mode == LPR_LINUX_O_RDONLY : mode == LPR_LINUX_O_WRONLY) return -LINUX_EBADF;
    if (!count) return 0;
    struct linux_iovec stack[8];
    size_t bytes = count * sizeof(*iov);
    struct linux_iovec *copy = bytes <= sizeof(stack) ? stack : HeapAlloc(GetProcessHeap(), 0, bytes);
    if (!copy) return -LINUX_ENOMEM;
    __builtin_memcpy(copy, iov, bytes);
    int64_t result = vector_file_io(file, copy, count, write);
    if (copy != stack) HeapFree(GetProcessHeap(), 0, copy);
    return result;
}

static int duplicate_fd(uint64_t from, uint64_t to, int flags, bool replace)
{
    if (from >= FD_COUNT || (replace && to >= FD_COUNT)) return -LINUX_EBADF;
    if (to >= FD_COUNT) return -LINUX_EINVAL;
    struct win7_vfs *vfs = current_vfs();
    AcquireSRWLockExclusive(&vfs->fd_lock);
    if (replace) {
        lpr_fd_drop_t drop;
        int result = lpr_fd_table_dup_replace(&vfs->table, from, to, flags, &drop);
        ReleaseSRWLockExclusive(&vfs->fd_lock);
        if (result) return -LINUX_EBADF;
        discard_file(&drop);
        return to;
    }
    uint16_t unused;
    if (lpr_fd_table_get_fd_flags(&vfs->table, from, &unused) != 0) {
        ReleaseSRWLockExclusive(&vfs->fd_lock);
        return -LINUX_EBADF;
    }
    lpr_linux_fd_t fd;
    int result = lpr_fd_table_dup(&vfs->table, from, to, flags, &fd);
    ReleaseSRWLockExclusive(&vfs->fd_lock);
    return result == 0 ? (int)fd : -LINUX_EMFILE;
}

static int64_t file_control(uint64_t fd, uint64_t command, uint64_t value)
{
    PIN_FILE(file, fd);
    if (!file) return -LINUX_EBADF;
    uint16_t descriptor_flags;
    uint32_t status_flags;
    switch (command) {
    case 0: return duplicate_fd(fd, value, 0, false); /* F_DUPFD */
    case 1030: return duplicate_fd(fd, value, LPR_FD_ENTRY_CLOEXEC, false);
    case 1: /* F_GETFD */
        lpr_fd_table_get_fd_flags(&VFS_FDS, fd, &descriptor_flags);
        return descriptor_flags;
    case 2: { /* F_SETFD */
        struct win7_vfs *vfs = current_vfs();
        AcquireSRWLockExclusive(&vfs->fd_lock);
        int result = lpr_fd_table_set_fd_flags(&vfs->table, fd, value & LPR_FD_ENTRY_CLOEXEC);
        ReleaseSRWLockExclusive(&vfs->fd_lock);
        return result;
    }
    case 3: /* F_GETFL */
        status_flags = __atomic_load_n(file_status_flags(file), __ATOMIC_ACQUIRE);
        return (file->flags & LPR_LINUX_O_ACCMODE) |
               ((status_flags & LPR_OFD_APPEND) ? LPR_LINUX_O_APPEND : 0) |
               ((status_flags & LPR_OFD_NONBLOCK) ? LPR_LINUX_O_NONBLOCK : 0);
    case 4: /* F_SETFL */
        status_flags = ((value & LPR_LINUX_O_APPEND) ? LPR_OFD_APPEND : 0) |
                       ((value & LPR_LINUX_O_NONBLOCK) ? LPR_OFD_NONBLOCK : 0);
        __atomic_store_n(file_status_flags(file), status_flags, __ATOMIC_RELEASE);
        return 0;
    case 1032: { /* F_GETPIPE_SZ */
        if (!file->guest_pipe) return -LINUX_EBADF;
        struct pipe_local_info info;
        int result = pipe_info(file->handle, &info);
        if (result) return result;
        return info.inbound_quota ? info.inbound_quota : PIPE_CAPACITY;
    }
    default:
        return -LINUX_EINVAL;
    }
}

static int64_t truncate_fd(uint64_t fd, int64_t length)
{
    PIN_FILE(file, fd);
    if (!file) return -LINUX_EBADF;
    if (length < 0 || (file->flags & LPR_LINUX_O_ACCMODE) == LPR_LINUX_O_RDONLY)
        return -LINUX_EINVAL;
    if (file->directory || file->socket || file->eventfd || GetFileType(file->handle) != FILE_TYPE_DISK)
        return -LINUX_EINVAL;
    FILE_END_OF_FILE_INFO end = {.EndOfFile.QuadPart = length};
    return SetFileInformationByHandle(file->handle, FileEndOfFileInfo, &end, sizeof(end))
        ? 0 : error_from_win32(GetLastError());
}

struct linux_dirent64 {
    uint64_t ino;
    int64_t next;
    uint16_t size;
    uint8_t type;
    char name[];
};

struct native_directory_entry {
    ULONG next, index;
    LARGE_INTEGER creation, access, write, change, size, allocation;
    ULONG attributes, name_bytes, ea_bytes;
    uint64_t inode;
    wchar_t name[];
};
_Static_assert(offsetof(struct native_directory_entry, ea_bytes) + sizeof(ULONG) == 68,
               "FileFullDirectoryInformation name offset");
_Static_assert(offsetof(struct native_directory_entry, name) == 80,
               "FileIdFullDirectoryInformation name offset");

struct directory_entry {
    const wchar_t *name;
    unsigned name_chars;
    uint64_t inode;
    DWORD attributes;
    unsigned next;
};

static int fill_directory_batch(const struct win7_file *file, struct win7_directory_state *state,
                                 bool restart)
{
    IO_STATUS_BLOCK io;
    FILE_INFORMATION_CLASS kind = state->without_file_ids ? FileFullDirectoryInformation :
                                                            FileIdFullDirectoryInformation;
    NTSTATUS status = query_directory(file->handle, NULL, NULL, NULL, &io, state->batch,
                                      sizeof(state->batch), kind, FALSE, NULL, restart);
    if (!state->without_file_ids && (status == STATUS_INVALID_INFO_CLASS ||
        status == STATUS_NOT_SUPPORTED || status == STATUS_INVALID_PARAMETER)) {
        state->without_file_ids = true;
        status = query_directory(file->handle, NULL, NULL, NULL, &io, state->batch,
                                 sizeof(state->batch), FileFullDirectoryInformation, FALSE, NULL, restart);
    }
    if (status == STATUS_NO_MORE_FILES || status == STATUS_NO_SUCH_FILE) {
        state->exhausted = true;
        state->used = state->offset = 0;
        return 0;
    }
    if (status != STATUS_SUCCESS) return error_from_win32(directory_status_to_error(status));
    if (io.Information == 0 || io.Information > sizeof(state->batch)) return -LINUX_EIO;
    state->exhausted = false;
    state->offset = 0;
    state->used = io.Information;
    return 1;
}

static int next_directory_entry(const struct win7_file *file, struct win7_directory_state *state,
                                struct directory_entry *entry)
{
    if (state->offset == state->used) {
        if (state->exhausted) return 0;
        int status = fill_directory_batch(file, state, false);
        if (status <= 0) return status;
    }
    size_t name_offset = state->without_file_ids ? 68 : 80;
    const unsigned char *bytes = state->batch + state->offset;
    unsigned available = state->used - state->offset;
    const struct native_directory_entry *native = (const void *)bytes;
    if (available < name_offset || !native->name_bytes ||
        native->name_bytes & 1 || native->name_bytes > available - name_offset ||
        (native->next && (native->next < name_offset + native->name_bytes ||
                          native->next > available || native->next & 7))) return -LINUX_EIO;
    *entry = (struct directory_entry){
        .name = (const void *)(bytes + name_offset),
        .name_chars = native->name_bytes / sizeof(wchar_t),
        .inode = state->without_file_ids ? 0 : native->inode,
        .attributes = native->attributes,
        .next = native->next ? state->offset + native->next : state->used,
    };
    return 1;
}

static int resume_directory(const struct win7_file *file, struct win7_directory_state *state)
{
    int status = fill_directory_batch(file, state, true);
    if (status < 0) return status;
    for (int64_t i = 0; status > 0 && i < state->cursor; ++i) {
        struct directory_entry entry;
        status = next_directory_entry(file, state, &entry);
        if (status > 0) state->offset = entry.next;
    }
    if (status < 0) return status;
    state->restart = false;
    return 0;
}

static struct win7_directory_state *lock_directory(struct win7_file *file)
{
    struct win7_directory_state *state = (void *)file->status_flags;
    DWORD result = WaitForSingleObject(file->directory_mutex, INFINITE);
    if (result == WAIT_ABANDONED) state->restart = true;
    else if (result != WAIT_OBJECT_0) return NULL;
    return state;
}

static int64_t seek_directory(struct win7_file *file, int64_t distance, uint64_t whence)
{
    if (whence != FILE_BEGIN && whence != FILE_CURRENT) return -LINUX_EINVAL;
    struct win7_directory_state *state = lock_directory(file);
    if (!state) return error_from_win32(GetLastError());
    int64_t base = whence == FILE_CURRENT ? state->cursor : 0, result;
    if (__builtin_add_overflow(base, distance, &result) || result < 0) result = -LINUX_EINVAL;
    else if (result != state->cursor || whence == FILE_BEGIN) {
        state->cursor = result;
        state->restart = true;
    }
    ReleaseMutex(file->directory_mutex);
    return result;
}

static uint64_t directory_entry_inode(const struct win7_file *file, const struct directory_entry *entry)
{
    if (entry->inode) return entry->inode;
    char guest[MAX_PATH];
    wchar_t host[MAX_PATH];
    if (guest_from_handle(file->handle, guest) || encode_host_path(guest, host)) return 0;
    unsigned length = lstrlenW(host);
    if (length + entry->name_chars + 1 >= MAX_PATH) return 0;
    if (host[length - 1] != L'\\') host[length++] = L'\\';
    __builtin_memcpy(host + length, entry->name, entry->name_chars * sizeof(wchar_t));
    host[length + entry->name_chars] = 0;
    HANDLE handle = path_handle(host, FILE_READ_ATTRIBUTES, OPEN_EXISTING);
    if (handle == INVALID_HANDLE_VALUE) return 0;
    BY_HANDLE_FILE_INFORMATION info;
    bool ok = GetFileInformationByHandle(handle, &info);
    CloseHandle(handle);
    return ok ? ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow : 0;
}

static int64_t list_directory(uint64_t fd, unsigned char *out, uint64_t capacity)
{
    PIN_FILE(file, fd);
    if (!file) return -LINUX_EBADF;
    if (!file->directory) return -LINUX_ENOTDIR;
    if (!out) return -LINUX_EFAULT;
    struct win7_directory_state *state = lock_directory(file);
    if (!state) return error_from_win32(GetLastError());
    int status = state->restart ? resume_directory(file, state) : 0;
    uint32_t written = 0;
    while (status >= 0) {
        struct directory_entry native;
        status = next_directory_entry(file, state, &native);
        if (status <= 0) break;
        char name[MAX_PATH * 3];
        int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, native.name,
                                        native.name_chars, name, sizeof(name) - 1, NULL, NULL);
        if (!count) {
            status = -LINUX_EILSEQ;
            break;
        }
        size_t size = (offsetof(struct linux_dirent64, name) + count + 1 + 7) & ~(size_t)7;
        if ((uint32_t)capacity - written < size) {
            status = -LINUX_EINVAL;
            break;
        }
        if (written > UINTPTR_MAX - (uintptr_t)out ||
            !win7_guest_memory(out + written, size, true)) {
            status = -LINUX_EFAULT;
            break;
        }
        if (state->cursor == INT64_MAX) {
            status = -LINUX_EINVAL;
            break;
        }
        struct linux_dirent64 *entry = (void *)(out + written);
        __builtin_memset(entry, 0, size);
        uint64_t inode = directory_entry_inode(file, &native);
        entry->ino = inode ? inode : (uint64_t)state->cursor + 1;
        entry->next = state->cursor + 1;
        entry->size = size;
        entry->type = (native.attributes & FILE_ATTRIBUTE_REPARSE_POINT) ? 10 :
                      (native.attributes & FILE_ATTRIBUTE_DIRECTORY) ? 4 : 8;
        __builtin_memcpy(entry->name, name, count);
        written += size;
        state->offset = native.next;
        ++state->cursor;
    }
    ReleaseMutex(file->directory_mutex);
    return written ? (int64_t)written : status;
}

static int change_path(uint64_t nr, int32_t dirfd, const char *path, uint64_t flags)
{
    if (!VFS_WRITE) return -LINUX_EROFS;
    char guest[MAX_PATH];
    wchar_t host[MAX_PATH];
    int status = resolve_inner(dirfd, path, guest, host, false, 0);
    if (status) return status;
    if (!guest[1]) return -LINUX_EACCES;
    if (nr == LPR_LINUX_SYS_MKDIRAT) {
        HANDLE handle;
        status = make_file(host, FILE_READ_ATTRIBUTES, (uint32_t)flags, true, &handle);
        if (!status) CloseHandle(handle);
        return status;
    }
    if (flags & ~UINT64_C(0x200)) return -LINUX_EINVAL;
    struct win7_permissions parent;
    status = parent_permissions(host, 3, &parent);
    if (status) return status;
    DWORD attrs = GetFileAttributesW(host);
    if (attrs == INVALID_FILE_ATTRIBUTES) return error_from_win32(GetLastError());
    if ((parent.mode & 01000) && parent.uid != WIN7_GUEST_UID) {
        struct win7_permissions file;
        status = path_permissions(host, 0, &file);
        if (status) return status;
        if (file.uid != WIN7_GUEST_UID) return -LINUX_EPERM;
    }
    bool directory = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    bool link = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    if (flags == 0x200 && (!directory || link)) return -LINUX_ENOTDIR;
    if (!flags && directory && !link) return -LINUX_EISDIR;
    BOOL ok = directory ? RemoveDirectoryW(host) : DeleteFileW(host);
    return ok ? 0 : error_from_win32(GetLastError());
}

static int rename_or_link(bool rename, int32_t from_dir, const char *from,
                          int32_t to_dir, const char *to, uint64_t flags)
{
    if (!VFS_WRITE) return -LINUX_EROFS;
    if (flags & ~UINT64_C(0x400)) return -LINUX_EINVAL;
    char guest[MAX_PATH];
    wchar_t old_path[MAX_PATH], new_path[MAX_PATH];
    int status = resolve_inner(from_dir, from, guest, old_path, !rename && (flags & 0x400), 0);
    if (status) return status;
    if (!guest[1]) return -LINUX_EACCES;
    status = resolve_inner(to_dir, to, guest, new_path, false, 0);
    if (status) return status;
    if (!guest[1]) return -LINUX_EACCES;
    struct win7_permissions parent;
    status = parent_permissions(new_path, 3, &parent);
    if (status) return status;
    if (rename && (parent.mode & 01000) && parent.uid != WIN7_GUEST_UID) {
        struct win7_permissions target;
        status = path_permissions(new_path, 0, &target);
        if (status != -LINUX_ENOENT && status) return status;
        if (!status && target.uid != WIN7_GUEST_UID) return -LINUX_EPERM;
    }
    if (!rename) {
        DWORD attrs = GetFileAttributesW(old_path);
        if (attrs == INVALID_FILE_ATTRIBUTES) return error_from_win32(GetLastError());
        if (attrs & FILE_ATTRIBUTE_DIRECTORY) return -LINUX_EPERM;
        return CreateHardLinkW(new_path, old_path, NULL) ? 0 : error_from_win32(GetLastError());
    }
    status = parent_permissions(old_path, 3, &parent);
    if (status) return status;
    if ((parent.mode & 01000) && parent.uid != WIN7_GUEST_UID) {
        struct win7_permissions source;
        status = path_permissions(old_path, 0, &source);
        if (status) return status;
        if (source.uid != WIN7_GUEST_UID) return -LINUX_EPERM;
    }
    return MoveFileExW(old_path, new_path, MOVEFILE_REPLACE_EXISTING)
        ? 0 : error_from_win32(GetLastError());
}

static int symlink_path(const char *target, int32_t dirfd, const char *path)
{
    if (!VFS_WRITE) return -LINUX_EROFS;
    if (!target) return -LINUX_EFAULT;
    if (!*target) return -LINUX_ENOENT;
    if (path_length(target) == MAX_PATH) return -LINUX_ENAMETOOLONG;
    char guest[MAX_PATH];
    wchar_t link[MAX_PATH], value[MAX_PATH], candidate[MAX_PATH];
    int status = resolve_inner(dirfd, path, guest, link, false, 0);
    if (status) return status;
    if (!guest[1]) return -LINUX_EEXIST;
    struct win7_permissions parent;
    status = parent_permissions(link, 3, &parent);
    if (status) return status;
    for (const char *c = target; *c; ++c)
        if (*c == ':' || *c == '\\') return -LINUX_EINVAL;

    if (*target == '/') {
        /* Preserve the link spelling while giving NTFS a local absolute path. */
        status = encode_host_path(target, value);
        if (status) return status;
        candidate[0] = 0;
    } else {
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, target, -1, value, MAX_PATH))
            return -LINUX_EILSEQ;
        unsigned parent = 0;
        for (unsigned i = 0; link[i]; ++i) if (link[i] == L'\\') parent = i + 1;
        if (!parent || parent >= MAX_PATH) return -LINUX_EINVAL;
        for (unsigned i = 0; i < parent; ++i) candidate[i] = link[i];
        for (unsigned i = 0; ; ++i) {
            if (parent + i >= MAX_PATH) return -LINUX_ENAMETOOLONG;
            candidate[parent + i] = value[i] == L'/' ? L'\\' : value[i];
            if (!value[i]) break;
        }
    }
    for (wchar_t *c = value; *c; ++c) if (*c == L'/') *c = L'\\';
    DWORD attrs = GetFileAttributesW(candidate[0] ? candidate : value);
    bool directory = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
    return CreateSymbolicLinkW(link, value, directory ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0)
        ? 0 : error_from_win32(GetLastError());
}

static int readlink_path(int32_t dirfd, const char *path, char *buffer, uint64_t capacity)
{
    if (!buffer) return -LINUX_EFAULT;
    if (!capacity) return -LINUX_EINVAL;
    char guest[MAX_PATH], target[MAX_PATH];
    wchar_t host[MAX_PATH];
    int status = resolve_inner(dirfd, path, guest, host, false, 0);
    if (status) return status;
    HANDLE link = path_handle(host, FILE_READ_ATTRIBUTES, OPEN_EXISTING);
    if (link == INVALID_HANDLE_VALUE) return error_from_win32(GetLastError());
    DWORD attrs = GetFileAttributesW(host);
    status = (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
        ? read_target(link, target) : -LINUX_EINVAL;
    CloseHandle(link);
    if (status) return status;
    size_t length = path_length(target);
    if (length > capacity) length = capacity;
    for (size_t i = 0; i < length; ++i) buffer[i] = target[i];
    return length;
}

struct linux_timespec { int64_t seconds, nanos; };

static int64_t update_times(int32_t dirfd, const char *path,
                            const struct linux_timespec *times, uint64_t flags)
{
    if (!VFS_WRITE) return -LINUX_EROFS;
    if (flags & ~LINUX_AT_SYMLINK_NOFOLLOW) return -LINUX_EINVAL;
    HANDLE handle;
    if (path) {
        char guest[MAX_PATH];
        wchar_t host[MAX_PATH];
        int status = resolve_inner(dirfd, path, guest, host,
                                   !(flags & LINUX_AT_SYMLINK_NOFOLLOW), 0);
        if (status) return status;
        handle = path_handle(host, FILE_WRITE_ATTRIBUTES, OPEN_EXISTING);
    } else {
        PIN_FILE(file, (uint32_t)dirfd);
        if (!file) return -LINUX_EBADF;
        handle = ReOpenFile(file->handle, FILE_WRITE_ATTRIBUTES, sharing, FILE_FLAG_BACKUP_SEMANTICS);
    }
    if (handle == INVALID_HANDLE_VALUE) return error_from_win32(GetLastError());
    FILETIME values[2], now;
    const FILETIME *args[2] = {&values[0], &values[1]};
    GetSystemTimeAsFileTime(&now);
    int status = 0;
    for (unsigned i = 0; i < 2; ++i) {
        if (!times || times[i].nanos == 1073741823) values[i] = now;
        else if (times[i].nanos == 1073741822) args[i] = NULL;
        else if (times[i].nanos < 0 || times[i].nanos >= 1000000000 ||
                 times[i].seconds < -11644473600ll || times[i].seconds > 900000000000ll)
            status = -LINUX_EINVAL;
        else {
            uint64_t ticks = (times[i].seconds + 11644473600ll) * UINT64_C(10000000) +
                             times[i].nanos / 100;
            values[i] = (FILETIME){(DWORD)ticks, (DWORD)(ticks >> 32)};
        }
    }
    if (!status && !SetFileTime(handle, NULL, args[0], args[1])) status = error_from_win32(GetLastError());
    CloseHandle(handle);
    return status;
}

static int change_mode(HANDLE handle, uint64_t mode)
{
    if (!VFS_PERMISSIONS) return -LINUX_EOPNOTSUPP;
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(handle, &info))
        return error_from_win32(GetLastError());
    struct win7_permissions permissions;
    int status = read_permissions(handle, info.dwFileAttributes, &permissions);
    if (status) return status;
    if (permissions.uid != WIN7_GUEST_UID) return -LINUX_EPERM;
    permissions.mode = (uint32_t)mode & 07777;
    if (permissions.gid != WIN7_GUEST_GID) permissions.mode &= ~02000u;
    return error_from_win32(win7_metadata_write(handle, &permissions));
}

static int change_owner(HANDLE handle, uint32_t uid, uint32_t gid)
{
    if (!VFS_PERMISSIONS) return -LINUX_EOPNOTSUPP;
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(handle, &info)) return error_from_win32(GetLastError());
    struct win7_permissions permissions;
    int status = read_permissions(handle, info.dwFileAttributes, &permissions);
    if (status) return status;
    if (permissions.uid != WIN7_GUEST_UID || (uid != UINT32_MAX && uid != permissions.uid) ||
        (gid != UINT32_MAX && gid != permissions.gid && gid != WIN7_GUEST_GID))
        return -LINUX_EPERM;
    if (gid != UINT32_MAX) permissions.gid = gid;
    if (!(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
        (uid != UINT32_MAX || gid != UINT32_MAX)) {
        permissions.mode &= ~04000u;
        if (permissions.mode & 0010) permissions.mode &= ~02000u;
    }
    return error_from_win32(win7_metadata_write(handle, &permissions));
}

static int chmod_path(int32_t dirfd, const char *path, uint64_t mode)
{
    if (!VFS_WRITE) return -LINUX_EROFS;
    char guest[MAX_PATH];
    wchar_t host[MAX_PATH];
    int status = resolve(dirfd, path, guest, host);
    if (status) return status;
    HANDLE handle = path_handle(host, FILE_READ_ATTRIBUTES | FILE_WRITE_EA, OPEN_EXISTING);
    if (handle == INVALID_HANDLE_VALUE) return error_from_win32(GetLastError());
    status = change_mode(handle, mode);
    CloseHandle(handle);
    return status;
}

struct file_view {
    void *base;
    SIZE_T size;
    HANDLE section, file;
    uint64_t offset, device, inode;
    DWORD initial_protection;
};
static struct file_view views[WIN7_VIEW_COUNT];

bool win7_vfs_shared_futex_key(uintptr_t address, struct win7_futex_key *key)
{
    for (unsigned i = 0; i < WIN7_VIEW_COUNT; ++i) {
        const struct file_view *view = &views[i];
        uintptr_t base = (uintptr_t)view->base;
        if (view->section && address >= base && address - base < view->size) {
            *key = (struct win7_futex_key){view->device, view->inode, view->offset + address - base};
            return true;
        }
    }
    return false;
}

static int map_shared_view(struct file_view *view)
{
    LARGE_INTEGER offset = {.QuadPart = view->offset};
    SIZE_T size = view->size;
    enum { ViewUnmap = 2 };
    ULONG allocation = view->base ? 0 : MEM_TOP_DOWN;
    NTSTATUS status = map_section(view->section, GetCurrentProcess(), &view->base, 0, 0, &offset,
                                  &size, ViewUnmap, allocation, view->initial_protection);
    return status < 0 ? error_from_win32(directory_status_to_error(status)) : 0;
}

int win7_vfs_prepare_fork(HANDLE supervisor, struct win7_exec_image *image,
                          struct win7_file **sockets)
{
    int result = export_descriptors(supervisor, image, sockets, true);
    if (result) return result;
    HANDLE self = GetCurrentProcess();
    for (unsigned i = 0; i < WIN7_VIEW_COUNT; ++i) {
        const struct file_view *view = &views[i];
        if (!view->section) continue;
        if (!DuplicateHandle(self, view->section, supervisor, &image->shared_views[i].section,
                             0, TRUE, DUPLICATE_SAME_ACCESS) ||
            (view->file && !DuplicateHandle(self, view->file, supervisor, &image->shared_views[i].file,
                                           0, TRUE, DUPLICATE_SAME_ACCESS)))
            return error_from_win32(GetLastError());
    }
    return 0;
}

bool win7_vfs_fork_save(struct win7_fork_memory *memory)
{
    if (!win7_fork_memory_write(memory, views, sizeof(views))) return false;
    for (unsigned i = 0; i < WIN7_VIEW_COUNT; ++i) {
        const struct file_view *view = &views[i];
        if (view->base && !win7_fork_memory_save_region(memory, (uintptr_t)view->base,
                                                       view->size, !view->section))
            return false;
    }
    return true;
}

bool win7_vfs_fork_load(struct win7_fork_memory *memory, const struct win7_exec_image *image)
{
    if (!win7_fork_memory_read(memory, views, sizeof(views))) return false;
    for (unsigned i = 0; i < WIN7_VIEW_COUNT; ++i) {
        struct file_view *view = &views[i];
        uintptr_t base = (uintptr_t)view->base;
        if (!base) continue;
        bool shared = view->section != NULL;
        if (shared) {
            view->section = image->shared_views[i].section;
            view->file = image->shared_views[i].file;
            if (!view->section || map_shared_view(view) || (uintptr_t)view->base != base) return false;
        }
        if (!win7_fork_memory_load_region(memory, base, view->size, !shared)) return false;
    }
    return true;
}

bool win7_vfs_mapping_contains(uintptr_t address, uint64_t length, bool private_only)
{
    for (unsigned i = 0; i < sizeof(views) / sizeof(views[0]); ++i) {
        uintptr_t base = (uintptr_t)views[i].base;
        if (base && (!private_only || !views[i].section) && address >= base && address - base <= views[i].size &&
            length <= views[i].size - (address - base))
            return true;
    }
    return false;
}

static DWORD guest_protection(uint64_t prot)
{
    if (prot & 4) return PAGE_EXECUTE_READ;
    return prot & 2 ? PAGE_READWRITE : prot & 1 ? PAGE_READONLY : PAGE_NOACCESS;
}

int64_t win7_vfs_remap_anonymous(uint64_t address, uint64_t size, uint64_t prot)
{
    if (!size || size > UINT64_MAX - 4095 || (address & 4095) || prot > 3)
        return -LINUX_EINVAL;
    size = (size + 4095) & ~4095ull;
    if (!win7_vfs_mapping_contains(address, size, true)) return -LINUX_EINVAL;
    DWORD old;
    if (!VirtualProtect((void *)address, size, PAGE_READWRITE, &old)) return -12;
    win7_forget_fs_sites(address, size);
    uint8_t *bytes = (void *)address;
    for (uint64_t i = 0; i < size; ++i) bytes[i] = 0;
    return VirtualProtect(bytes, size, guest_protection(prot), &old) ? (int64_t)address : -12;
}

static int64_t copy_file_view(uint64_t fd, HANDLE file, void *base, uint64_t size,
                             uint64_t offset, uint64_t prot)
{
    uint64_t done = 0;
    while (done < size) {
        uint64_t remaining = size - done;
        uint64_t chunk = remaining > 0x7ffff000u ? 0x7ffff000u : remaining;
        int64_t n = positioned_io(fd, (char *)base + done, chunk, offset + done, false);
        if (n < 0) return n;
        if (!n) break;
        done += n;
    }
    if ((prot & 4) && !win7_patch_elf_mapping(file, base, offset, size)) {
        win7_forget_fs_sites((uintptr_t)base, size);
        return -8;
    }
    DWORD old;
    return VirtualProtect(base, size, guest_protection(prot), &old) ? (intptr_t)base : -12;
}

static struct file_view *unused_view(void)
{
    for (unsigned i = 0; i < WIN7_VIEW_COUNT; ++i)
        if (!views[i].base) return &views[i];
    return NULL;
}

static int64_t create_shared_view(HANDLE file, SIZE_T size, uint64_t offset, uint64_t prot,
                                   bool writable)
{
    struct file_view *entry = unused_view();
    if (!entry) return -LINUX_ENOMEM;
    size_t section_size = file == INVALID_HANDLE_VALUE ? size : 0;
    struct file_view view = {
        .size = size, .offset = offset, .initial_protection = writable ? PAGE_READWRITE : PAGE_READONLY,
    };
    if (file == INVALID_HANDLE_VALUE) {
        view.device = UINT64_MAX;
        view.inode = win7_process_shared_mapping_id();
    } else {
        BY_HANDLE_FILE_INFORMATION info;
        if (!GetFileInformationByHandle(file, &info)) return error_from_win32(GetLastError());
        view.device = info.dwVolumeSerialNumber;
        view.inode = ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow;
    }
    view.section = CreateFileMappingW(file, NULL, view.initial_protection,
                                      (DWORD)(section_size >> 32), (DWORD)section_size, NULL);
    if (!view.section) return error_from_win32(GetLastError());
    int result = map_shared_view(&view);
    DWORD old;
    if (!result && !VirtualProtect(view.base, size, guest_protection(prot), &old))
        result = error_from_win32(GetLastError());
    HANDLE self = GetCurrentProcess();
    if (!result && file != INVALID_HANDLE_VALUE &&
        !DuplicateHandle(self, file, self, &view.file, 0, FALSE, DUPLICATE_SAME_ACCESS))
        result = error_from_win32(GetLastError());
    if (result) {
        if (view.base) UnmapViewOfFile(view.base);
        CloseHandle(view.section);
        return result;
    }
    *entry = view;
    return (intptr_t)view.base;
}

int64_t win7_vfs_map_shared_anonymous(uint64_t size, uint64_t protection)
{
    if (!size || size > INT64_MAX - 4095 || protection > 3) return -LINUX_EINVAL;
    return create_shared_view(INVALID_HANDLE_VALUE, (size + 4095) & ~4095ull, 0, protection, true);
}

int64_t win7_vfs_mmap(uint64_t hint, uint64_t size, uint64_t prot, uint64_t flags,
                      uint64_t fd, uint64_t offset)
{
    if (!size || size > UINTPTR_MAX - 4095 || offset > INT64_MAX || (offset & 4095) ||
        (prot & ~7ull) || (prot & 6) == 6 ||
        (flags != 1 && flags != 2 && flags != 0x12) || (flags == 1 && (prot & 4)))
        return -LINUX_EINVAL;
    PIN_FILE(file, fd);
    if (!file) return -LINUX_EBADF;
    if (file->directory || GetFileType(file->handle) != FILE_TYPE_DISK) return -LINUX_EINVAL;
    uint64_t mode = file->flags & LPR_LINUX_O_ACCMODE;
    if (mode == LPR_LINUX_O_WRONLY || (flags == 1 && (prot & 2) && mode == LPR_LINUX_O_RDONLY))
        return -LINUX_EACCES;
    SIZE_T rounded = (size + 4095) & ~(SIZE_T)4095;
    if (rounded > INT64_MAX || offset > INT64_MAX - rounded) return -LINUX_EINVAL;
    if (flags == 0x12) {
        if ((hint & 4095) || !win7_vfs_mapping_contains(hint, rounded, true))
            return -LINUX_EINVAL;
        DWORD old;
        if (!VirtualProtect((void *)hint, rounded, PAGE_READWRITE, &old)) return -12;
        win7_forget_fs_sites(hint, rounded);
        uint8_t *bytes = (void *)hint;
        for (uint64_t j = 0; j < rounded; ++j) bytes[j] = 0;
        return copy_file_view(fd, file->handle, bytes, rounded, offset, prot);
    }
    if (flags == 1) {
        SYSTEM_INFO system;
        GetSystemInfo(&system);
        if (offset % system.dwAllocationGranularity) return -LINUX_EINVAL;
        LARGE_INTEGER length;
        if (!GetFileSizeEx(file->handle, &length)) return error_from_win32(GetLastError());
        if (offset > (uint64_t)length.QuadPart || size > (uint64_t)length.QuadPart - offset)
            return -LINUX_EINVAL;
        return create_shared_view(file->handle, rounded, offset, prot, mode == LPR_LINUX_O_RDWR);
    }
    struct file_view *view = unused_view();
    if (!view) return -LINUX_ENOMEM;
    void *base = VirtualAlloc(NULL, rounded, MEM_TOP_DOWN | MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!base) return -LINUX_ENOMEM;
    int64_t result = copy_file_view(fd, file->handle, base, rounded, offset, prot);
    if (result < 0) {
        win7_forget_fs_sites((uintptr_t)base, rounded);
        VirtualFree(base, 0, MEM_RELEASE);
        return result;
    }
    *view = (struct file_view){.base = base, .size = rounded};
    return (intptr_t)base;
}

static struct file_view *view_overlapping(uint64_t address, uint64_t size)
{
    if (!size || size > UINTPTR_MAX - address) return NULL;
    for (unsigned i = 0; i < sizeof(views) / sizeof(views[0]); ++i) {
        uintptr_t base = (uintptr_t)views[i].base;
        if (base && address < base + views[i].size && address + size > base)
            return &views[i];
    }
    return NULL;
}

bool win7_vfs_munmap(uint64_t address, uint64_t size, int64_t *result)
{
    struct file_view *view = view_overlapping(address, size);
    if (!view) return false;
    uintptr_t base = (uintptr_t)view->base;
    uint64_t rounded = size <= UINTPTR_MAX - 4095 ? (size + 4095) & ~4095ull : 0;
    if ((address & 4095) || !rounded || address < base ||
        rounded > view->size - (address - base)) {
        *result = -LINUX_EINVAL;
        return true;
    }
    if (address != base || rounded != view->size) {
        *result = view->section ? -LINUX_EINVAL :
            VirtualFree((void *)(uintptr_t)address, rounded, MEM_DECOMMIT)
            ? 0 : error_from_win32(GetLastError());
        return true;
    }
    BOOL ok = view->section ? UnmapViewOfFile(view->base) : VirtualFree(view->base, 0, MEM_RELEASE);
    *result = ok ? 0 : error_from_win32(GetLastError());
    if (ok) {
        win7_forget_fs_sites(base, view->size);
        if (view->section) CloseHandle(view->section);
        if (view->file) CloseHandle(view->file);
        *view = (struct file_view){0};
    }
    return true;
}

static int sync_view(uint64_t address, uint64_t size, uint64_t flags)
{
    if (address & 4095 || flags & ~7ull || (flags & 5) == 5) return -LINUX_EINVAL;
    if (!size) return 0;
    struct file_view *view = view_overlapping(address, size);
    if (!view) return -12;
    uintptr_t base = (uintptr_t)view->base;
    if (address < base || size > view->size - (address - base)) return -12;
    if (!view->file) return 0;
    if (!FlushViewOfFile((const void *)address, size)) return error_from_win32(GetLastError());
    if ((flags & 4) && !FlushFileBuffers(view->file) && GetLastError() != ERROR_ACCESS_DENIED)
        return error_from_win32(GetLastError());
    return 0;
}

static int statx_path(int32_t dirfd, const char *path, uint64_t flags,
                      uint64_t mask, lpr_linux_statx_t *out)
{
    if (!out) return -LINUX_EFAULT;
    if (mask & 0x80000000u || (flags & 0x6000) == 0x6000) return -LINUX_EINVAL;
    lpr_linux_stat_t st;
    int status = stat_path(dirfd, path, &st, flags & ~UINT64_C(0x6800));
    if (status) return status;
    *out = (lpr_linux_statx_t) {
        .stx_mask = 0x7ff, .stx_blksize = st.st_blksize, .stx_nlink = st.st_nlink,
        .stx_uid = st.st_uid, .stx_gid = st.st_gid, .stx_mode = st.st_mode,
        .stx_ino = st.st_ino, .stx_size = st.st_size, .stx_blocks = st.st_blocks,
        .stx_atime = {st.st_atime_sec, st.st_atime_nsec, 0},
        .stx_ctime = {st.st_ctime_sec, st.st_ctime_nsec, 0},
        .stx_mtime = {st.st_mtime_sec, st.st_mtime_nsec, 0},
        .stx_dev_minor = st.st_dev,
    };
    return 0;
}

static int volume_stat(lpr_linux_statfs_t *out)
{
    if (!out) return -LINUX_EFAULT;
    wchar_t drive[] = {VFS_ROOT[0], L':', L'\\', 0}, filesystem[32];
    DWORD serial, max_name, flags;
    ULARGE_INTEGER available, size, free_bytes;
    if (!GetVolumeInformationW(drive, NULL, 0, &serial, &max_name, &flags,
                               filesystem, sizeof(filesystem) / sizeof(filesystem[0])) ||
        !GetDiskFreeSpaceExW(drive, &available, &size, &free_bytes))
        return error_from_win32(GetLastError());
    *out = (lpr_linux_statfs_t) {
        .f_type = lstrcmpiW(filesystem, L"NTFS") == 0 ? 0x5346544e :
                  lstrcmpiW(filesystem, L"CDFS") == 0 ? 0x9660 : 0,
        .f_bsize = 4096, .f_blocks = size.QuadPart / 4096,
        .f_bfree = free_bytes.QuadPart / 4096, .f_bavail = available.QuadPart / 4096,
        .f_fsid = {serial, 0}, .f_namelen = max_name, .f_frsize = 4096,
        .f_flags = (!VFS_WRITE || (flags & FILE_READ_ONLY_VOLUME)) ? 1 : 0,
    };
    return 0;
}

static int64_t terminal_ioctl(uint64_t fd, uint64_t command, void *argument)
{
    enum { TCGETS = 0x5401, TCSETS = 0x5402, TCSETSW = 0x5403, TCSETSF = 0x5404, TIOCGPGRP = 0x540f, TIOCSPGRP = 0x5410, TIOCGWINSZ = 0x5413,
           LINUX_FIONREAD = 0x541b };
    PIN_FILE(file, fd);
    if (!file) return -LINUX_EBADF;
    if (file->guest_pipe && command == LINUX_FIONREAD) {
        if (!win7_guest_memory(argument, sizeof(int32_t), true)) return -LINUX_EFAULT;
        struct pipe_local_info info;
        int result = pipe_info(file->handle, &info);
        if (result) return result;
        *(int32_t *)argument = info.readable;
        return 0;
    }
    DWORD mode;
    if (file->socket || file->eventfd || !GetConsoleMode(file->handle, &mode)) return -25;
    if (command == TIOCGPGRP || command == TIOCSPGRP) {
        bool set = command == TIOCSPGRP;
        if (!win7_guest_memory(argument, sizeof(int32_t), !set)) return -LINUX_EFAULT;
        int64_t foreground = win7_process_terminal_group(0, false);
        if (foreground < 0) return foreground;
        int32_t *group = argument;
        if (!set) {
            *group = foreground;
            return 0;
        }
        if (foreground != win7_process_get_group(0, false) &&
            !win7_signal_blocked_or_ignored(LPR_LINUX_SIGTTOU)) {
            int64_t result = win7_kill(0, 0, LPR_LINUX_SIGTTOU, false);
            return result < 0 ? result : -4;
        }
        return win7_process_terminal_group(*group, true);
    }
    if (command >= TCGETS && command <= TCSETSF) {
        struct win7_termios *settings = argument;
        bool get = command == TCGETS;
        if (!win7_process_console_input()) return -25;
        if (!win7_guest_memory(settings, sizeof(*settings), get)) return -LINUX_EFAULT;
        if (get) {
            struct win7_termios current;
            win7_console_settings(&current, false);
            *settings = current;
            return 0;
        }
        /* Console writes are synchronous, so there is no deferred output
           to drain for TCSETSW or TCSETSF. */
        struct win7_termios next = *settings;
        return win7_console_set_settings(&next, command == TCSETSF);
    }
    if (command == TIOCGWINSZ) {
        uint16_t size[4] = {0};
        if (!win7_guest_memory(argument, sizeof(size), true)) return -LINUX_EFAULT;
        CONSOLE_SCREEN_BUFFER_INFO info;
        HANDLE output = file->tty_output ? file->tty_output : GetStdHandle(STD_OUTPUT_HANDLE);
        if (!GetConsoleScreenBufferInfo(output, &info)) return error_from_win32(GetLastError());
        size[0] = info.srWindow.Bottom - info.srWindow.Top + 1;
        size[1] = info.srWindow.Right - info.srWindow.Left + 1;
        __builtin_memcpy(argument, size, sizeof(size));
        return 0;
    }
    return -25;
}

int64_t win7_vfs_ppoll(void *fds, uint64_t count, void *time, const uint64_t *mask,
                       uint64_t sigsetsize, struct win7_syscall_frame *frame)
{
    struct linux_timespec *timeout = time;
    uint64_t deadline = UINT64_MAX;
    uint64_t start = GetTickCount64();
    struct linux_timespec duration = {0};
    if (mask && sigsetsize != sizeof(*mask)) return -LINUX_EINVAL;
    if (mask && !win7_guest_memory(mask, sizeof(*mask), false)) return -LINUX_EFAULT;
    if (timeout) {
        if (!win7_guest_memory(timeout, sizeof(*timeout), false)) return -LINUX_EFAULT;
        duration = *timeout;
        if (duration.seconds < 0 || duration.nanos < 0 || duration.nanos >= 1000000000)
            return -LINUX_EINVAL;
        uint64_t ms = (duration.nanos + 999999) / 1000000;
        deadline = (uint64_t)duration.seconds > (UINT64_MAX - start - ms - 1) / 1000
            ? UINT64_MAX - 1 : start + (uint64_t)duration.seconds * 1000 + ms;
    }
    uint64_t saved_mask = mask ? win7_replace_signal_mask(*mask) : 0;
    int result;
    for (;;) {
        uint64_t now = GetTickCount64();
        uint64_t left = deadline > now ? deadline - now : 0;
        DWORD delay = deadline == UINT64_MAX ? INFINITE : left >= INFINITE ? INFINITE - 1 : (DWORD)left;
        result = poll_files(fds, count, delay);
        now = GetTickCount64();
        if (result == 0 && delay == INFINITE - 1 && now < deadline) continue;
        bool pending = win7_signal_pending();
        if (result == 0 && pending) result = -4;
        if (timeout && win7_guest_memory(timeout, sizeof(*timeout), true)) {
            uint64_t elapsed = now - start;
            int64_t seconds = duration.seconds - (int64_t)(elapsed / 1000);
            int64_t nanos = duration.nanos - (int64_t)(elapsed % 1000) * 1000000;
            if (nanos < 0) {
                --seconds;
                nanos += 1000000000;
            }
            *timeout = seconds >= 0 ? (struct linux_timespec){seconds, nanos} : (struct linux_timespec){0};
        }
        if (result == -4 || (mask && pending)) {
            frame->result = (uint64_t)result;
            win7_deliver_temporary_mask_signal((uintptr_t)frame, mask ? &saved_mask : NULL);
            if (result == -4) continue;
        }
        break;
    }
    if (mask) win7_replace_signal_mask(saved_mask);
    return result;
}

int64_t win7_vfs_syscall(uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    switch (nr) {
    case LPR_LINUX_SYS_PIPE:
    case LPR_LINUX_SYS_PIPE2:
        return create_pipe((void *)a, nr == LPR_LINUX_SYS_PIPE2 ? b : 0);
    case LPR_LINUX_SYS_IOCTL:
        return terminal_ioctl(a, b, (void *)c);
    case LPR_LINUX_SYS_SOCKET: {
        int64_t native = win7_socket_create(a, b, c);
        if (native < 0) return native;
        uint64_t flags = LPR_LINUX_O_RDWR | (b & (LPR_LINUX_O_CLOEXEC | LPR_LINUX_O_NONBLOCK));
        return install_socket(native, flags, NULL, -1);
    }
    case LPR_LINUX_SYS_CONNECT:
    case LPR_LINUX_SYS_SHUTDOWN:
    case LPR_LINUX_SYS_GETPEERNAME:
    case LPR_LINUX_SYS_GETSOCKNAME:
    case LPR_LINUX_SYS_GETSOCKOPT:
    case LPR_LINUX_SYS_SETSOCKOPT:
    case LPR_LINUX_SYS_SENDTO:
    case LPR_LINUX_SYS_SENDMSG:
    case LPR_LINUX_SYS_RECVMSG:
    case LPR_LINUX_SYS_RECVFROM: {
        lpr_fd_pin_t pin;
        if (a >= FD_COUNT || lpr_fd_table_pin(&VFS_FDS, a, &pin) != 0) return -LINUX_EBADF;
        struct win7_file *file = pin.state;
        int64_t result = file->socket
            ? win7_socket_call(nr, (uintptr_t)file->handle, b, c, d, e, f,
                              (__atomic_load_n(file_status_flags(file), __ATOMIC_ACQUIRE) &
                               LPR_OFD_NONBLOCK) != 0)
            : -88;
        lpr_fd_drop_t drop;
        lpr_fd_table_unpin(&VFS_FDS, &pin, &drop);
        discard_file(&drop);
        return result;
    }
    case 284: /* eventfd */
        return create_eventfd(a, 0);
    case 290: /* eventfd2 */
        return create_eventfd(a, b);
    case LPR_LINUX_SYS_POLL:
        return win7_vfs_poll_until((void *)a, b, (int32_t)c < 0 ? UINT64_MAX :
                                   GetTickCount64() + (uint32_t)c);
    case LPR_LINUX_SYS_STATFS: {
        lpr_linux_stat_t st;
        int status = stat_path(LINUX_AT_FDCWD, (const char *)a, &st, 0);
        return status ? status : volume_stat((void *)b);
    }
    case LPR_LINUX_SYS_FSTATFS: {
        PIN_FILE(file, a);
        if (!file) return -LINUX_EBADF;
        if (file->socket || file->eventfd || GetFileType(file->handle) != FILE_TYPE_DISK)
            return -LINUX_EINVAL;
        return volume_stat((void *)b);
    }
    case LPR_LINUX_SYS_STAT:
        return stat_path(LINUX_AT_FDCWD, (const char *)a, (lpr_linux_stat_t *)b, 0);
    case LPR_LINUX_SYS_FSTAT:
        return stat_fd(a, (lpr_linux_stat_t *)b);
    case LPR_LINUX_SYS_NEWFSTATAT:
        return stat_path((int32_t)a, (const char *)b, (lpr_linux_stat_t *)c, d);
    case LPR_LINUX_SYS_OPEN:
        return open_fd(LINUX_AT_FDCWD, (const char *)a, b, c);
    case LPR_LINUX_SYS_OPENAT:
        return open_fd((int32_t)a, (const char *)b, c, d);
    case LPR_LINUX_SYS_READ:
    case LPR_LINUX_SYS_WRITE:
        return io(a, (void *)b, c, nr == LPR_LINUX_SYS_WRITE);
    case LPR_LINUX_SYS_CLOSE: {
        struct win7_vfs *vfs = current_vfs();
        AcquireSRWLockExclusive(&vfs->fd_lock);
        lpr_fd_drop_t drop;
        int result = a >= FD_COUNT ? -1 : lpr_fd_table_close(&vfs->table, a, &drop);
        ReleaseSRWLockExclusive(&vfs->fd_lock);
        if (result) return -LINUX_EBADF;
        discard_file(&drop);
        return 0;
    }
    case LPR_LINUX_SYS_DUP:
        return duplicate_fd(a, 0, 0, false);
    case LPR_LINUX_SYS_DUP2:
        return duplicate_fd(a, b, 0, true);
    case LPR_LINUX_SYS_DUP3:
        if (a == b || (c & ~LPR_LINUX_O_CLOEXEC)) return -LINUX_EINVAL;
        return duplicate_fd(a, b, c ? LPR_FD_ENTRY_CLOEXEC : 0, true);
    case LPR_LINUX_SYS_FCNTL:
        return file_control(a, b, c);
    case LPR_LINUX_SYS_LSEEK:
        return seek_fd(a, (int64_t)b, c);
    case LPR_LINUX_SYS_PREAD64:
    case LPR_LINUX_SYS_PWRITE64:
        return positioned_io(a, (void *)b, c, (int64_t)d, nr == LPR_LINUX_SYS_PWRITE64);
    case LPR_LINUX_SYS_READV:
    case LPR_LINUX_SYS_WRITEV:
        return vector_io(a, (const struct linux_iovec *)b, c, nr == LPR_LINUX_SYS_WRITEV);
    case LPR_LINUX_SYS_FTRUNCATE:
        return truncate_fd(a, (int64_t)b);
    case LPR_LINUX_SYS_FSYNC:
    case LPR_LINUX_SYS_FDATASYNC: {
        PIN_FILE(file, a);
        if (!file) return -LINUX_EBADF;
        HANDLE handle = file->handle;
        if (GetFileType(handle) != FILE_TYPE_DISK) return -LINUX_EINVAL;
        return FlushFileBuffers(handle) ? 0 : error_from_win32(GetLastError());
    }
    case LPR_LINUX_SYS_FCHDIR:
        return fchange_directory(a);
    case LPR_LINUX_SYS_CHDIR:
        return change_directory((const char *)a);
    case LPR_LINUX_SYS_GETCWD: {
        char cwd[MAX_PATH] = "/";
        int status = cwd_name(cwd);
        if (status) return status;
        size_t size = path_length(cwd) + 1;
        if (!a) return -LINUX_EFAULT;
        if (b < size) return -LINUX_ERANGE;
        char *buffer = (void *)a;
        for (size_t i = 0; i < size; ++i) buffer[i] = cwd[i];
        return size;
    }
    case LPR_LINUX_SYS_STATX:
        return statx_path((int32_t)a, (const char *)b, c, d, (lpr_linux_statx_t *)e);
    case LPR_LINUX_SYS_MSYNC:
        return sync_view(a, b, c);
    case LPR_LINUX_SYS_ACCESS:
    case LPR_LINUX_SYS_FACCESSAT:
    case LPR_LINUX_SYS_FACCESSAT2: {
        bool at = nr != LPR_LINUX_SYS_ACCESS;
        uint64_t mode = at ? c : b;
        if ((mode & ~7ull) || (nr == LPR_LINUX_SYS_FACCESSAT2 && (d & ~0x300ull)))
            return -LINUX_EINVAL;
        lpr_linux_stat_t st;
        int status = stat_path(at ? (int32_t)a : LINUX_AT_FDCWD,
                               (const char *)(at ? b : a), &st, d & LINUX_AT_SYMLINK_NOFOLLOW);
        if (status) return status;
        if ((mode & 2) && !VFS_WRITE) return -LINUX_EROFS;
        struct win7_permissions permissions = {st.st_mode, st.st_uid, st.st_gid};
        return check_permissions(&permissions, mode);
    }
    case LPR_LINUX_SYS_LSTAT:
        return stat_path(LINUX_AT_FDCWD, (const char *)a, (lpr_linux_stat_t *)b, LINUX_AT_SYMLINK_NOFOLLOW);
    case LPR_LINUX_SYS_GETDENTS64:
        return list_directory(a, (void *)b, c);
    case LPR_LINUX_SYS_MKDIR:
        return change_path(LPR_LINUX_SYS_MKDIRAT, LINUX_AT_FDCWD, (const char *)a, b);
    case LPR_LINUX_SYS_UNLINK:
    case LPR_LINUX_SYS_RMDIR:
        return change_path(LPR_LINUX_SYS_UNLINKAT, LINUX_AT_FDCWD, (const char *)a,
                           nr == LPR_LINUX_SYS_RMDIR ? 0x200 : 0);
    case LPR_LINUX_SYS_MKDIRAT:
    case LPR_LINUX_SYS_UNLINKAT:
        return change_path(nr, (int32_t)a, (const char *)b, c);
    case LPR_LINUX_SYS_RENAME:
    case LPR_LINUX_SYS_LINK:
        return rename_or_link(nr == LPR_LINUX_SYS_RENAME, LINUX_AT_FDCWD, (const char *)a,
                              LINUX_AT_FDCWD, (const char *)b, 0);
    case LPR_LINUX_SYS_RENAMEAT:
    case LPR_LINUX_SYS_LINKAT:
        return rename_or_link(nr == LPR_LINUX_SYS_RENAMEAT, (int32_t)a, (const char *)b,
                              (int32_t)c, (const char *)d, nr == LPR_LINUX_SYS_LINKAT ? e : 0);
    case LPR_LINUX_SYS_SYMLINK:
        return symlink_path((const char *)a, LINUX_AT_FDCWD, (const char *)b);
    case LPR_LINUX_SYS_SYMLINKAT:
        return symlink_path((const char *)a, (int32_t)b, (const char *)c);
    case LPR_LINUX_SYS_READLINK:
        return readlink_path(LINUX_AT_FDCWD, (const char *)a, (char *)b, c);
    case LPR_LINUX_SYS_READLINKAT:
        return readlink_path((int32_t)a, (const char *)b, (char *)c, d);
    case LPR_LINUX_SYS_UTIMENSAT:
        return update_times((int32_t)a, (const char *)b, (const struct linux_timespec *)c, d);
    case LPR_LINUX_SYS_CHOWN:
    case LPR_LINUX_SYS_LCHOWN:
    case LPR_LINUX_SYS_FCHOWN:
    case LPR_LINUX_SYS_FCHOWNAT: {
        if (!VFS_WRITE) return -LINUX_EROFS;
        bool at = nr == LPR_LINUX_SYS_FCHOWNAT;
        uint32_t uid = at ? c : b, gid = at ? d : c;
        uint64_t flags = at ? e : nr == LPR_LINUX_SYS_LCHOWN ? LINUX_AT_SYMLINK_NOFOLLOW : 0;
        if (flags & ~(LINUX_AT_SYMLINK_NOFOLLOW | LINUX_AT_EMPTY_PATH)) return -LINUX_EINVAL;
        const char *path = (const void *)(at ? b : a);
        if (nr != LPR_LINUX_SYS_FCHOWN && !path) return -LINUX_EFAULT;
        HANDLE handle;
        DWORD access = FILE_READ_ATTRIBUTES | FILE_READ_EA | FILE_WRITE_EA;
        if (nr == LPR_LINUX_SYS_FCHOWN || ((flags & LINUX_AT_EMPTY_PATH) && !*path && (int32_t)a != LINUX_AT_FDCWD)) {
            PIN_FILE(file, a);
            if (!file) return -LINUX_EBADF;
            handle = ReOpenFile(file->handle, access, sharing, FILE_FLAG_BACKUP_SEMANTICS);
        } else {
            char guest[MAX_PATH];
            wchar_t host[MAX_PATH];
            if (!*path && (flags & LINUX_AT_EMPTY_PATH)) path = ".";
            int status = resolve_inner(at ? (int32_t)a : LINUX_AT_FDCWD, path, guest, host,
                                       !(flags & LINUX_AT_SYMLINK_NOFOLLOW), 0);
            if (status) return status;
            handle = path_handle(host, access, OPEN_EXISTING);
        }
        if (handle == INVALID_HANDLE_VALUE) return error_from_win32(GetLastError());
        int status = change_owner(handle, uid, gid);
        CloseHandle(handle);
        return status;
    }
    case LPR_LINUX_SYS_CHMOD:
        return chmod_path(LINUX_AT_FDCWD, (const char *)a, b);
    case LPR_LINUX_SYS_FCHMODAT:
        return chmod_path((int32_t)a, (const char *)b, c);
    case LPR_LINUX_SYS_FCHMOD: {
        if (!VFS_WRITE) return -LINUX_EROFS;
        PIN_FILE(file, a);
        if (!file) return -LINUX_EBADF;
        HANDLE handle = file->handle;
        HANDLE copy = ReOpenFile(handle, FILE_READ_ATTRIBUTES | FILE_READ_EA | FILE_WRITE_EA,
                                 sharing, FILE_FLAG_BACKUP_SEMANTICS);
        if (copy == INVALID_HANDLE_VALUE) return error_from_win32(GetLastError());
        int status = change_mode(copy, b);
        CloseHandle(copy);
        return status;
    }
    default:
        return -LINUX_ENOSYS;
    }
}
