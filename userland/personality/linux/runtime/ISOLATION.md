# Isolated LPR (`/lib/pacha/lpr/isolated.so`)

The `isolated` variant makes LPR a security boundary on CPUs with PKU. It is
selected per exec (`pacha-run --lpr isolated`, `/etc/pacha/lpr.conf`, or a
parent that runs isolated); the `default` variant is unchanged.

Capabilities stay the first enforcement layer: the kernel checks every native
FD operation, so breaking LPR never creates authority the process does not
hold. Isolation adds the guarantee that every Linux syscall of the guest goes
through LPR and that the guest cannot modify LPR. That is the precondition for
LPR-enforced policy such as seccomp.

## Mechanism

Two pieces, one in the kernel and one here.

- Kernel (already implemented, `kernel/abi/process_abi.zig`,
  `process_flag_syscall_pkru_gate`): filed creates the process with a SYSCALL
  gate `(PKRU & mask) == value`, `mask = 3 << 2K`, `value = 0`. A SYSCALL
  executed while pkey K is closed is not dispatched and returns
  `syscall_err_invalid`; nothing else happens. The gate is fixed at creation,
  inherited by clone and kept by exec.
- LPR (this variant): every byte LPR can write is tagged with pkey K. The guest
  runs with K closed (`LPR_ISOLATION_GUEST_PKRU`), LPR with K open
  (`LPR_ISOLATION_TRUSTED_PKRU`). The only instructions that open K are the
  WRPKRU gates in LPR text, and the guest's executable memory never contains
  the WRPKRU encoding.

XCR0 does not contain the PKRU component (`signal_xstate_feature_mask = 0x7`),
so XRSTOR cannot load PKRU; WRPKRU is the only user instruction that changes
it. Kernel-written PKRU comes only from RETURN frames, which only LPR can issue
(the gate denies the guest every native syscall).

## Address-space layout

All constants are in `personality/lpr_image_abi.h`.

| Range | pkey | Contents |
|---|---|---|
| `[0, 4 KiB)` | K | zpoline page, R+X. Execute-only for the guest: a guest NULL read faults |
| `[4 KiB, 64 KiB)` | – | unmapped low guard |
| `[64 KiB, 1 MiB)` | 0 | PROT_NONE low reservation (`LPR_ISOLATION_LOW_RESERVE_VA`): the kernel's placement wraps to low addresses, so this keeps it from placing anything below the guest range |
| `[1 MiB, LPR_ISOLATION_GUEST_END)` | 0 | guest memory; the only range a guest pointer may name |
| `[LPR_ISOLATION_GUEST_END, LPR_ISOLATION_WINDOW_BASE)` | 0 | PROT_NONE guard reservation (4 GiB) |
| `[LPR_ISOLATION_WINDOW_BASE, LPR_ISOLATION_WINDOW_END)` | K | LPR window: the runtime image at its base, then every LPR-private mapping |
| `[LPR_ISOLATION_WINDOW_END, user top)` | 0 | PROT_NONE tail reservation |

filed loads the image at `LPR_ISOLATION_WINDOW_BASE` with pkey K for every
segment and, before the process starts, reserves the low range, the guard, the
rest of the window and the tail (`lpr_exec_reserve_isolation_layout`).
Afterwards the kernel cannot place a mapping outside the guest range on its
own.

Inside LPR, every native VM call goes through one of two paths
(`lpr_isolation.c`):

- Runtime-private memory: an unplaced native MMAP (`lpr_pacha_syscall6` with
  address 0) becomes `lpr_isolation_private_map`, which replaces a piece of the
  window reservation (FIXED, pkey K); a MUNMAP in the window gives it back as
  PROT_NONE with pkey K. The window never has a hole the kernel could fill.
- Guest-visible memory (`lpr_guest_vm_mmap`, `_munmap`, `_mremap`, used by the
  Linux mmap, brk and DRM paths): ranges must lie in the guest range; an
  unusable hint is dropped as Linux does, a FIXED one fails.

`lpr_isolation_admit` runs before every handler and refuses, as Linux would
for an address outside the process, every munmap, mremap, mprotect, msync,
madvise, mlock, munlock, mlock2, mbind, remap_file_pages or mincore that
touches anything outside the guest range.

`lpr_guest_range_ok(p, n)` is the check: `LPR_LOW_USER_MIN_VA <= p` and
`p + n - 1 < LPR_ISOLATION_GUEST_END`. Because the guest range is a single
interval with a 4 GiB unmapped guard above it, a linear access that starts in
it faults in the guard before it reaches the window, so a pointer whose length
is only known later (a string, a handler's own bound) is safe once its start is
checked.

## Gates

A gate is `xor %ecx,%ecx; xor %edx,%edx; mov $V,%eax; wrpkru; cmp $V,%eax;
jne lpr_isolation_violation`. Jumping to the WRPKRU with another EAX reaches the
violation, which terminates the process. Jumping to it with EAX = V executes the
code that follows the gate, so that code must be safe for an arbitrary entry
state: it validates every register it trusts before the first access through
it.

The build checks the image (`linux/check-lpr-wrpkru.sh`, POST_BUILD): every
`0F 01 EF` at any byte offset must be such a gate whose `jne` reaches
`lpr_isolation_violation`, or the violation's own WRPKRU (`xor %eax,%eax`
first, so it only closes K before exiting). The default variant must contain
none.

- Syscall entry (`lpr_syscall_entry`): the zpoline call already wrote the
  return address at `[rsp-8]`; the entry moves RDX to R11 and pushes RAX and RCX
  under the guest PKRU, so a guest RSP that names LPR memory faults before the
  gate. After the gate, RSP is checked against the guest range (16 bytes below
  it) before those words are read back, `cld` is executed, and the rest of the
  entry runs on an LPR stack with RFLAGS reset to 0x202. Only the same 16
  bytes below the guest RSP as in the default variant are written, so the red
  zone is kept. RFLAGS is not preserved across the syscall (as in the default
  variant). The clock fast path runs after the gate.
- Exits to the guest (`lpr_isolation_frame_exit`, used by the syscall return,
  signal handler start, sigreturn resume and clone and fork children): with K
  open the result and the return address are written to the 16 bytes below
  the guest RSP (checked against the guest range), the guest RDX is kept in
  R11, then `lpr_isolation_guest_exit` runs the exit gate, restores RDX, pops
  RAX and the return address and jumps. A JMP to the guest with K open never
  happens; R11 returns RFLAGS, so no LPR address leaks through a scratch
  register. A clone child stack outside the guest range ends the process
  there.
- Native signal and fault entries: the kernel does not change PKRU for them,
  so they begin with an entry gate. The frame is on a stack inside the window,
  which only the kernel and LPR can write. After the gate,
  `LPR_ISOLATION_DELIVERY_SLOT` checks that RDI equals RSP and is the delivery
  address the kernel uses for this kind of entry on the current thread (from
  the thread's entry context: `async_frame`, or `fault_frame` from the fault
  stack registration) and that the frame's magic is set; the prepare code
  clears the magic once it has read the frame. A forged jump to the entry
  therefore finds a foreign address or a consumed frame and terminates the
  process. The async signal restorer is `mov $15,%eax; jmp
  lpr_syscall_entry`, an ordinary rt_sigreturn through the gate.
- Signal-size RETURN frames are copied to an LPR local, the source magic is
  cleared and the copy's `pkru` is set to the guest value before the RETURN;
  every RETURN LPR issues for the guest carries `LPR_ISOLATION_GUEST_PKRU`.
- Thread starts (clone child, fork child, exec) begin with the PKRU the kernel
  gives a new thread, which has K open; the entries need no gate. A guest that
  jumps to them with K closed faults on its first LPR access.

## Faults

`lpr_isolated_fault` decides by the saved PKRU:

- K closed: the fault came from the guest, even when RIP is in LPR text or the
  zpoline page. The vsyscall page is redirected as before. Anything else
  becomes the usual Linux signal through the guest's handler.
- K open: an LPR fault. Only the recovery points that are part of the design
  (the mincore probe and the clock fast path) resume; anything else is
  reported and the process exits with the signal. A guest pointer that passed
  the checks below but names unmapped guest memory therefore ends the process
  instead of returning EFAULT, as in the default variant, where such an LPR
  fault is not recoverable either.

## Guest executable memory

- W^X: a page is never natively writable and executable at the same time.
  Guest RWX memory is emulated on top of this ("RWX memory" below). Shared
  mappings are never made executable, because another mapping of the same
  object could write them.
- Before a range becomes executable, every byte is scanned for `0F 01 EF`:
  - exec images of an isolated process in filed (`refuse_guest_wrpkru`, each
    run of executable pages of the main program and the interpreter as one
    byte stream; the exec fails with EACCES);
  - mmap and mprotect in LPR (`lpr_isolation_exec_protect`, with the VM lock
    held; mprotect takes it in the isolated variant). The range is made
    read-only first, so no other thread can write it during the scan, and the
    bytes adjacent to executable neighbours (found with the native VM QUERY)
    are scanned with it, so a sequence cannot be assembled across a mapping
    boundary. Executable file mappings come from filed's immutable snapshot
    VMOs, so a later write to the file cannot change them. The only occurrence that
  appears in the current rootfs outside native programs is a `0x0F` that
  ends one instruction followed by `ADD r/m32, r32` with ModRM `0xEF`
  (`libQt6Gui`, `librav1e`). When the decoder confirms that boundary, the
  ADD is re-encoded as `03 FD` (the same instruction, same length and flags).
  Any other occurrence fails the operation with EACCES. The scan result, not
  the decoder, is the security property: after rewriting, no `0F 01 EF`
  remains in the range.
- Shared executable mappings are refused (EACCES), also for read-only files,
  RWX included.

## RWX memory

JITs (HotSpot's startup PaX probe and its code cache, for example) map
private memory `PROT_READ|PROT_WRITE|PROT_EXEC`. LPR keeps a table of these
ranges (`lpr_isolation.c`, `rwx_range`) and maps each page natively either
RW or RX, switching on faults:

- mmap and mprotect with RWX record the range and map it RW. Any other mmap,
  mprotect, munmap or mremap of it removes the range from the table. A
  table without room (256 ranges) fails the call with ENOMEM, before any
  change, as Linux does at `max_map_count`.
- An instruction fetch from an RW page grants it RX through
  `lpr_isolation_exec_protect`, exactly as an mprotect to RX would be: the
  page is made read-only, then it and its boundaries with executable
  neighbours are scanned. A WRPKRU encoding makes the fetch a SIGSEGV, and
  the page stays unexecutable until a later fetch finds it clean.
- A write to an RX page, by the guest or by LPR itself, makes it RW. The
  native mprotect completes its TLB shootdown before it returns, so no CPU
  keeps the other permission.
- The kernel's own copies to user memory check the page and do not take
  that fault. Before a syscall, the RWX ranges its pointer arguments point
  into (`lpr_isolation_admit`), and the iovec, name and control buffers of
  the nested calls, are made RW. A thread that executes the same range
  while the syscall runs can make it RX again, and the copy then fails with
  EFAULT where Linux succeeds.
- `rwx_lock` is held across every native change of guest mappings and by
  the fault path, so a page changes state only with the table locked. Lock
  order: VM lock, DRM mapping lock, `rwx_lock`; fork takes it with the
  others and the child resets it.
- Switching splits the native VMAs, which the kernel does not merge again.
  mremap of RWX memory moves the native VMAs one after another, each to its
  offset in the target, and the last one takes the growth, so pages move
  without a copy and keep their backing, as Linux moves the single VMA.
- `/proc/self/maps` shows the ranges as `rwxp`.

Cost: each switch is a fault, the table lock, a native mprotect with its
shootdown, and for RX a scan of the page. Two threads that execute and write
the same page alternate it on every access.

## Guest pointers

The kernel copies user memory through the physical copy window, which does not
check PKRU. A guest pointer that LPR passes to the kernel, or dereferences
itself while K is open, must therefore name the guest range.

- Top-level arguments: `lpr_isolation_admit` has a table of the arguments that
  are always pointers, by syscall number, for the calls LPR implements, and
  checks the ones that are pointers only for some operations (ioctl and fcntl
  argument, clone's tid pointers by flag, futex timeout and second address by
  operation, arch_prctl GET_FS/GET_GS, prctl options that take a pointer,
  `PACHA_PR_EXEC_LPR`). A failing argument returns EFAULT before any handler.
  Integer arguments in those positions (an fcntl flag, an ioctl integer) never
  reach `LPR_ISOLATION_GUEST_END`, so the check never refuses them.
- Nested pointers: for readv, writev, sendmsg, recvmsg, sendmmsg and recvmmsg,
  `lpr_isolation_dispatch_nested` copies the iovec array, the msghdr or the
  mmsghdr array and their iovecs into runtime memory once, checks every
  pointer and length in the copy (name, control, every iovec), and runs the
  handler on the copy. recvmsg's outputs (name length, control length, flags)
  and the mmsghdr message lengths are written back. A later change of the
  guest's structures cannot reach the handler. As in Linux, sendmmsg and
  recvmmsg handle the messages before a bad one and return their count.
- execve: every argv and envp string pointer is checked when it is read, both
  when the vectors are measured and when they are copied.
- Structures that LPR reads once into a local and then bounds-checks (unix
  ancillary data, netlink messages) need no further check: their offsets are
  bounded by a length that was already checked.
- Signal delivery checks the frame range below the guest RSP (or the
  sigaltstack) before writing it; rt_sigreturn checks the guest frame it
  reads. `set_tid_address` and clone's tid pointers are checked when they are
  set, before LPR stores them.

`lpr_user_range_plausible` keeps its meaning (canonical, above the low guard)
because runtime code also passes runtime-local buffers to the same helpers;
the guest-range rule is applied where guest values enter.

## Guest protection keys

The guest cannot use WRPKRU, so `pkey_alloc` returns ENOSPC, `pkey_free`
returns EINVAL and `pkey_mprotect` accepts only pkey 0 or -1 (it behaves as
`mprotect`); guest mmap flags that carry a pkey are refused. Signal frames
and sigreturn always resume the guest with `LPR_ISOLATION_GUEST_PKRU`.

## seccomp

Only this variant offers seccomp (`lpr_seccomp.c`); the default variant has
no write boundary, so seccomp(2) is ENOSYS and PR_GET/SET_SECCOMP are EINVAL
there, as on a kernel without CONFIG_SECCOMP.

- Every guest syscall is decided first in `lpr_dispatch_syscall_frame`, and
  the vsyscall getcpu in the fault path, before any handler runs.
- Filters are verified, copied programs on read-only runtime pages; mode and
  chain are per thread in the thread's signal slot.
- clone copies the creator's chain, fork keeps the surviving thread's, and
  execve carries the caller's mode and chain in the manifest seccomp section;
  the new image verifies every program again and refuses to start otherwise.
  An exec into a variant that is not `isolated` / `isolated-*` is EPERM.
- TRAP delivers SIGSYS (SYS_SECCOMP); KILL_PROCESS, and KILL_THREAD of the
  last thread, end the process as killed by SIGSYS through the supervisor.
- NO_NEW_PRIVS is always 1, so an install never needs CAP_SYS_ADMIN.

Not provided: USER_NOTIF (no listener; NEW_LISTENER is EINVAL), TRACE events
(no tracer, so TRACE is ENOSYS), uprobes, and strict mode's TSC disable.
A syscall number zpoline cannot reach the entry with (513 and above, or
negative) faults instead of returning ENOSYS.

## Not covered

- LPR itself is in the trusted computing base; an LPR bug is a boundary bug.
- Side channels (Spectre and similar) are out of scope, as for ERIM.
- A process that holds this process's FD with MAP_INTO or SET_CONTEXT rights is
  outside the boundary; it is more privileged than the guest by construction.
