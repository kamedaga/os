#ifndef WIN7_LPR_PROCESS_IMAGE_H
#define WIN7_LPR_PROCESS_IMAGE_H

#include <stdbool.h>
#include <stdint.h>
#include <winsock2.h>
#include <windows.h>
#include <personality/linux_signal.h>

enum { WIN7_FD_COUNT = 64, WIN7_VIEW_COUNT = 64, WIN7_EXEC_ARGUMENT_BYTES = 2 * 1024 * 1024 };
enum { WIN7_MAX_PENDING_SIGNALS = 4096 };
enum win7_exec_fd_kind {
    WIN7_EXEC_FD_CLOSED, WIN7_EXEC_FD_FILE, WIN7_EXEC_FD_CONSOLE, WIN7_EXEC_FD_DUP,
    WIN7_EXEC_FD_EVENTFD, WIN7_EXEC_FD_SOCKET,
};
enum { WIN7_EXEC_FD_HANDLES = 4 };

struct win7_exec_fd {
    enum win7_exec_fd_kind kind;
    uint32_t flags;
    uint32_t index;
    bool directory, guest_pipe;
    HANDLE handles[WIN7_EXEC_FD_HANDLES];
    WSAPROTOCOL_INFOW socket_info;
};

struct win7_exec_image {
    HANDLE executable, fork_section;
    size_t fork_size;
    uintptr_t fork_set_tid, fork_clear_tid;
    wchar_t host[MAX_PATH], root[MAX_PATH], cwd[MAX_PATH];
    char execfn[MAX_PATH];
    bool read_only, profile, veh_only, has_sockets;
    uint32_t mask;
    uint64_t signal_mask, ignored_signals;
    uint32_t thread_pending, process_pending;
    lpr_linux_siginfo_t pending[WIN7_MAX_PENDING_SIGNALS];
    struct win7_exec_fd fds[WIN7_FD_COUNT];
    struct { HANDLE section, file; } shared_views[WIN7_VIEW_COUNT];
    HANDLE child_records;
    uint32_t child_count;
    uint32_t argc, envc, used;
    char strings[WIN7_EXEC_ARGUMENT_BYTES];
};

#endif
