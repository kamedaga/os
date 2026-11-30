#ifndef PACHA_ABI_H
#define PACHA_ABI_H

/* Internal completion waits defer signals; timeout and teardown still apply. */
#define PACHA_WAIT_UNINTERRUPTIBLE (1ull << 1)

#ifndef __ASSEMBLER__
#include <stdint.h>
/* Native u32 descriptors need a wider signed carrier so all valid numbers
 * remain distinct from negative userspace errors and the -1 sentinel. */
typedef int64_t pacha_fd_t;
#endif

#define PACHA_SYSCALL_OK 0
#define PACHA_SYSCALL_ERR_INVALID 1
#define PACHA_SYSCALL_ERR_NOT_READY 2
#define PACHA_SYSCALL_ERR_ALLOC 3
#define PACHA_SYSCALL_ERR_MAP 4
#define PACHA_SYSCALL_ERR_EMPTY 5
#define PACHA_SYSCALL_ERR_CLOSED 6
/* RAX = -4096, RDX = absent user VA. Read that VA in user mode, then retry. */
#define PACHA_SYSCALL_ERR_PAGER_ABSENT (-4096L)

/* Native FUTEX_WAIT returns EMPTY only when its timer expires. */
#define PACHA_FUTEX_WAIT_TIMED_OUT_STATUS PACHA_SYSCALL_ERR_EMPTY
/* Wake count is separate from wait status; uncertain wakes are not retryable. */
#define PACHA_FUTEX_WAKE_WAIT_UNPERFORMED UINT64_MAX

#define PACHA_ERR_INVALID (-PACHA_SYSCALL_ERR_INVALID)
#define PACHA_ERR_NOT_READY (-PACHA_SYSCALL_ERR_NOT_READY)
#define PACHA_ERR_ALLOC (-PACHA_SYSCALL_ERR_ALLOC)
#define PACHA_ERR_MAP (-PACHA_SYSCALL_ERR_MAP)
#define PACHA_ERR_EMPTY (-PACHA_SYSCALL_ERR_EMPTY)
#define PACHA_ERR_CLOSED (-PACHA_SYSCALL_ERR_CLOSED)

/* This slot is reserved in every build; only -Dkernel-log-ring makes it readable. */
#define PACHA_KERNEL_LOG_SYSCALL_READ 2
#define PACHA_KERNEL_LOG_READ_MAX_BYTES 1024u
#ifndef __ASSEMBLER__
struct pacha_kernel_log_read {
    uint64_t reserved0, cursor, limit, reserved;
    uint64_t next_cursor, oldest_cursor, written, dropped, overrun;
    uint8_t bytes[PACHA_KERNEL_LOG_READ_MAX_BYTES];
};
_Static_assert(sizeof(struct pacha_kernel_log_read) == 1096,
    "kernel log read ABI layout mismatch");
#endif

#define PACHA_PROCESS_SYSCALL_CREATE 3
#define PACHA_PROCESS_SYSCALL_KILL 4
#define PACHA_PROCESS_SYSCALL_WAIT 5
#define PACHA_PROCESS_SYSCALL_EXIT 6
#define PACHA_THREAD_SYSCALL_CREATE 7
#define PACHA_THREAD_SYSCALL_START 8
#define PACHA_THREAD_SYSCALL_CONTEXT 9
#define PACHA_THREAD_SYSCALL_KILL 10
#define PACHA_THREAD_SYSCALL_WAIT 11
#define PACHA_THREAD_SYSCALL_EXIT 12
#define PACHA_THREAD_SYSCALL_SIGNAL 13
#define PACHA_PROCESS_SYSCALL_SIGNAL 14
#define PACHA_PROCESS_SYSCALL_SIGNAL_CTL 15
#define PACHA_PROCESS_SYSCALL_STOP 16
#define PACHA_PROCESS_SYSCALL_CONTINUE 17
#define PACHA_THREAD_SYSCALL_SET_FS_BASE 18
#define PACHA_THREAD_SYSCALL_SET_GS_BASE 19
#define PACHA_PROCESS_SYSCALL_CLONE 20
#define PACHA_PROCESS_SYSCALL_MAP 21
#define PACHA_PROCESS_SYSCALL_MAP_BATCH 22
#define PACHA_PROCESS_SYSCALL_UNMAP 23
#define PACHA_PROCESS_SYSCALL_EXEC_FROM 24
#define PACHA_PROCESS_SYSCALL_MEMORY_BARRIER 25

#define PACHA_PROCESS_CLONE_CURRENT_THREAD (1ull << 0)
#define PACHA_PROCESS_CLONE_USER_FRAME (1ull << 1)
#define PACHA_PROCESS_SELF_FD UINT32_MAX
/* FD_DUP self observation/notification capability; distinct from PROCESS_SELF_FD. */
#define PACHA_THREAD_SELF_FD (UINT32_MAX - 1u)
#define PACHA_THREAD_EXIT_CLEAR_TID (1ull << 0)
#define PACHA_THREAD_CONTEXT_GET 0ull
#define PACHA_THREAD_CONTEXT_SET 1ull
#define PACHA_THREAD_CONTEXT_SIZE 1056ull
#define PACHA_PROCESS_MEMORY_BARRIER_FLAG_NONE 0ull
#define PACHA_PROCESS_MEMORY_BARRIER_KNOWN_FLAGS_MASK PACHA_PROCESS_MEMORY_BARRIER_FLAG_NONE

/* REGISTER consumes a copied descriptor. (0,0) scratch explicitly borrows
 * the interrupted stack. Nonzero scratch is native-thread private; consume
 * and leave it before exiting the inhibit ranges. No implicit fallback. */
#ifndef __ASSEMBLER__
struct pacha_signal_registration {
    uint64_t entry, inhibit_start, inhibit_end;
    uint64_t inhibit_secondary_start, inhibit_secondary_end;
    uint64_t scratch_base, scratch_size, flags;
};
#endif
#define PACHA_SIGNAL_REGISTRATION_PROCESS_OWNER 1ull
#define PACHA_PROCESS_SIGNAL_CTL_REGISTER 1ull
#define PACHA_PROCESS_SIGNAL_CTL_SET_MASK 2ull
#define PACHA_PROCESS_SIGNAL_CTL_RETURN 3ull
#define PACHA_PROCESS_SIGNAL_CTL_DELIVER_PENDING_FRAME 4ull
#define PACHA_PROCESS_SIGNAL_CTL_GET_TIMER 5ull
#define PACHA_PROCESS_SIGNAL_CTL_SET_TIMER 6ull
#define PACHA_PROCESS_SIGNAL_CTL_SET_THREAD_PENDING_HINT 7ull
#define PACHA_PROCESS_SIGNAL_CTL_SET_PENDING_HINT 8ull
#define PACHA_PROCESS_SIGNAL_CTL_REGISTER_FAULT 9ull
#define PACHA_PROCESS_SIGNAL_TIMER_STATE_SIGNO_OFFSET 0ull
#define PACHA_PROCESS_SIGNAL_TIMER_STATE_REMAINING_TICKS_OFFSET 8ull
#define PACHA_PROCESS_SIGNAL_TIMER_STATE_INTERVAL_TICKS_OFFSET 16ull
#define PACHA_PROCESS_SIGNAL_TIMER_STATE_SIZE 24ull
#define PACHA_PROCESS_SIGNAL_FRAME_MAGIC 0x5041434841534947ull
#define PACHA_PROCESS_SIGNAL_XSTATE_FEATURE_MASK 0x7ull
#define PACHA_PROCESS_SIGNAL_FRAME_SIZE 1024ull
#define PACHA_PROCESS_FAULT_FRAME_SIZE 1048ull
/* Header offsets: magic u64, size u32, signo u32, pkru u64, xstate_features u64. */
#define PACHA_PROCESS_SIGNAL_FRAME_SIZE_OFFSET 8ull
#define PACHA_PROCESS_SIGNAL_FRAME_SIGNO_OFFSET 12ull
#define PACHA_PROCESS_SIGNAL_FRAME_PKRU_OFFSET 16ull
#define PACHA_PROCESS_SIGNAL_FRAME_XSTATE_FEATURES_OFFSET 24ull
/* PROCESS_CREATE rdi flag; r9 = mask | (uint64_t)value << 32. A SYSCALL the
 * gate refuses never runs and returns SYSCALL_ERR_INVALID. */
#define PACHA_PROCESS_FLAG_SYSCALL_PKRU_GATE (1ull << 0)
/* Native fault error_code: CPU bits | report-only software reasons. */
#define PACHA_FAULT_ERROR_BACKING_UNAVAILABLE (1ull << 63)
#define PACHA_FAULT_ERROR_SOFTWARE_MASK PACHA_FAULT_ERROR_BACKING_UNAVAILABLE
#define PACHA_PROCESS_SIGNAL_RUNTIME_STACK_SIZE 4096ull

#define PACHA_PROCESS_CLONE_USER_FRAME_SIZE (18ull * 8ull)
#define PACHA_PROCESS_CLONE_USER_FRAME_R15_OFFSET (0ull * 8ull)
#define PACHA_PROCESS_CLONE_USER_FRAME_R14_OFFSET (1ull * 8ull)
#define PACHA_PROCESS_CLONE_USER_FRAME_R13_OFFSET (2ull * 8ull)
#define PACHA_PROCESS_CLONE_USER_FRAME_R12_OFFSET (3ull * 8ull)
#define PACHA_PROCESS_CLONE_USER_FRAME_RBP_OFFSET (4ull * 8ull)
#define PACHA_PROCESS_CLONE_USER_FRAME_RBX_OFFSET (5ull * 8ull)
#define PACHA_PROCESS_CLONE_USER_FRAME_R11_OFFSET (6ull * 8ull)
#define PACHA_PROCESS_CLONE_USER_FRAME_R10_OFFSET (7ull * 8ull)
#define PACHA_PROCESS_CLONE_USER_FRAME_R9_OFFSET (8ull * 8ull)
#define PACHA_PROCESS_CLONE_USER_FRAME_R8_OFFSET (9ull * 8ull)
#define PACHA_PROCESS_CLONE_USER_FRAME_RDI_OFFSET (10ull * 8ull)
#define PACHA_PROCESS_CLONE_USER_FRAME_RSI_OFFSET (11ull * 8ull)
#define PACHA_PROCESS_CLONE_USER_FRAME_RDX_OFFSET (12ull * 8ull)
#define PACHA_PROCESS_CLONE_USER_FRAME_RCX_OFFSET (13ull * 8ull)
#define PACHA_PROCESS_CLONE_USER_FRAME_RAX_OFFSET (14ull * 8ull)
#define PACHA_PROCESS_CLONE_USER_FRAME_RIP_OFFSET (15ull * 8ull)
#define PACHA_PROCESS_CLONE_USER_FRAME_RSP_OFFSET (16ull * 8ull)
#define PACHA_PROCESS_CLONE_USER_FRAME_RFLAGS_OFFSET (17ull * 8ull)

#define PACHA_PROCESS_MAP_ANYWHERE 0xffffffffffffffffull
#define PACHA_PROCESS_MAP_PRIVATE (1ull << 0)
#define PACHA_PROCESS_MAP_SHARED (1ull << 1)
/* Requires PRIVATE, vmo_fd == 0 and vmo_offset == 0; demand-zero pages. */
#define PACHA_PROCESS_MAP_ANONYMOUS (1ull << 2)
/* Explicit address only; not supported by PROCESS_MAP_BATCH. */
#define PACHA_PROCESS_MAP_REPLACE (1ull << 3)
/* Bits 8..11: pkey of the new mapping, as for PACHA_MMAP flags. */
#define PACHA_PROCESS_MAP_PKEY_SHIFT 8u
#define PACHA_PROCESS_MAP_PKEY_MASK (0xfull << PACHA_PROCESS_MAP_PKEY_SHIFT)
#define PACHA_PROCESS_MAP_BATCH_MAX_ENTRIES 32ull
#define PACHA_PROCESS_EXEC_FROM_NONE 0ull
#define PACHA_PROCESS_DEFAULT_STACK_SIZE 0x20000ull
#define PACHA_AT_BOOTSTRAP_FD 0x70000000ull

#define PACHA_RUNTIME_SYSCALL_GETPID 26
#define PACHA_RUNTIME_SYSCALL_GETTID 27
#define PACHA_RUNTIME_SYSCALL_SYSTEM_INFO 28
/* CLOCK_READ: RDI=id, RAX=status, RDX=ns; RDX is zero on errors. */
#define PACHA_RUNTIME_SYSCALL_CLOCK_READ 29
#define PACHA_RUNTIME_SYSCALL_CLOCK_GETTIME 30
#define PACHA_RUNTIME_SYSCALL_CLOCK_GETRES 31
/* CLOCK_PAGE_OPEN: returns a read-only clock page FD or a negative status. */
#define PACHA_RUNTIME_SYSCALL_CLOCK_PAGE_OPEN 32
#define PACHA_RUNTIME_SYSCALL_YIELD 33
#define PACHA_RUNTIME_SYSCALL_NANOSLEEP 34
#define PACHA_RUNTIME_SYSCALL_FUTEX_WAIT 35
#define PACHA_RUNTIME_SYSCALL_FUTEX_WAKE 36
#define PACHA_RUNTIME_SYSCALL_FUTEX_WAKE_WAIT 37
#define PACHA_RUNTIME_SYSCALL_FUTEX_REQUEUE 38
#define PACHA_RUNTIME_SYSCALL_FUTEX_WAKE_OP 39
/* Atomic update of key2 and conditional two-key wake; signed count or -status. */
#ifndef __ASSEMBLER__
struct pacha_futex_wake_op {
    uint32_t operation, operand, comparison, compare_operand;
};
#endif
#define PACHA_FUTEX_OP_SET 0u
#define PACHA_FUTEX_OP_ADD 1u
#define PACHA_FUTEX_OP_OR 2u
#define PACHA_FUTEX_OP_AND_NOT 3u
#define PACHA_FUTEX_OP_XOR 4u
#define PACHA_FUTEX_CMP_EQ 0u
#define PACHA_FUTEX_CMP_NE 1u
#define PACHA_FUTEX_CMP_LT 2u
#define PACHA_FUTEX_CMP_LE 3u
#define PACHA_FUTEX_CMP_GT 4u
#define PACHA_FUTEX_CMP_GE 5u
#define PACHA_RUNTIME_SYSCALL_FUTEX_PI 40
/* Fourth argument of FUTEX_PI. With both TID fields zero, owner words
 * use native thread IDs. The optional pair transposes those two IDs in
 * userspace owner words only, without changing native thread authority. */
#define PACHA_FUTEX_PI_PRIVATE_KEY 1ull
#define PACHA_FUTEX_PI_TID_MASK 0x3fffffffull
#define PACHA_FUTEX_PI_GUEST_TID_SHIFT 2u
#define PACHA_FUTEX_PI_LEADER_TID_SHIFT 32u
#define PACHA_RUNTIME_SYSCALL_GETRANDOM 41
#define PACHA_RUNTIME_SYSCALL_SYSTEM_CONTROL 42
#define PACHA_SYSTEM_POWER_OFF 1
#define PACHA_SYSTEM_REBOOT 2
/* Boot owner only. RSI contains Unix seconds and RDX nanoseconds. */
#define PACHA_SYSTEM_SET_REALTIME 3

/* Read-only clock page layout; see kernel/abi/runtime_abi.zig. A reader
 * accepts ns = ns_origin + (kvmclock(pv0) - pv_origin) only from a stable,
 * even-version pv0 snapshot with ns <= ceiling_ns, returns max(ns, floor_ns),
 * and only if fast is still 1 afterwards; otherwise it uses CLOCK_READ. */
#define PACHA_CLOCK_PAGE_SIZE 4096
#define PACHA_CLOCK_PAGE_FAST_OFFSET 0
#define PACHA_CLOCK_PAGE_PV_ORIGIN_OFFSET 8
#define PACHA_CLOCK_PAGE_NS_ORIGIN_OFFSET 16
#define PACHA_CLOCK_PAGE_FLOOR_NS_OFFSET 24
#define PACHA_CLOCK_PAGE_CEILING_NS_OFFSET 32
#define PACHA_CLOCK_PAGE_PV0_OFFSET 64
#define PACHA_CLOCK_PAGE_PV_VERSION_OFFSET 0
#define PACHA_CLOCK_PAGE_PV_TSC_TIMESTAMP_OFFSET 8
#define PACHA_CLOCK_PAGE_PV_SYSTEM_TIME_OFFSET 16
#define PACHA_CLOCK_PAGE_PV_MULTIPLIER_OFFSET 24
#define PACHA_CLOCK_PAGE_PV_SHIFT_OFFSET 28
#define PACHA_CLOCK_PAGE_PV_FLAGS_OFFSET 29
#define PACHA_CLOCK_PAGE_PV_STABLE_FLAG 1
#define PACHA_FD_SYSCALL_TABLE 43
#define PACHA_FD_SYSCALL_CLOSE 44
#define PACHA_FD_SYSCALL_DUP 45
#define PACHA_FD_SYSCALL_GET_INFO 46
#define PACHA_FD_SYSCALL_SET_FLAGS 47
#define PACHA_FD_SYSCALL_READ 48
#define PACHA_FD_SYSCALL_WRITE 49
#define PACHA_FD_SYSCALL_READV 50
#define PACHA_FD_SYSCALL_WRITEV 51
#define PACHA_FD_SYSCALL_FCNTL 52
#define PACHA_FD_SYSCALL_POLL 53
#define PACHA_FD_SYSCALL_WAIT_MANY 54
#define PACHA_FD_WAIT_SET_REPLACE (1ull << 2)
#define PACHA_FD_WAIT_SET_REUSE (1ull << 3)
#define PACHA_FD_WAIT_SET_CLEAR (1ull << 4)
#define PACHA_FD_WAIT_SET_INVALIDATED (-7ll)
#define PACHA_FD_SYSCALL_IOCTL 55
#define PACHA_FD_SYSCALL_STAT 56
#define PACHA_FD_SYSCALL_EVENTFD_CREATE 57
#define PACHA_FD_SYSCALL_PIPE_CREATE 58
#define PACHA_FD_SYSCALL_TIMERFD_CREATE 59
#define PACHA_FD_SYSCALL_TIMERFD_SETTIME 60
#define PACHA_FD_SYSCALL_TIMERFD_GETTIME 61
#define PACHA_FD_SYSCALL_VMO_CREATE 62
#define PACHA_FD_SYSCALL_VMO_GROW 63
#define PACHA_FD_SYSCALL_VMO_DISCARD 64
#define PACHA_FD_SYSCALL_VMO_CACHE_POLICY 65
#define PACHA_VMO_CACHE_WB 0
#define PACHA_VMO_CACHE_UC_MINUS 1
#define PACHA_VMO_CACHE_UC 2
#define PACHA_VMO_CACHE_WC 3
#define PACHA_FD_SYSCALL_VMO_CREATE_PAGE_VIEW 66
#define PACHA_FD_SYSCALL_VMO_REFRESH_PAGE_VIEW 67
/* PAGE_VIEW only: UINT64_MAX indices are unavailable borrowed backing. */
#define PACHA_VMO_PAGE_VIEW_SPARSE (1ull << 4)
#define PACHA_VMO_PAGE_VIEW_HOLE UINT64_MAX
#define PACHA_FD_SYSCALL_VMO_COLLECT_DIRTY 68
#define PACHA_FD_SYSCALL_VMO_REVOKE 69
#define PACHA_PAGER_SYSCALL_PORT_CREATE 70
#define PACHA_PAGER_SYSCALL_ATTACH 71
#define PACHA_PAGER_SYSCALL_WAIT 72
#define PACHA_PAGER_SYSCALL_SUPPLY 73
#define PACHA_PAGER_SYSCALL_FAIL 74
#define PACHA_VM_SYSCALL_QUERY 75
#define PACHA_VM_SYSCALL_MMAP 76
#define PACHA_VM_SYSCALL_MUNMAP 77
#define PACHA_VM_SYSCALL_MPROTECT 78
#define PACHA_VM_SYSCALL_MREMAP 79
#define PACHA_VM_SYSCALL_MADVISE 80
#define PACHA_VM_MADV_POPULATE_READ 22
#define PACHA_VM_MADV_POPULATE_WRITE 23
#define PACHA_IPC_SYSCALL_ENDPOINT_CREATE 81
#define PACHA_IPC_SYSCALL_CHANNEL_CREATE 82
#define PACHA_IPC_SYSCALL_SEND 83
#define PACHA_IPC_SYSCALL_RECV 84
#define PACHA_IPC_SYSCALL_CALL 85
#define PACHA_IPC_SYSCALL_REPLY 86
#define PACHA_IPC_SYSCALL_REPLY_RECV 87
#define PACHA_IPC_SYSCALL_REPLY_EXTRACT 88
#define PACHA_IPC_SYSCALL_RECV_WAIT 89
#define PACHA_IPC_SYSCALL_NOTIFY 90
#define PACHA_IPC_SYSCALL_NOTIFY_WAIT 91
#define PACHA_IPC_NOTIFY_WAIT_NOTIFY_PEER (1ull << 0)
#define PACHA_CAPSULE_SYSCALL_QUERY 92
#define PACHA_CAPSULE_SYSCALL_PLATFORM_ENUMERATE 93
#define PACHA_CAPSULE_SYSCALL_PLATFORM_CLAIM 94
#define PACHA_CAPSULE_SYSCALL_IO_READ 95
#define PACHA_CAPSULE_SYSCALL_IO_WRITE 96
#define PACHA_CAPSULE_SYSCALL_DERIVE_MMIO 97
#define PACHA_CAPSULE_SYSCALL_DERIVE_DMA_BUFFER 98
#define PACHA_CAPSULE_SYSCALL_DERIVE_DMA_MAPPING 99
#define PACHA_CAPSULE_SYSCALL_DERIVE_DMA_MAPPING_PAGES 100
#define PACHA_CAPSULE_SYSCALL_DERIVE_DMA_MAPPING_FROM_BUFFER 101
#define PACHA_CAPSULE_SYSCALL_DMA_SET_ENABLED 102
#define PACHA_CAPSULE_SYSCALL_DERIVE_IRQ 103
#define PACHA_CAPSULE_SYSCALL_IRQ_ROUTE 104
#define PACHA_CAPSULE_SYSCALL_IRQ_SET_MASK 105
#define PACHA_CAPSULE_SYSCALL_IRQ_POLL 106
#define PACHA_CAPSULE_SYSCALL_IRQ_QUIESCE 107
#define PACHA_CAPSULE_SYSCALL_IRQ_RETIRE 108
#define PACHA_CAPSULE_SYSCALL_PCI_ENUMERATE 109
#define PACHA_CAPSULE_SYSCALL_PCI_CLAIM 110
#define PACHA_CAPSULE_SYSCALL_PCI_CONFIG_READ 111
#define PACHA_CAPSULE_SYSCALL_PCI_CONFIG_WRITE 112
#define PACHA_CAPSULE_SYSCALL_PCI_BAR_INFO 113
#define PACHA_CAPSULE_SYSCALL_DMA_POOL_CREATE 114

#ifndef __ASSEMBLER__
typedef struct pacha_vm_mapping_info {
    uint64_t start, size, prot, flags, offset;
} pacha_vm_mapping_info_t;
#if defined(__cplusplus)
static_assert(sizeof(pacha_vm_mapping_info_t) == 40, "native mapping metadata layout");
#else
_Static_assert(sizeof(pacha_vm_mapping_info_t) == 40, "native mapping metadata layout");
#endif

/* Bootstrap-only: high word PCI INT_PIN, low word exclusive firmware GSI. */
#define PACHA_IOCTL_INTEL_OPREGION_SNAPSHOT UINT64_C(0x50410301)
#define PACHA_IOCTL_INTEL_OPREGION_OUTPUTS UINT64_C(0x50410302)
struct pacha_intel_opregion_outputs {
    uint32_t didl[8], did2[7], cadl[8], ready;
};
#define PACHA_INTEL_OPREGION_BYTES 8192u
#define PACHA_IOCTL_PCI_BIND_INTX UINT64_C(0x50410300)
#define PACHA_IOCTL_GPIO_BIND_IRQ UINT64_C(0x50410205)
#define PACHA_IOCTL_GPIO_WINDOWS UINT64_C(0x50410204)
#define PACHA_IOCTL_ACPI_RESERVE_GPIO UINT64_C(0x50410203)
struct pacha_gpio_windows {
    uint64_t count;
    struct { uint64_t start, bytes; } windows[5];
};
#define PACHA_IOCTL_ACPI_MMIO_READ UINT64_C(0x50410201)
#define PACHA_IOCTL_ACPI_MMIO_WRITE UINT64_C(0x50410202)
struct pacha_acpi_mmio_access { uint64_t region, length, reservation, reserved_length, address, width, value, mask; };
#define PACHA_IOCTL_ACPI_NVS_READ UINT64_C(0x50410200)
struct pacha_acpi_nvs_read { uint64_t region, length, address, width, value; };
#define PACHA_IOCTL_TASK_USAGE UINT64_C(0x50410001)
#define PACHA_TASK_USAGE_CPU_VALID (1ull << 0)
#define PACHA_TASK_USAGE_MEMORY_VALID (1ull << 1)
#define PACHA_TASK_USAGE_THREADS_VALID (1ull << 2)
#define PACHA_TASK_USAGE_STARTED_VALID (1ull << 3)
#define PACHA_CLOCK_PROCESS_EXECUTION 2ull
#define PACHA_CLOCK_THREAD_EXECUTION 3ull
#define PACHA_CLOCK_CPU_EXECUTION_BASE (1ull << 32)
typedef struct pacha_task_usage {
    uint64_t execution_ns, virtual_bytes, resident_ram_bytes, resident_device_bytes;
    uint64_t thread_count, started_monotonic_ns, valid;
} pacha_task_usage_t;

typedef struct pacha_system_info {
    uint64_t total_usable_memory_bytes;
    uint64_t free_memory_bytes;
    uint64_t online_cpu_count;
    uint64_t reserved;
} pacha_system_info_t;

_Static_assert(sizeof(pacha_system_info_t) == 32, "pacha_system_info size");
#endif

#define PACHA_CAPSULE_DMA_MAPPING_MAX_PAGES 512

#define PACHA_FD_RIGHT_INSPECT (1ull << 0)
#define PACHA_FD_RIGHT_DUP (1ull << 1)
#define PACHA_FD_RIGHT_TRANSFER (1ull << 2)
#define PACHA_FD_RIGHT_WAIT (1ull << 3)
#define PACHA_FD_RIGHT_POLL (1ull << 4)
#define PACHA_FD_RIGHT_SET_FLAGS (1ull << 5)
#define PACHA_FD_RIGHT_CLOSE (1ull << 6)
#define PACHA_FD_RIGHT_SEND (1ull << 7)
#define PACHA_FD_RIGHT_RECV (1ull << 8)
#define PACHA_FD_RIGHT_CALL (1ull << 9)
#define PACHA_FD_RIGHT_ACCEPT (1ull << 10)
#define PACHA_FD_RIGHT_BIND (1ull << 11)
#define PACHA_FD_RIGHT_ENDPOINT_SIGNAL (1ull << 12)
#define PACHA_FD_RIGHT_MAP_READ (1ull << 13)
#define PACHA_FD_RIGHT_MAP_WRITE (1ull << 14)
#define PACHA_FD_RIGHT_MAP_EXEC (1ull << 15)
#define PACHA_FD_RIGHT_PAGER_ATTACH (1ull << 19)
#define PACHA_FD_RIGHT_PAGER_FAULT (1ull << 20)
#define PACHA_FD_RIGHT_RESIZE (1ull << 16)
#define PACHA_FD_RIGHT_CACHE_POLICY (1ull << 17)
#define PACHA_FD_RIGHT_SHARE (1ull << 18)
#define PACHA_FD_RIGHT_SPAWN (1ull << 21)
#define PACHA_FD_RIGHT_START (1ull << 22)
#define PACHA_FD_RIGHT_KILL (1ull << 23)
#define PACHA_FD_RIGHT_PROCESS_SIGNAL (1ull << 27)
#define PACHA_FD_RIGHT_DEBUG (1ull << 24)
#define PACHA_FD_RIGHT_MAP_INTO (1ull << 25)
#define PACHA_FD_RIGHT_SET_CONTEXT (1ull << 26)
#define PACHA_FD_RIGHT_QUERY (1ull << 28)
#define PACHA_FD_RIGHT_CONFIG_READ (1ull << 29)
#define PACHA_FD_RIGHT_CONFIG_WRITE (1ull << 30)
#define PACHA_FD_RIGHT_CONTROLLER_WRITE (1ull << 31)
#define PACHA_FD_RIGHT_DERIVE_MMIO (1ull << 32)
#define PACHA_FD_RIGHT_DERIVE_DMA (1ull << 33)
#define PACHA_FD_RIGHT_DERIVE_IRQ (1ull << 34)
#define PACHA_FD_RIGHT_MMIO_MAP_READ (1ull << 35)
#define PACHA_FD_RIGHT_MMIO_MAP_WRITE (1ull << 36)
#define PACHA_FD_RIGHT_CPU_READ (1ull << 37)
#define PACHA_FD_RIGHT_CPU_WRITE (1ull << 38)
#define PACHA_FD_RIGHT_DMA_READ (1ull << 39)
#define PACHA_FD_RIGHT_DMA_WRITE (1ull << 40)
#define PACHA_FD_RIGHT_IRQ_WAIT (1ull << 41)
#define PACHA_FD_RIGHT_IRQ_ACK (1ull << 42)
#define PACHA_FD_RIGHT_BUS_MASTER (1ull << 43)
#define PACHA_FD_RIGHT_READ (1ull << 44)
#define PACHA_FD_RIGHT_WRITE (1ull << 45)
#define PACHA_FD_RIGHT_REVOKE (1ull << 46)

#define PACHA_FD_KIND_PROCESS 1
#define PACHA_FD_KIND_THREAD 2
#define PACHA_FD_KIND_EVENT 3
#define PACHA_FD_KIND_VMO 4
#define PACHA_FD_KIND_ENDPOINT 5
#define PACHA_FD_KIND_CHANNEL 6
#define PACHA_FD_KIND_REPLY 7
#define PACHA_FD_KIND_DEVICE 8
#define PACHA_FD_KIND_PLATFORM_DEVICE 9
#define PACHA_FD_KIND_MMIO_REGION 10
#define PACHA_FD_KIND_DMA_BUFFER 11
#define PACHA_FD_KIND_DMA_MAPPING 12
#define PACHA_FD_KIND_IRQ 13
#define PACHA_FD_KIND_TIMER 14
#define PACHA_FD_KIND_SERIAL 15
#define PACHA_FD_KIND_PIPE 16
#define PACHA_FD_KIND_PAGER_PORT 17

/* VMO fd_info.extra with INSPECT: lifetime snapshot, not a lease.
 * Object refs include FDs/queued IPC; native refs include object/VMAs/views.
 * Zero means unavailable. Serialize owner-side reference creation before
 * using an exclusive snapshot to drop a cache reference (never revoke). */
#define PACHA_VMO_INFO_OBJECT_REFS_MASK 0xffffffffull
#define PACHA_VMO_INFO_NATIVE_REFS_SHIFT 32

#define PACHA_MMAP_FIXED (1ull << 0)
#define PACHA_MMAP_FIXED_NOREPLACE (1ull << 1)
#define PACHA_MMAP_PRIVATE (1ull << 2)
#define PACHA_MMAP_SHARED (1ull << 3)
#define PACHA_MMAP_ANONYMOUS (1ull << 4)
#define PACHA_MMAP_NORESERVE (1ull << 5)
#define PACHA_MMAP_PKEY_SHIFT 8
#define PACHA_MMAP_PKEY_MASK (0xfull << PACHA_MMAP_PKEY_SHIFT)
#define PACHA_PROT_READ (1ull << 0)
#define PACHA_PROT_WRITE (1ull << 1)
#define PACHA_PROT_EXEC (1ull << 2)

#define PACHA_FD_FCNTL_GET_FLAGS 1
#define PACHA_FD_FCNTL_SET_FLAGS 2
#define PACHA_FD_FCNTL_DUP 3

#define PACHA_FD_FLAG_CLOEXEC (1u << 0)
#define PACHA_FD_FLAG_NONBLOCK (1u << 1)
#define PACHA_FD_FLAG_INHERIT (1u << 2)
#define PACHA_FD_FLAG_PRIVATE (1u << 3)
/* VMO_CREATE only: zero-filled pages are allocated on access; faults can OOM. */
#define PACHA_VMO_CREATE_ZERO_ON_DEMAND (1u << 4)
#define PACHA_VMO_CREATE_PAGER (1u << 5)
/* Create-only self-AS current-thread snapshot, strict PRIVATE|CLOEXEC,
 * size=rights=0. Old kernels reject this unknown bit before allocation.
 * Not inherited by fork/exec; shared read-only mappings only. No ABI version. */
#define PACHA_VMO_CREATE_CURRENT_THREAD_PAGE (1u << 6)
#define PACHA_THREAD_PAGE_MAGIC UINT64_C(0x5041434854485244)
#define PACHA_THREAD_PAGE_HEADER_BYTES 64u
#define PACHA_THREAD_PAGE_SLOT_BYTES 64u
/* Eight u64 header words: magic,total_bytes,capacity,stride,enabled,
 * owner_cookie,reserved[2]. Slots at byte64: seq,current(native TID),reserved[6].
 * CPU slots are TSC_AUX values. Departed CPU slots can be stale: this interface
 * identifies the reader itself, not other running threads. Accept only ordered
 * same-CPU/nonzero-even-equal-seq reads with enabled=1 both before and after.
 * seq advances on every user return; max odd permanently closes the slot. */



#define PACHA_PAGER_EVENT_FAULT 1u
#define PACHA_PAGER_EVENT_VMO_RELEASE 2u
/* A WAIT wake returns 2 with no event consumed; call PAGER_WAIT again. */
#define PACHA_PAGER_WAIT_RETRY_STATUS 2u
#define PACHA_PAGER_ACCESS_READ 1u
#define PACHA_PAGER_ACCESS_WRITE 2u
#define PACHA_PAGER_ACCESS_EXECUTE 4u
#define PACHA_PAGER_FAIL_IO 1u
#define PACHA_PAGER_FAIL_EOF_OR_TRUNCATE 2u
#define PACHA_PAGER_FAIL_PAGER_DEAD 3u
#define PACHA_PAGER_MAX_SUPPLY_BYTES (512u * 1024u)

#ifndef __ASSEMBLER__
struct pacha_pager_event {
    uint32_t kind, flags;
    uint64_t key, vmo_generation, request_id, page_offset;
    uint32_t page_length, access;
};
struct pacha_pager_supply {
    uint64_t key, vmo_generation, request_id, source_fd;
    uint64_t source_offset, target_offset, length;
};
_Static_assert(sizeof(struct pacha_pager_event) == 48, "pager event ABI");
_Static_assert(sizeof(struct pacha_pager_supply) == 56, "pager supply ABI");
#endif

#define PACHA_FD_EVENT_READABLE (1ull << 0)
#define PACHA_FD_EVENT_WRITABLE (1ull << 1)
#define PACHA_FD_EVENT_ERROR (1ull << 2)
#define PACHA_FD_EVENT_HANGUP (1ull << 3)

#define PACHA_FD_WAIT_FOREVER UINT64_MAX
#define PACHA_PIPE_BUFFER_BYTES 4096ull
#define PACHA_PIPE_BUF 4096ull
#define PACHA_TIMERFD_CLOCK_MONOTONIC 1
#define PACHA_TIMERFD_ABSTIME (1ull << 0)

#ifndef __ASSEMBLER__
struct pacha_vmo_discard_range { uint64_t first_page; uint64_t page_count; };
#endif

#endif
