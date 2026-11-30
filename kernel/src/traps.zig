const b3 = @import("ipc_path_trace.zig");
const cpu_runtime = @import("arch/x86_64/cpu_runtime.zig");
const std = @import("std");
const lock_diagnostics = @import("sync/lock_diagnostics.zig");
const kernel = @import("kernel.zig");
const boot_static = @import("boot/main_static.zig");
const halt = @import("halt.zig");
const kernel_log = @import("kernel_log.zig");
const kernel_runtime = @import("kernel_runtime.zig");
const kernel_vm = @import("memory/kernel_vm.zig");
const page_fault_log = @import("page_fault_log.zig");
const pci = @import("pci.zig");
const x86_platform = @import("arch/x86_64/platform.zig");
const interrupts = @import("interrupts.zig");
const lapic = @import("lapic.zig");
const process_abi = @import("kernel_abi_root").process_abi;
const user_copy = @import("user_copy.zig");
const user_vm = @import("memory/user_vm.zig");
const UserVirtualAddress = @import("memory/addresses.zig").UserVirtualAddress;
const scheduler = @import("scheduler.zig").connection;
const smp = @import("smp.zig");
const syscall_numbers = @import("syscall/numbers.zig");
const syscalls = @import("syscalls.zig");

const TrapFrame = interrupts.TrapFrame;
const ExceptionTrapFrame = interrupts.ExceptionTrapFrame;

const debug_skip_kernel_fx_state = false;
const platform_device = @import("platform_device.zig");
const device_interrupt_vector: u8 = platform_device.interrupt_vector;
const device_interrupt_vector_count: u8 = pci.interrupt_vector_end_exclusive - device_interrupt_vector;
const trap_frame_qword_count = @sizeOf(TrapFrame) / @sizeOf(u64);
const exception_trap_frame_qword_count = @sizeOf(ExceptionTrapFrame) / @sizeOf(u64);
const user_return_gpr_qword_count = @offsetOf(TrapFrame, "rip") / @sizeOf(u64);
const user_return_iret_qword_count = 5;
const trap_frame_iret_offset = @offsetOf(TrapFrame, "rip");
const exception_trap_frame_iret_offset = @offsetOf(ExceptionTrapFrame, "rip");

var bootstrap_page_fault_work_frames: [1]ExceptionTrapFrame align(16) = .{std.mem.zeroes(ExceptionTrapFrame)};
pub export var page_fault_work_frames: [*]ExceptionTrapFrame = &bootstrap_page_fault_work_frames;
var bootstrap_trap_fault_work_frames: [1]TrapFrame align(16) = .{std.mem.zeroes(TrapFrame)};
pub export var trap_fault_work_frames: [*]TrapFrame = &bootstrap_trap_fault_work_frames;
var bootstrap_fatal_exception_resume_work_frames: [1]TrapFrame align(16) = .{std.mem.zeroes(TrapFrame)};
pub export var fatal_exception_resume_work_frames: [*]TrapFrame = &bootstrap_fatal_exception_resume_work_frames;
var bootstrap_timer_interrupt_work_frames: [1]TrapFrame align(16) = .{std.mem.zeroes(TrapFrame)};
pub export var timer_interrupt_work_frames: [*]TrapFrame = &bootstrap_timer_interrupt_work_frames;
var bootstrap_syscall_work_frames: [1]TrapFrame align(16) = .{std.mem.zeroes(TrapFrame)};
pub export var syscall_work_frames: [*]TrapFrame = &bootstrap_syscall_work_frames;
var bootstrap_user_return_saved_gprs_by_cpu: [1][16]u64 align(16) = .{std.mem.zeroes([16]u64)};
pub export var user_return_saved_gprs_by_cpu: [*][16]u64 = &bootstrap_user_return_saved_gprs_by_cpu;
var bootstrap_user_return_iret_frames_by_cpu: [1][8]u64 align(16) = .{std.mem.zeroes([8]u64)};
pub export var user_return_iret_frames_by_cpu: [*][8]u64 = &bootstrap_user_return_iret_frames_by_cpu;

fn staticStorageEnd(comptime T: type, ptr: *T) usize {
    return @intFromPtr(ptr) + @sizeOf(T);
}

fn maxStaticEnd(a: usize, b: usize) usize {
    return if (a > b) a else b;
}

fn updateStaticEnd(end: *usize, comptime ptr: anytype) void {
    end.* = maxStaticEnd(end.*, staticStorageEnd(@TypeOf(ptr.*), ptr));
}

fn mapStaticStorage(map_identity_range: *const fn (u64, usize) bool, comptime ptr: anytype) bool {
    return map_identity_range(@intFromPtr(ptr), @sizeOf(@TypeOf(ptr.*)));
}

const runtime_storage_ptrs = .{
    &page_fault_work_frames,
    &trap_fault_work_frames,
    &fatal_exception_resume_work_frames,
    &timer_interrupt_work_frames,
    &syscall_work_frames,
    &user_return_saved_gprs_by_cpu,
    &user_return_iret_frames_by_cpu,
    &user_return_saved_r10,
    &user_return_saved_gprs,
    &user_return_iret_frame,
};

pub fn kernelStaticStorageEndAddr() usize {
    var end: usize = 0;
    inline for (runtime_storage_ptrs) |ptr| updateStaticEnd(&end, ptr);
    return end;
}

pub fn mapKernelRuntimeStorage(map_identity_range: *const fn (u64, usize) bool) bool {
    inline for (runtime_storage_ptrs) |ptr| {
        if (!mapStaticStorage(map_identity_range, ptr)) return false;
    }
    return true;
}

extern var kernel_cr3_entry_value: u64;
extern var kernel_syscall_stack_top: u64;
extern var kernel_syscall_stack_tops: [*]u64;
extern var x86_rdtscp_supported: u64;
extern var lapic_tick_count: u64;
extern var user_return_saved_r10: u64;
extern var user_return_saved_gprs: [15]u64 align(16);
extern var user_return_iret_frame: [5]u64 align(16);

extern fn saveCurrentThreadXState() callconv(.winapi) void;
extern fn restoreCurrentThreadXState() callconv(.c) void;
extern fn syscallDispatch(frame: *TrapFrame) callconv(.winapi) u64;
extern fn resumeAfterFatalUserException(principal: kernel.PrincipalId, fault_vector: u8, out_frame: *TrapFrame) callconv(.winapi) void;

pub export fn timerInterruptWorkFrameForCurrentCpuFromAsm() callconv(.winapi) *TrapFrame {
    const cpu_slot = scheduler.currentCpu();
    const bounded_slot = if (cpu_slot < cpu_runtime.capacity()) cpu_slot else 0;
    return &timer_interrupt_work_frames[bounded_slot];
}

fn boundedCurrentCpuSlot() usize {
    const cpu_slot = scheduler.currentCpu();
    return if (cpu_slot < cpu_runtime.capacity()) cpu_slot else 0;
}

pub export fn pageFaultWorkFrameForCurrentCpuFromAsm() callconv(.winapi) *ExceptionTrapFrame {
    return &page_fault_work_frames[boundedCurrentCpuSlot()];
}

pub export fn trapFaultWorkFrameForCurrentCpuFromAsm() callconv(.winapi) *TrapFrame {
    return &trap_fault_work_frames[boundedCurrentCpuSlot()];
}

pub export fn fatalExceptionResumeWorkFrameForCurrentCpuFromAsm() callconv(.winapi) *TrapFrame {
    return &fatal_exception_resume_work_frames[boundedCurrentCpuSlot()];
}

pub export fn stageUserReturnFromFramePointerForCurrentCpu(frame_addr: usize, iret_offset: usize) callconv(.winapi) void {
    const cpu_slot = boundedCurrentCpuSlot();
    const src: [*]const u64 = @ptrFromInt(frame_addr);
    const iret_src: [*]const u64 = @ptrFromInt(frame_addr + iret_offset);
    var gpr_index: usize = 0;
    while (gpr_index < user_return_gpr_qword_count) : (gpr_index += 1) {
        user_return_saved_gprs_by_cpu[cpu_slot][gpr_index] = src[gpr_index];
    }
    var iret_index: usize = 0;
    while (iret_index < user_return_iret_qword_count) : (iret_index += 1) {
        user_return_iret_frames_by_cpu[cpu_slot][iret_index] = iret_src[iret_index];
    }
}

pub export fn userReturnSavedGprsForCurrentCpuFromAsm() callconv(.winapi) *u64 {
    const cpu_slot = boundedCurrentCpuSlot();
    return &user_return_saved_gprs_by_cpu[cpu_slot][0];
}

pub export fn userReturnIretFrameForCurrentCpuFromAsm() callconv(.winapi) *u64 {
    const cpu_slot = boundedCurrentCpuSlot();
    return &user_return_iret_frames_by_cpu[cpu_slot][0];
}

/// Set by a fault retry that needs this CPU's next user CR3 load to flush;
/// consumed with interrupts off on the user return path.
var bootstrap_user_return_flush: [1]u8 = .{0};
var user_return_flush: []u8 = &bootstrap_user_return_flush;

pub export fn userReturnCr3ForCurrentCpuFromAsm() callconv(.c) u64 {
    scheduler.notifyDiagnosticUserReturn();
    const cr3 = scheduler.currentCr3();
    const cpu = boundedCurrentCpuSlot();
    scheduler.publishIdentityForUserReturn(cpu, cr3);
    const force_flush = user_return_flush[cpu] != 0;
    user_return_flush[cpu] = 0;
    return x86_platform.userReturnCr3(cr3, force_flush);
}

// Callers proved CS.RPL=3 (syscall is unconditionally ring 3). Kernel-entry
// branches deliberately bypass this helper, preserving return-window active.
pub export fn leaveUserFromAsm() callconv(.c) void {
    @import("tlb_residency.zig").leaveUser(smp.currentCpuSlot());
}

/// Preserve live operands/GPRs around the checked-build assertion; all code
/// remains scalar after XRSTOR. Production adds no call or stack traffic.
pub fn asmAssertUserCr3() []const u8 {
    if (!x86_platform.userReturnChecksEnabled()) return "\n";
    return "\n" ++
        \\push %rax
        \\push %rcx
        \\push %rdx
        \\push %rsi
        \\push %rdi
        \\push %r8
        \\push %r9
        \\push %r10
        \\push %r11
        \\push %r15
    ++ asmCallAligned("assertUserCr3LoadedFromAsm") ++
        \\pop %r15
        \\pop %r11
        \\pop %r10
        \\pop %r9
        \\pop %r8
        \\pop %rdi
        \\pop %rsi
        \\pop %rdx
        \\pop %rcx
        \\pop %rax
    ++ "\n";
}

/// The syscall return's single call: install the current thread's bases and
/// produce the user CR3 operand (userReturnToSavedFrame makes these two calls
/// plus two more for staged copies).
// This no-argument helper uses the scalar C ABI so calling the scalar CR3
// helper cannot introduce a Win64 XMM-preservation bridge after XRSTOR.
// applyThreadBases deliberately installs the thread's PKRU as before; it is
// not part of the pure CPU-identity gate, which includes the CR3 helper itself.
pub export fn syscallUserReturnCr3FromAsm() callconv(.c) u64 {
    _ = scheduler.applyThreadBases(scheduler.currentThread());
    return userReturnCr3ForCurrentCpuFromAsm();
}

pub export fn applyCurrentThreadFsBaseForUserReturnFromAsm() callconv(.winapi) void {
    _ = scheduler.applyThreadBases(scheduler.currentThread());
}

fn asmCopyStackFrameToWorkFrame(comptime work_frame_symbol: []const u8, comptime qword_count: usize) []const u8 {
    return std.fmt.comptimePrint(
        \\
        \\mov {s}(%rip), %rdi
        \\mov %rsp, %rsi
        \\mov ${d}, %ecx
        \\cld
        \\rep movsq
        \\
    , .{ work_frame_symbol, qword_count });
}

fn asmCopyStackFrameToWorkFramePointer(comptime qword_count: usize) []const u8 {
    return std.fmt.comptimePrint(
        \\
        \\mov %rax, %rdi
        \\mov %rsp, %rsi
        \\mov ${d}, %ecx
        \\cld
        \\rep movsq
        \\
    , .{qword_count});
}

// GPRs are already saved. APIC mode selects the architectural ID source;
// CPUID topology-leaf availability must not truncate a valid x2APIC ID.
fn asmCpuSlotIntoEcx() []const u8 {
    return
    \\
    \\cmpq $0, x86_rdtscp_supported(%rip)
    \\je 3f
    \\rdtscp
    \\cmp runtime_cpu_capacity(%rip), %rcx
    \\jb 4f
    \\3:
    \\mov $0x1b, %ecx
    \\rdmsr
    \\test $0x400, %eax
    \\jz 7f
    \\mov $0x802, %ecx
    \\rdmsr
    \\mov %eax, %edx
    \\jmp 6f
    \\7:
    \\mov $1, %eax
    \\cpuid
    \\shr $24, %ebx
    \\mov %ebx, %edx
    \\6:
    \\xor %ecx, %ecx
    \\mov runtime_lapic_ids(%rip), %rax
    \\5:
    \\cmp %edx, (%rax,%rcx,4)
    \\je 4f
    \\inc %ecx
    \\cmp runtime_cpu_capacity(%rip), %rcx
    \\jb 5b
    \\xor %ecx, %ecx
    \\4:
    \\
    ;
}

fn asmCopyUserInterruptFrameToCpuWorkFrame(comptime work_frame_symbol: []const u8) []const u8 {
    return std.fmt.comptimePrint(asmCpuSlotIntoEcx() ++
        \\
        \\mov %ecx, %r14d
        \\mov %r14, %r13
        \\shl $3, %r13
        \\imul ${d}, %r14, %r14
        \\mov {s}(%rip), %r12
        \\add %r14, %r12
        \\mov %r12, %rdi
        \\mov %rsp, %rsi
        \\mov ${d}, %ecx
        \\cld
        \\rep movsq
        \\mov kernel_syscall_stack_tops(%rip), %r14
        \\mov (%r14,%r13,1), %rsp
        \\push %r12
        \\
    , .{ @sizeOf(TrapFrame), work_frame_symbol, trap_frame_qword_count });
}

fn asmCallAligned(comptime target: []const u8) []const u8 {
    return std.fmt.comptimePrint(
        \\
        \\mov %rsp, %r15
        \\and $-16, %rsp
        \\sub $32, %rsp
        \\call {s}
        \\mov %r15, %rsp
        \\
    , .{target});
}

fn asmDispatchKernelInterruptPreservingFx(comptime target: []const u8) []const u8 {
    return std.fmt.comptimePrint(
        \\
        \\mov %rsp, %r15
        \\and $-16, %rsp
        \\sub $544, %rsp
        \\fxsave64 32(%rsp)
        \\mov %r15, %rcx
        \\call {s}
        \\fxrstor64 32(%rsp)
        \\mov %r15, %rsp
        \\
    , .{target});
}

fn asmStageUserReturnFromWorkFrame(comptime work_frame_symbol: []const u8, comptime iret_offset: usize) []const u8 {
    return std.fmt.comptimePrint(
        \\
        \\mov {s}(%rip), %rcx
        \\mov ${d}, %rdx
    , .{ work_frame_symbol, iret_offset }) ++ asmCallAligned("stageUserReturnFromFramePointerForCurrentCpu");
}

fn asmStageUserReturnFromWorkFramePointer(comptime iret_offset: usize) []const u8 {
    return std.fmt.comptimePrint(
        \\
        \\mov %rax, %rcx
        \\mov ${d}, %rdx
    , .{iret_offset}) ++ asmCallAligned("stageUserReturnFromFramePointerForCurrentCpu");
}

fn asmExceptionWithErrorHandlerBody(comptime vec_number: u64) []const u8 {
    return asmCallAligned("pageFaultWorkFrameForCurrentCpuFromAsm") ++
        \\mov %rax, %r12
    ++ asmCopyStackFrameToWorkFramePointer(exception_trap_frame_qword_count) ++
        std.fmt.comptimePrint(
            \\mov 136(%r12), %rax
            \\and $0x3, %rax
            \\cmp $0x3, %rax
            \\jne 1f
        , .{}) ++ asmCallAligned("leaveUserFromAsm") ++ asmCallAligned("saveCurrentThreadXState") ++ std.fmt.comptimePrint(
        \\mov ${d}, %rcx
        \\mov %r12, %rdx
    , .{vec_number}) ++
        asmCallAligned("fatalUserExceptionWithErrorDispatch") ++
        asmCallAligned("restoreCurrentThreadXState") ++
        asmCallAligned("fatalExceptionResumeWorkFrameForCurrentCpuFromAsm") ++
        asmStageUserReturnFromWorkFramePointer(trap_frame_iret_offset) ++
        \\jmp userReturnToSavedFrame
        \\1:
    ++ std.fmt.comptimePrint(
        \\mov ${d}, %rcx
        \\mov %r12, %rdx
    , .{vec_number}) ++
        asmCallAligned("exceptionWithErrorCommon") ++
        \\ud2
    ;
}

fn exceptionName(vec: u64) []const u8 {
    return switch (vec) {
        10 => "INVALID TSS",
        11 => "SEGMENT NOT PRESENT",
        12 => "STACK SEGMENT FAULT",
        13 => "GENERAL PROTECTION",
        14 => "PAGE FAULT",
        else => "EXCEPTION",
    };
}

fn writeReg(label: []const u8, value: u64) void {
    kernel_log.write("  ");
    kernel_log.write(label);
    kernel_log.write("=");
    kernel_log.writeHexRaw(value);
    kernel_log.write("\n");
}

fn writeCommonTrapRegs(frame: anytype) void {
    const cpu_slot = scheduler.currentCpu();
    writeReg("CPU", @intCast(cpu_slot));
    var fs_base: UserVirtualAddress = undefined;
    if (scheduler.currentFsBaseSnapshot(&fs_base)) writeReg("FS_BASE", fs_base.toInt());
    writeReg("RAX", frame.rax);
    writeReg("RBX", frame.rbx);
    writeReg("RCX", frame.rcx);
    writeReg("RDX", frame.rdx);
    writeReg("RSI", frame.rsi);
    writeReg("RDI", frame.rdi);
    writeReg("R8", frame.r8);
    writeReg("R9", frame.r9);
    writeReg("R10", frame.r10);
    writeReg("R11", frame.r11);
    writeReg("R12", frame.r12);
    writeReg("R13", frame.r13);
    writeReg("R14", frame.r14);
    writeReg("R15", frame.r15);
    writeReg("RBP", frame.rbp);
    writeReg("RSP", frame.rsp);
}

fn writeExceptionWithErrorSummary(vec: u64, frame: *const ExceptionTrapFrame) void {
    kernel_log.write(exceptionName(vec));
    kernel_log.write("\n");
    kernel_log.write("  THREAD=");
    kernel_log.write(kernel_runtime.threadLabel(scheduler.currentThread()));
    kernel_log.write("\n");
    kernel_log.write("  PRINCIPAL=");
    kernel_log.write(kernel_runtime.principalLabel(scheduler.currentPrincipal()));
    kernel_log.write("\n");
    if (vec == 14) {
        const cr2 = x86_platform.readCr2();
        const user_mode = (frame.error_code & (1 << 2)) != 0;
        kernel_log.write("  CR2=");
        kernel_log.writeHexRaw(cr2);
        kernel_log.write("\n");
        page_fault_log.dumpPageWalkForVa(if (user_mode) scheduler.currentCr3() else kernel_vm.readCr3(), cr2);
        page_fault_log.logStep2(cr2, frame);
    }
    kernel_log.write("  EC=");
    kernel_log.writeHexRaw(frame.error_code);
    kernel_log.write("\n");
    kernel_log.write("  RIP=");
    kernel_log.writeHexRaw(frame.rip);
    kernel_log.write("\n");
    kernel_log.write("  CS=");
    kernel_log.writeHexRaw(frame.cs);
    kernel_log.write("\n");
    kernel_log.write("  SS=");
    kernel_log.writeHexRaw(frame.ss);
    kernel_log.write("\n");
    writeCommonTrapRegs(frame);
}

fn writeTrapSummary(label: []const u8, frame: *const TrapFrame) void {
    kernel_log.write(label);
    kernel_log.write("\n");
    kernel_log.write("  THREAD=");
    kernel_log.write(kernel_runtime.threadLabel(scheduler.currentThread()));
    kernel_log.write("\n");
    kernel_log.write("  PRINCIPAL=");
    kernel_log.write(kernel_runtime.principalLabel(scheduler.currentPrincipal()));
    kernel_log.write("\n");
    kernel_log.write("  RIP=");
    kernel_log.writeHexRaw(frame.rip);
    kernel_log.write("\n");
    writeCommonTrapRegs(frame);
}

pub export fn userReturnToSavedFrame() callconv(.naked) noreturn {
    asm volatile (
        \\mov %rsp, %r15
        \\and $-16, %rsp
        \\sub $32, %rsp
        \\call applyCurrentThreadFsBaseForUserReturnFromAsm
        \\mov %r15, %rsp
        \\mov %rsp, %r15
        \\and $-16, %rsp
        \\sub $32, %rsp
        \\call userReturnCr3ForCurrentCpuFromAsm
        \\mov %r15, %rsp
        \\push %rax
        \\mov %rsp, %r15
        \\and $-16, %rsp
        \\sub $32, %rsp
        \\call userReturnIretFrameForCurrentCpuFromAsm
        \\mov %r15, %rsp
        \\push %rax
        \\mov %rsp, %r15
        \\and $-16, %rsp
        \\sub $32, %rsp
        \\call userReturnSavedGprsForCurrentCpuFromAsm
        \\mov %r15, %rsp
        \\mov %rax, %rsi
        \\pop %rdi
        \\pop %r10
        \\# Keep user RAX live across the CR3 switch; R10 is restored below.
        \\mov 112(%rsi), %rax
        \\mov %r10, %cr3
    ++ asmAssertUserCr3() ++
        \\mov 0(%rsi), %r15
        \\mov 8(%rsi), %r14
        \\mov 16(%rsi), %r13
        \\mov 24(%rsi), %r12
        \\mov 32(%rsi), %r11
        \\mov 48(%rsi), %r9
        \\mov 56(%rsi), %r8
        \\mov 64(%rsi), %rbp
        \\mov 88(%rsi), %rdx
        \\mov 96(%rsi), %rcx
        \\mov 104(%rsi), %rbx
        \\mov %rdi, %rsp
        \\mov 40(%rsi), %r10
        \\mov 72(%rsi), %rdi
        \\mov 80(%rsi), %rsi
        \\iretq
    );
}

/// Register save for CPU `slot`, straight into its own work frame. Each CPU's
/// LSTAR names its own copy, so the entry knows its frame before it has any
/// scratch register. A single shared frame needed a global spin lock (a
/// cache line every CPU's syscall contended on), RDTSCP to learn the CPU,
/// then a REP MOVSQ copy into the per-CPU frame.
var syscall_entries: []u8 = &.{};
const syscall_code = @import("arch/x86_64/syscall_entry_code.zig");
const syscall_entry_stride = syscall_code.stride;

/// LSTAR is published only after its boot-generated page loses every RW alias.
pub fn syscallEntryForCpu(slot: usize) usize {
    if (slot >= cpu_runtime.capacity() or syscall_entries.len == 0) return 0;
    return @intFromPtr(syscall_entries.ptr) + slot * syscall_entry_stride;
}
pub fn initCpuStorage(count: usize) !void {
    try b3.init(count);
    try @import("syscalls.zig").initDirectIpcStorage(count);
    try @import("xstate_runtime.zig").initCpuStorage(count);
    page_fault_work_frames = (try cpu_runtime.alloc(ExceptionTrapFrame, count)).ptr;
    trap_fault_work_frames = (try cpu_runtime.alloc(TrapFrame, count)).ptr;
    fatal_exception_resume_work_frames = (try cpu_runtime.alloc(TrapFrame, count)).ptr;
    timer_interrupt_work_frames = (try cpu_runtime.alloc(TrapFrame, count)).ptr;
    syscall_work_frames = (try cpu_runtime.alloc(TrapFrame, count)).ptr;
    user_return_saved_gprs_by_cpu = (try cpu_runtime.alloc([16]u64, count)).ptr;
    user_return_iret_frames_by_cpu = (try cpu_runtime.alloc([8]u64, count)).ptr;
    user_return_flush = try cpu_runtime.alloc(u8, count);
    const bytes = std.mem.alignForward(usize, try std.math.mul(usize, count, syscall_entry_stride), 4096);
    syscall_entries = try cpu_runtime.alloc(u8, bytes);
    for (0..count) |slot| syscall_code.generateDirect(syscall_entries[slot * syscall_entry_stride ..][0..syscall_entry_stride], @intFromPtr(&syscall_work_frames[slot]), slot, @intFromPtr(&syscallEntryCommon), @intFromPtr(&syscallDirectIpcEntry));
    try cpu_runtime.makeExecutable(syscall_entries);
    x86_platform.enableSyscallEntry(syscallEntryForCpu(0));
}

comptime {
    // The offsets above spell out this layout.
    if (@offsetOf(TrapFrame, "rcx") != 96 or @offsetOf(TrapFrame, "rip") != 120 or
        @offsetOf(TrapFrame, "rbx") != 104 or @offsetOf(TrapFrame, "rax") != 112 or
        @offsetOf(TrapFrame, "cs") != 128 or @offsetOf(TrapFrame, "rflags") != 136 or
        @offsetOf(TrapFrame, "rsp") != 144 or @offsetOf(TrapFrame, "ss") != 152 or
        @offsetOf(TrapFrame, "r10") != 40 or @offsetOf(TrapFrame, "rdx") != 88)
        @compileError("syscall entry frame offsets out of date");
}

pub export fn finishIpcLive() callconv(.c) void {
    if (@import("builtin").is_test) return;
    @import("xstate_runtime.zig").finishIpcLive();
}

// A read-only dedicated miss has completed every user GPR store and still
// owns the kernel root with IF clear. Reuse the ordinary frame/stack setup,
// but do not reload that same CR3 before entering the generic handler.
fn syscallCommonPreamble(comptime load_cr3: bool) []const u8 {
    return b3.stamp(0) ++
        \\cld
        \\mov %r12, %r14
        \\shl $3, %r14
    ++ std.fmt.comptimePrint("\nimul ${d}, %r12, %r13\n", .{@sizeOf(TrapFrame)}) ++
        \\mov syscall_work_frames(%rip), %r12
        \\add %r13, %r12
        \\mov kernel_cr3_entry_value(%rip), %r10
    ++ b3.stamp(9) ++ (if (b3.enabled) "\nmov %r10, 80(%r11)\n" else "") ++ (if (load_cr3) "\nmov %r10, %cr3\n" else "");
}

pub export fn syscallEntryCommonFromKernel() callconv(.naked) noreturn {
    asm volatile (syscallCommonPreamble(false) ++
            \\jmp syscallEntryCommonKernelReady
    );
}

// RAX names the partial frame, R11 the CPU slot. RBX/RBP/R13/R14 still hold
// user values across the Win64 read-only preflight. No IRQ window is opened.
pub export fn syscallDirectIpcEntry() callconv(.naked) noreturn {
    asm volatile (
        \\cld
        \\mov kernel_cr3_entry_value(%rip), %r10
        \\mov %r10, %cr3
        \\mov kernel_syscall_stack_tops(%rip), %r10
        \\mov (%r10,%r11,8), %rsp
        \\push %r11
        \\push %rax
        \\mov %rax, %rcx
    ++ asmCallAligned("leaveUserFromAsm") ++
        \\mov (%rsp), %rcx
    ++ asmCallAligned("syscallDirectIpcPrepare") ++
        \\mov (%rsp), %r10
        \\mov %rbx, 104(%r10)
        \\mov %rbp, 64(%r10)
        \\mov %r13, 16(%r10)
        \\mov %r14, 8(%r10)
        \\test %rax, %rax
        \\jnz 1f
        \\mov 8(%rsp), %r12
        \\jmp syscallEntryCommonFromKernel
        \\1:
        \\mov %r10, %rcx
    ++ asmCallAligned("syscallDirectIpcCommit") ++
        \\mov %rax, %r14
    ++ asmCallAligned("finishIpcLive") ++
        \\cmp $2, %r14
        \\je syscallIpcCommittedReturn
        \\mov (%rsp), %r12
    ++ asmCallAligned("syscallUserReturnCr3FromAsm") ++
        \\mov %r12, %rsi
        \\mov %rax, %cr3
    ++ asmAssertUserCr3() ++
        \\mov 0(%rsi), %r15
        \\mov 8(%rsi), %r14
        \\mov 16(%rsi), %r13
        \\mov 24(%rsi), %r12
        \\mov 48(%rsi), %r9
        \\mov 56(%rsi), %r8
        \\mov 64(%rsi), %rbp
        \\mov 88(%rsi), %rdx
        \\mov 104(%rsi), %rbx
        \\mov 112(%rsi), %rax
        \\mov 120(%rsi), %rcx
        \\mov 136(%rsi), %r11
        \\mov 144(%rsi), %rsp
        \\mov 40(%rsi), %r10
        \\mov 72(%rsi), %rdi
        \\mov 80(%rsi), %rsi
        \\sysretq
    );
}

/// Shared tail of every per-CPU entry: r12d holds the CPU slot and its work
/// frame already holds the user registers.
pub export fn syscallEntryCommon() callconv(.naked) noreturn {
    asm volatile (syscallCommonPreamble(true) ++
            \\.global syscallEntryCommonKernelReady
            \\syscallEntryCommonKernelReady:
        ++ b3.stamp(1) ++
            \\mov kernel_syscall_stack_tops(%rip), %r13
            \\mov (%r13,%r14,1), %rsp
            \\push %r12
        ++ b3.stamp(2) ++
            \\mov %r12, %rcx
        ++ asmCallAligned("leaveUserFromAsm") ++
            \\mov %r12, %rcx
        ++ b3.stamp(3) ++ asmCallAligned("syscallIpcScalarDispatch") ++
            \\test %rax, %rax
            \\jnz 1f
        ++ asmCallAligned("saveCurrentThreadXState") ++ b3.stamp(3) ++
            \\mov (%rsp), %r12
            \\mov %r12, %rcx
        ++ asmCallAligned("syscallDispatch") ++ b3.stamp(4) ++
            \\mov (%rsp), %r12
        ++ asmCallAligned("restoreCurrentThreadXState") ++
            \\jmp 2f
            \\1:
        ++ b3.stamp(4) ++ asmCallAligned("finishIpcLive") ++
            \\2:
            \\.global syscallIpcCommittedReturn
            \\syscallIpcCommittedReturn:
        ++ b3.stamp(5) ++
            \\mov (%rsp), %r12
            \\add $8, %rsp
        ++ asmCallAligned("syscallUserReturnCr3FromAsm") ++
            \\# r12 is this CPU's work frame, mapped under the user CR3 as the
            \\# entry stub wrote it before switching. Its rip..ss slots are the
            \\# iret frame, so return straight from it: no staging copies and no
            \\# per-field lookups (userReturnToSavedFrame serves other frames).
            \\mov %rax, %r10
            \\mov %r12, %rsi
            \\lea 120(%r12), %rdi
        ++ (if (b3.enabled) "" else "\nmov 112(%rsi), %rax\n") ++ b3.stamp(6) ++ (if (b3.enabled) "\nmov %r10, 88(%r11)\n" else "") ++
            \\mov %r10, %cr3
        ++ asmAssertUserCr3() ++ b3.stamp(7) ++ b3.stamp(8) ++ (if (b3.enabled) "\nmov 112(%rsi), %rax\n" else "") ++
            \\mov 0(%rsi), %r15
            \\mov 8(%rsi), %r14
            \\mov 16(%rsi), %r13
            \\mov 24(%rsi), %r12
            \\mov 32(%rsi), %r11
            \\mov 48(%rsi), %r9
            \\mov 56(%rsi), %r8
            \\mov 64(%rsi), %rbp
            \\mov 88(%rsi), %rdx
            \\mov 96(%rsi), %rcx
            \\mov 104(%rsi), %rbx
            \\mov %rdi, %rsp
            \\mov 40(%rsi), %r10
            \\mov 72(%rsi), %rdi
            \\mov 80(%rsi), %rsi
            \\iretq
    );
}

// The page-fault stub branches on these results. A parked fault resumes from
// the saved user frame and retries the instruction after SUPPLY; it must not
// return through the old per-CPU exception work frame.
const page_fault_unhandled: u64 = 0;
const page_fault_retry_instruction: u64 = 1;
const page_fault_resume_saved_frame: u64 = 2;

pub export fn pageFaultDispatch(frame: *ExceptionTrapFrame) callconv(.winapi) u64 {
    const cr2 = x86_platform.readCr2();
    const ec = frame.error_code;
    const user_mode = (ec & (1 << 2)) != 0;
    if (!user_mode or !user_vm.isUserCanonicalVa(cr2)) return page_fault_unhandled;
    if (comptime @import("wake_trace.zig").enabled) @import("wake_trace.zig").record(.page_fault, cr2, ec, scheduler.currentThread());
    if (!kernel_runtime.kernel_state_ready) return page_fault_unhandled;
    const principal = scheduler.currentPrincipal();
    const fault_page_va = cr2 & ~@as(u64, 4095);
    const write_access = (ec & (1 << 1)) != 0;
    const instruction_fetch = (ec & (1 << 4)) != 0;
    if (!user_vm.lockAddressSpace(principal)) return page_fault_unhandled;
    var address_locked = true;
    defer if (address_locked) user_vm.unlockAddressSpace(principal);
    user_vm.reclaimEmptyUserPtSlotsForFaultWithAddressSpaceLocked(principal, fault_page_va);
    if (write_access) {
        const cow_mapping = user_copy.resolveNativeVmaCowMappingWithAddressSpaceLocked(
            kernel_runtime.kernel_state_global,
            kernel_runtime.global_free_list,
            principal,
            fault_page_va,
            write_access,
            instruction_fetch,
        );
        if (cow_mapping) |mapping| {
            if (mapping.invalidate_size_bytes != 0) {
                if (mapping.invalidate_size_bytes > std.math.maxInt(usize)) return page_fault_unhandled;
                if (!user_vm.invalidatePresentUserLinearRegionPtes(
                    principal,
                    mapping.invalidate_start_va,
                    @intCast(mapping.invalidate_size_bytes),
                )) return page_fault_unhandled;
            }
            var paddrs = [_]u64{mapping.paddr};
            if (user_vm.lookupUserMappedPaddrForVa(principal, fault_page_va) != null) {
                if (user_vm.remapTrustedUserPaddrsWithProt(
                    principal,
                    fault_page_va,
                    paddrs[0..],
                    mapping.prot,
                )) return page_fault_retry_instruction;
            } else if (user_vm.mapLazyUserPaddrsWithProt(
                principal,
                fault_page_va,
                paddrs[0..],
                mapping.prot,
            )) {
                return page_fault_retry_instruction;
            }
        }
    }
    if (user_vm.lookupUserMappedPaddrForVa(principal, fault_page_va) != null) {
        // Another thread in this address space may have won the same lazy
        // fault while this CPU waited for the address-space lock.  The
        // hardware error still describes the earlier non-present PTE, while
        // the locked page-table view now contains the valid mapping.  Return
        // through the normal user CR3 reload and retry instead of treating
        // that resolved race as a fatal user fault.
        const not_present_fault = (ec & 1) == 0;
        // A CPU can report a protection fault from an older cached
        // translation even though the locked current PTE permits the access:
        // a recycled principal reuses its PCID and page-table storage, and a
        // paging-structure cache can still hold a replaced shared table (for
        // example after seedPdSlotFromExistingPdp). User returns normally keep
        // the PCID's TLB entries (userReturnCr3), so mark this CPU's next
        // return to flush explicitly; correctness must not depend on the #PF
        // invalidating only the faulting address. Retry only when the present
        // PTE proves that this exact access is legal. Never retry
        // reserved-bit, protection-key, or shadow-stack violations.
        const exceptional_protection = (ec & ((1 << 3) | (1 << 5) | (1 << 6))) != 0;
        const stale_permitted_translation = !not_present_fault and
            !exceptional_protection and
            user_vm.userMappingAllowsAccessWithAddressSpaceLocked(
                principal,
                fault_page_va,
                write_access,
                instruction_fetch,
            );
        if (stale_permitted_translation) user_return_flush[boundedCurrentCpuSlot()] = 1;
        return if (not_present_fault or stale_permitted_translation) page_fault_retry_instruction else page_fault_unhandled;
    }
    const fault_mapping = user_copy.resolveNativeVmaFaultMappingWithAddressSpaceLocked(
        kernel_runtime.kernel_state_global,
        kernel_runtime.global_free_list,
        principal,
        fault_page_va,
        write_access,
        instruction_fetch,
    );
    if (fault_mapping) |mapping| {
        var paddrs = [_]u64{mapping.paddr};
        const mapped = if (fault_page_va == 0 and mapping.prot.read and !mapping.prot.write and mapping.prot.exec)
            user_vm.mapLazyLowPageZeroPaddrsWithProt(
                principal,
                fault_page_va,
                paddrs[0..],
                mapping.prot,
            )
        else
            user_vm.mapNativeVmaFaultPage(principal, fault_page_va, mapping);
        if (mapped) return page_fault_retry_instruction;
    }
    // A pager fault may sleep only after AS/shared-VM exclusion ends. Reserve
    // T's token before re-entering those locks so an early SUPPLY is latched;
    // the second lookup makes an intervening munmap/MAP_FIXED win cleanly.
    user_vm.lockSharedVmObjects();
    const candidate = kernel_runtime.kernel_state_global.pendingPagerFaultPage(principal, fault_page_va, write_access, instruction_fetch);
    user_vm.unlockSharedVmObjects();
    if (candidate != null) {
        user_vm.unlockAddressSpace(principal);
        address_locked = false;
        const generation = scheduler.currentThreadGeneration() orelse return page_fault_unhandled;
        const token = scheduler.reserveCurrentWaitToken(generation) orelse return page_fault_unhandled;
        if (!user_vm.lockAddressSpace(principal)) {
            scheduler.cancelCurrentWaitToken(generation, token);
            return page_fault_unhandled;
        }
        address_locked = true;
        user_vm.lockSharedVmObjects();
        const checked = kernel_runtime.kernel_state_global.pendingPagerFaultPage(principal, fault_page_va, write_access, instruction_fetch);
        const same = if (checked) |now|
            now.vmo.index == candidate.?.vmo.index and now.vmo.generation == candidate.?.vmo.generation and now.index == candidate.?.index
        else
            false;
        const access: u32 = if (instruction_fetch) @import("kernel_abi_root").pager_abi.access_execute else if (write_access) @import("kernel_abi_root").pager_abi.access_write else @import("kernel_abi_root").pager_abi.access_read;
        const outcome = if (same) kernel_runtime.kernel_state_global.requestPagerFault(
            candidate.?.vmo,
            candidate.?.index,
            access,
            principal,
            scheduler.currentThread(),
            generation,
            token,
            frame.rax,
        ) catch {
            // Allocation failure is terminal for this fault. Retrying the
            // instruction would spin forever without a request or waiter.
            user_vm.unlockSharedVmObjects();
            scheduler.cancelCurrentWaitToken(generation, token);
            return page_fault_unhandled;
        } else .invalid;
        user_vm.unlockSharedVmObjects();
        if (outcome == .pending) {
            // ExceptionTrapFrame includes error_code. Copy only the ordinary
            // user frame before scheduler handoff; neither the IST stack nor
            // this CPU's reusable work frame is retained by the waiter.
            var resumed: TrapFrame = undefined;
            inline for (std.meta.fields(TrapFrame)) |field| @field(resumed, field.name) = @field(frame, field.name);
            user_vm.unlockAddressSpace(principal);
            address_locked = false;
            const blocked = scheduler.blockCurrentThreadPreferred(&resumed, true, false, token, .forever, resumed.rax, null, null);
            if (!blocked) scheduler.cancelCurrentWaitToken(generation, token);
            stagePendingSignalForUserReturn(&resumed);
            fatalExceptionResumeWorkFrameForCurrentCpuFromAsm().* = resumed;
            return page_fault_resume_saved_frame;
        }
        scheduler.cancelCurrentWaitToken(generation, token);
        if (outcome == .failed) {
            frame.error_code |= process_abi.fault_error_backing_unavailable;
            return page_fault_unhandled;
        }
        return page_fault_retry_instruction;
    }
    // SUPPLY can publish after the first fault lookup but before the pending
    // predicate above. There is then no request to join, yet this AS still
    // lacks a PTE. Recheck the canonical VMO and install its page now; without
    // this second lookup the user fault is incorrectly fatal.
    user_vm.lockSharedVmObjects();
    const supplied_during_fault = kernel_runtime.kernel_state_global.nativeVmaFaultMapping(principal, fault_page_va, write_access, instruction_fetch);
    user_vm.unlockSharedVmObjects();
    if (supplied_during_fault) |mapping| {
        var paddrs = [_]u64{mapping.paddr};
        const mapped = if (fault_page_va == 0 and mapping.prot.read and !mapping.prot.write and mapping.prot.exec)
            user_vm.mapLazyLowPageZeroPaddrsWithProt(principal, fault_page_va, paddrs[0..], mapping.prot)
        else
            user_vm.mapNativeVmaFaultPage(principal, fault_page_va, mapping);
        if (mapped)
            return page_fault_retry_instruction;
    }
    if (frame.cs & 3 == 3) {
        user_vm.lockSharedVmObjects();
        const unavailable = kernel_runtime.kernel_state_global.nativeVmaFaultBackingUnavailable(principal, fault_page_va, ec);
        user_vm.unlockSharedVmObjects();
        // Preserve the cause NOW, while AS/shared-VM exclusion still fixes
        // the faulting view. A later fatal-dispatch lookup would race refresh.
        if (unavailable) frame.error_code |= process_abi.fault_error_backing_unavailable;
    }
    return page_fault_unhandled;
}

pub export fn exceptionWithErrorCommon(vec: u64, frame: *const ExceptionTrapFrame) callconv(.winapi) noreturn {
    asm volatile ("cli");
    writeExceptionWithErrorSummary(vec, frame);
    halt.haltLoop();
}

pub export fn fatalUserExceptionWithErrorDispatch(vec: u64, frame: *const ExceptionTrapFrame) callconv(.winapi) void {
    asm volatile ("cli");
    if (vec == 7) if (comptime @import("wake_trace.zig").enabled) @import("wake_trace.zig").record(.device_not_available, frame.rip, frame.error_code, scheduler.currentThread());
    var context: TrapFrame = undefined;
    inline for (std.meta.fields(TrapFrame)) |field| @field(context, field.name) = @field(frame, field.name);
    const address = if (vec == 14) asm volatile ("mov %%cr2, %[value]"
        : [value] "=r" (-> u64),
    ) else 0;
    if (stageFaultForUserReturn(vec, frame.error_code, address, &context)) {
        fatalExceptionResumeWorkFrameForCurrentCpuFromAsm().* = context;
        return;
    }
    writeExceptionWithErrorSummary(vec, frame);
    kernel_log.write("  ACTION=terminate process\n");
    resumeAfterFatalUserException(
        scheduler.currentPrincipal(),
        @intCast(vec),
        fatalExceptionResumeWorkFrameForCurrentCpuFromAsm(),
    );
}

pub export fn doubleFaultHandlerCommon(error_code: u64) callconv(.winapi) noreturn {
    asm volatile ("cli");
    kernel_log.write("DOUBLE FAULT\n");
    kernel_log.write("  EC=");
    kernel_log.writeHexRaw(error_code);
    kernel_log.write("\n");
    halt.haltLoop();
}

pub export fn invalidTssHandlerCommon(error_code: u64) callconv(.winapi) noreturn {
    asm volatile ("cli");
    kernel_log.write("INVALID TSS\n");
    kernel_log.write("  EC=");
    kernel_log.writeHexRaw(error_code);
    kernel_log.write("\n");
    halt.haltLoop();
}

pub export fn segmentNotPresentHandlerCommon(error_code: u64) callconv(.winapi) noreturn {
    asm volatile ("cli");
    kernel_log.write("SEGMENT NOT PRESENT\n");
    kernel_log.write("  EC=");
    kernel_log.writeHexRaw(error_code);
    kernel_log.write("\n");
    halt.haltLoop();
}

pub export fn stackSegmentFaultHandlerCommon(error_code: u64) callconv(.winapi) noreturn {
    asm volatile ("cli");
    kernel_log.write("STACK SEGMENT FAULT\n");
    kernel_log.write("  EC=");
    kernel_log.writeHexRaw(error_code);
    kernel_log.write("\n");
    halt.haltLoop();
}

pub export fn invalidOpcodeHandlerCommon(frame: *const TrapFrame) callconv(.winapi) noreturn {
    asm volatile ("cli");
    writeTrapSummary("INVALID OPCODE", frame);
    halt.haltLoop();
}

pub export fn divideErrorHandlerCommon(frame: *const TrapFrame) callconv(.winapi) noreturn {
    asm volatile ("cli");
    writeTrapSummary("DIVIDE ERROR", frame);
    halt.haltLoop();
}

pub export fn breakpointHandlerCommon(frame: *const TrapFrame) callconv(.winapi) noreturn {
    asm volatile ("cli");
    writeTrapSummary("BREAKPOINT", frame);
    halt.haltLoop();
}

pub export fn fatalUserTrapDispatch(vec: u64, frame: *const TrapFrame) callconv(.winapi) void {
    asm volatile ("cli");
    var context = frame.*;
    if (stageFaultForUserReturn(vec, 0, 0, &context)) {
        fatalExceptionResumeWorkFrameForCurrentCpuFromAsm().* = context;
        return;
    }
    const label = switch (vec) {
        0 => "DIVIDE ERROR",
        3 => "BREAKPOINT",
        6 => "INVALID OPCODE",
        else => "TRAP",
    };
    writeTrapSummary(label, frame);
    if (vec == 3) page_fault_log.logUserTrapStack(frame);
    kernel_log.write("  ACTION=terminate process\n");
    resumeAfterFatalUserException(
        scheduler.currentPrincipal(),
        @intCast(vec),
        fatalExceptionResumeWorkFrameForCurrentCpuFromAsm(),
    );
}

const NativeSignalFrame = extern struct {
    magic: u64,
    size: u32,
    signo: u32,
    pkru: u64,
    xstate_features: u64,
    context: TrapFrame,
    x_state: [process_abi.signal_xstate_size]u8,
};

comptime {
    if (@offsetOf(NativeSignalFrame, "size") != process_abi.signal_frame_size_offset or
        @offsetOf(NativeSignalFrame, "signo") != process_abi.signal_frame_signo_offset or
        @offsetOf(NativeSignalFrame, "pkru") != process_abi.signal_frame_pkru_offset or
        @offsetOf(NativeSignalFrame, "xstate_features") != process_abi.signal_frame_xstate_features_offset)
        @compileError("native signal frame header offsets mismatch");
    if (@offsetOf(NativeSignalFrame, "context") != process_abi.signal_frame_context_offset) @compileError("native signal frame context offset mismatch");
    if (@offsetOf(NativeSignalFrame, "x_state") != process_abi.signal_frame_xstate_offset) @compileError("native signal frame xstate offset mismatch");
    if (@sizeOf(NativeSignalFrame) != process_abi.signal_frame_size) @compileError("native signal frame size mismatch");
}

pub fn stagePendingSignalForUserReturn(frame: *TrapFrame) void {
    if ((frame.cs & 3) != 3 or (frame.ss & 3) != 3) return;
    const claimed = scheduler.claimCurrentSignalForUserReturn(frame.rip) orelse return;
    // A scalar IPC may return without ever saving. Materialize the source
    // image before signal copy; after a switch this helper is deliberately a
    // no-op, because hardware still holds the outgoing thread's registers.
    if (!@import("builtin").is_test) @import("xstate_runtime.zig").saveIpcLiveIfNeeded();
    const destination = @import("signal_stack.zig").layout(claimed.scratch_base, claimed.scratch_size, frame.rsp) orelse {
        scheduler.restoreClaimedSignal(claimed);
        return;
    };
    const signal_frame_va = destination.frame_va;
    var signal_frame = NativeSignalFrame{
        .magic = process_abi.signal_frame_magic,
        .size = process_abi.signal_frame_size,
        .signo = claimed.signo,
        .pkru = undefined,
        .xstate_features = process_abi.signal_xstate_feature_mask,
        .context = frame.*,
        .x_state = undefined,
    };
    // PKRU and XState come from the same saved image of the interrupted
    // thread; hardware PKRU is deliberately not changed for the handler.
    if (!scheduler.copyCurrentSignalState(&signal_frame.x_state, &signal_frame.pkru)) {
        scheduler.restoreClaimedSignal(claimed);
        return;
    }
    if (!user_copy.copyBytesToUserVa(
        scheduler.currentPrincipal(),
        signal_frame_va,
        std.mem.asBytes(&signal_frame),
    )) {
        scheduler.restoreClaimedSignal(claimed);
        return;
    }
    frame.rdi = signal_frame_va;
    frame.rip = claimed.entry;
    frame.rsp = destination.runtime_rsp;
}

fn stageFaultForUserReturn(vector: u64, error_code: u64, address: u64, frame: *TrapFrame) bool {
    const delivery = scheduler.claimCurrentFault() orelse return false;
    const FaultFrame = extern struct {
        signal: NativeSignalFrame,
        vector: u64,
        error_code: u64,
        address: u64,
    };
    comptime std.debug.assert(@sizeOf(FaultFrame) == process_abi.fault_frame_size);
    var fault: FaultFrame = .{
        .signal = .{
            .magic = process_abi.signal_frame_magic,
            .size = process_abi.fault_frame_size,
            .signo = 0,
            .pkru = undefined,
            .xstate_features = process_abi.signal_xstate_feature_mask,
            .context = frame.*,
            .x_state = undefined,
        },
        .vector = vector,
        .error_code = error_code,
        .address = address,
    };
    if (!scheduler.copyCurrentSignalState(&fault.signal.x_state, &fault.signal.pkru) or
        !user_copy.copyBytesToUserVa(scheduler.currentPrincipal(), delivery.frame_va, std.mem.asBytes(&fault)))
    {
        _ = scheduler.completeCurrentFault(delivery.frame_va);
        return false;
    }
    frame.rdi = delivery.frame_va;
    frame.rip = delivery.entry;
    // Dedicated stack grows below the saved frame. Registration reserves a
    // full runtime stack below this pointer; do not skip that usable space.
    frame.rsp = delivery.frame_va;
    return true;
}

pub export fn timerInterruptDispatch(frame: *TrapFrame) callconv(.winapi) void {
    if (comptime @import("smp_perf.zig").enabled) @import("smp_perf.zig").sampleTimerPc(frame.cs & 3 == 3, frame.rip);
    if (comptime @import("wake_trace.zig").enabled) @import("wake_trace.zig").record(.timer_receive, frame.cs & 3, 0, scheduler.currentThread());
    const diagnostic_scope = lock_diagnostics.enterInterrupt((frame.cs & 3) == 3);
    const profile_from_user = if (@import("lock_profile.zig").enabled) (frame.cs & 3) == 3 else false;
    if (comptime @import("lock_profile.zig").enabled) @import("lock_profile.zig").irqEnter(profile_from_user);
    defer if (comptime @import("lock_profile.zig").enabled) @import("lock_profile.zig").irqLeave(profile_from_user);
    defer diagnostic_scope.end();
    @import("realtime_clock.zig").serviceTimerClock();
    lapic.eoiLegacyPicMaster();
    lapic.eoi();
    const user_mode = ((frame.cs & 0x3) == 0x3) and ((frame.ss & 0x3) == 0x3);
    if (!scheduler.isBootstrapSchedulerCpu()) {
        if (user_mode) {
            if (!scheduler.apUserThreadCanContinue()) {
                // STOP can beat its lifecycle IPI to this timer boundary.
                // Capture the live user frame before redispatch publishes idle;
                // CONT must not resume the previous syscall's saved stack.
                _ = scheduler.quiesceStoppedCurrentUserThread(frame);
                lock_diagnostics.assertRootEmpty();
                smp.returnCurrentApAfterTimerInterrupt();
            }
            // Stage pending state in the outgoing frame before preemption
            // transfers CPU ownership. AP redispatch also stages signals
            // which arrive after this snapshot or while the thread is idle.
            _ = scheduler.consumeWakeReschedule(frame);
            stagePendingSignalForUserReturn(frame);
            switch (scheduler.preemptApUserThread(boot_static.scheduler_slice_ticks, frame)) {
                .continue_running => {},
                .preempt => {
                    lock_diagnostics.assertRootEmpty();
                    smp.returnCurrentApAfterTimerInterrupt();
                },
                .invalid => {
                    // STOP can also win after the readiness probe but before
                    // the slice transition acquires the thread table.
                    _ = scheduler.quiesceStoppedCurrentUserThread(frame);
                    lock_diagnostics.assertRootEmpty();
                    smp.returnCurrentApAfterTimerInterrupt();
                },
            }
            _ = lapic.armTimer(lapic.timerSliceCount(boot_static.lapic_timer_initial_count, @intCast(boot_static.scheduler_slice_ticks)));
            return;
        }
        // AP timer interrupts can arrive while a user thread is executing a
        // syscall or another kernel path. That CPU is not idle; keep its
        // current thread/cr3 intact and return to the interrupted kernel frame.
        scheduler.deferApUserSlice(boot_static.scheduler_slice_ticks);
        _ = lapic.armTimer(lapic.timerSliceCount(boot_static.lapic_timer_initial_count, @intCast(boot_static.scheduler_slice_ticks)));
        return;
    }
    const clock = @import("realtime_clock.zig");
    const clockevent = @import("clockevent.zig");
    // Every BSP timer IRQ keeps the 32-bit HPET extension alive in HPET
    // mode, including before runtime readiness; clockevent retains a 1ms tick.
    const now_ns = clock.monotonicNs();
    const next_tick = if (now_ns) |now| now / 1_000_000 else clock.bootstrapFallbackTick(scheduler.lapic_tick_count);
    const tick_elapsed = next_tick > scheduler.lapic_tick_count;
    clockevent.recordTimerInterrupt(now_ns, tick_elapsed);
    if (tick_elapsed) @atomicStore(u64, &scheduler.lapic_tick_count, next_tick, .monotonic);
    defer clockevent.rearmAfterTimerInterrupt();
    @import("realtime_clock.zig").updateFromBootstrapTimer();
    if (!kernel_runtime.kernel_state_ready) return;
    syscalls.completePendingTimerFdWaitersFromInterrupt(now_ns orelse next_tick *| 1_000_000, user_mode);
    // Thread deadlines use this IRQ's true now even between maintenance ticks.
    // Ring-0 returns retain wake_reschedule for the existing safe user return
    // or idle dispatch; never save an interrupted kernel frame as user state.
    switch (scheduler.wakeExpiredTimers(now_ns orelse scheduler.lapic_tick_count *| 1_000_000)) {
        .complete => {},
        .more_due => clockevent.recordDeliveryOutcome(.thread_more_due),
        .publish_failed => clockevent.recordDeliveryOutcome(.thread_publish_failed),
    }
    // A sub-ms deadline IRQ is not a scheduler tick.
    if (!tick_elapsed) {
        if (user_mode) {
            _ = scheduler.consumeWakeReschedule(frame);
            stagePendingSignalForUserReturn(frame);
        }
        return;
    }
    syscalls.completeProcessSignalTimersFromInterrupt(scheduler.lapic_tick_count, user_mode);
    syscalls.completePendingIrqFdWaitersFromInterrupt(user_mode);
    scheduler.retryPendingThreadMaintenance();
    if (!user_mode) return;
    if (boot_static.scheduler_slice_ticks != 0) {
        _ = scheduler.preemptBootstrapThread(boot_static.scheduler_slice_ticks, frame);
    }
    _ = scheduler.consumeWakeReschedule(frame);
    stagePendingSignalForUserReturn(frame);
}

pub export fn deviceInterruptDispatch(frame: *TrapFrame) callconv(.winapi) void {
    const diagnostic_scope = lock_diagnostics.enterInterrupt((frame.cs & 3) == 3);
    const profile_from_user = if (@import("lock_profile.zig").enabled) (frame.cs & 3) == 3 else false;
    if (comptime @import("lock_profile.zig").enabled) @import("lock_profile.zig").irqEnter(profile_from_user);
    defer if (comptime @import("lock_profile.zig").enabled) @import("lock_profile.zig").irqLeave(profile_from_user);
    defer diagnostic_scope.end();
    defer smp.acknowledgeInterruptDrain();
    const active_vector = lapic.activeInterruptVectorInRange(
        device_interrupt_vector,
        device_interrupt_vector_count,
    ) orelse {
        lapic.eoi();
        return;
    };
    const sci = active_vector == platform_device.sci_vector;
    platform_device.maskWiredBeforeEoi(active_vector);
    const gpio = active_vector == platform_device.gpio_vector;
    const id: platform_device.ResourceId = if (sci) .acpi_ec else if (gpio) .gpio else .i8042;
    if ((sci or gpio) and !platform_device.maskLevelBeforeEoi(id))
        @panic("platform level IRQ could not be masked before EOI");
    lapic.eoi();
    if (!kernel_runtime.kernel_state_ready) return;
    var ignored_wake_owners: [16]kernel.PrincipalId = undefined;
    if (sci or gpio or active_vector == platform_device.interrupt_vector) {
        const source = platform_device.interruptSourceFor(id) orelse return;
        _ = kernel_runtime.kernel_state_global.recordInterruptEvent(.{ .platform = source },
            @intCast(platform_device.interruptGsi(id)), ignored_wake_owners[0..]);
    } else {
        const route = pci.interruptRouteForVector(active_vector) orelse return;
        _ = kernel_runtime.kernel_state_global.recordDeviceInterruptEvent(route.device, route.entry, ignored_wake_owners[0..]);
    }
    syscalls.completeDeviceIrqFdWaitersFromInterrupt((frame.cs & 3) == 3 and (frame.ss & 3) == 3);
    if ((frame.cs & 3) == 3 and (frame.ss & 3) == 3) {
        _ = scheduler.consumeWakeReschedule(frame);
        stagePendingSignalForUserReturn(frame);
    }
}

pub export fn schedulerMaintenanceIpiDispatch(frame: *TrapFrame) callconv(.winapi) void {
    // The assembly wake stub sends ring-0 arrivals here, not to the ring-3
    // scheduler dispatcher. Count them once; nested user maintenance is RPL3.
    if ((frame.cs & 3) != 3) {
        if (comptime @import("wake_trace.zig").enabled) @import("wake_trace.zig").record(.ipi_receive, 0, 0, scheduler.currentThread());
        // A ring-0 vector consumed the hardware edge too. Clear only the
        // NOTIFY token so a later idle publication gets a fresh edge; leave
        // the scheduler request pending until a safe user return boundary.
        smp.receiveNotifyWake();
    }
    const diagnostic_scope = lock_diagnostics.enterInterrupt((frame.cs & 3) == 3);
    const profile_from_user = if (@import("lock_profile.zig").enabled) (frame.cs & 3) == 3 else false;
    if (comptime @import("lock_profile.zig").enabled) @import("lock_profile.zig").irqEnter(profile_from_user);
    defer if (comptime @import("lock_profile.zig").enabled) @import("lock_profile.zig").irqLeave(profile_from_user);
    defer diagnostic_scope.end();
    schedulerMaintenanceIpiBody();
    if ((frame.cs & 3) == 3 and (frame.ss & 3) == 3) {
        _ = scheduler.consumeWakeReschedule(frame);
        stagePendingSignalForUserReturn(frame);
    }
}

inline fn schedulerMaintenanceIpiBody() void {
    user_copy.acknowledgePendingTlbShootdown();
    @import("clockevent.zig").rearm();
    lapic.eoi();
    smp.acknowledgeInterruptDrain();
}

pub export fn schedulerWakeIpiDispatch(frame: *TrapFrame) callconv(.winapi) void {
    if (comptime @import("wake_trace.zig").enabled) @import("wake_trace.zig").record(.ipi_receive, 0, 0, scheduler.currentThread());
    smp.receiveNotifyWake();
    const diagnostic_scope = lock_diagnostics.enterInterrupt((frame.cs & 3) == 3);
    const profile_from_user = if (@import("lock_profile.zig").enabled) (frame.cs & 3) == 3 else false;
    if (comptime @import("lock_profile.zig").enabled) @import("lock_profile.zig").irqEnter(profile_from_user);
    defer if (comptime @import("lock_profile.zig").enabled) @import("lock_profile.zig").irqLeave(profile_from_user);
    defer diagnostic_scope.end();
    // This is a direct helper call, not another hardware IRQ entry. Enter the
    // diagnostic context only once for the wake vector's maintenance work.
    schedulerMaintenanceIpiBody();
    // A lifecycle IPI can interrupt a target while it is executing a syscall
    // and holding kernel locks.  Saving that ring-0 trap frame as a stopped
    // user context would abandon the syscall before its deferred unlocks run.
    // Let kernel work return normally; the lifecycle owner will send another
    // IPI and quiesce the thread once it reaches a ring-3 boundary.
    if ((frame.cs & 3) != 3) return;
    if (scheduler.quiesceStoppedCurrentUserThread(frame)) {
        if (!scheduler.isBootstrapSchedulerCpu()) {
            lock_diagnostics.assertRootEmpty();
            smp.returnCurrentApToIdleFromInterrupt();
        }
        while (!scheduler.loadNextReadyThread(frame)) {
            asm volatile ("sti; hlt; cli" ::: .{ .memory = true });
        }
        return;
    }
    // A normal remote wake reaches this vector with a runnable entity already
    // queued on this CPU.  Switch at the interrupt boundary instead of merely
    // returning to an unrelated user thread and waiting for its timeslice.
    _ = scheduler.handoffToBestReadyThreadForWakeIpi(frame);
    stagePendingSignalForUserReturn(frame);
}

pub export fn pageFaultHandlerStub() callconv(.naked) noreturn {
    asm volatile (
        \\push %r10
        \\mov kernel_cr3_entry_value(%rip), %r10
        \\mov %r10, %cr3
        \\pop %r10
        \\push %rax
        \\push %rbx
        \\push %rcx
        \\push %rdx
        \\push %rsi
        \\push %rdi
        \\push %rbp
        \\push %r8
        \\push %r9
        \\push %r10
        \\push %r11
        \\push %r12
        \\push %r13
        \\push %r14
        \\push %r15
        \\mov 136(%rsp), %rax
        \\and $0x3, %rax
        \\cmp $0x3, %rax
        \\jne 9f
    ++ asmCallAligned("leaveUserFromAsm") ++ asmCallAligned("saveCurrentThreadXState") ++ asmCallAligned("pageFaultWorkFrameForCurrentCpuFromAsm") ++
        \\mov %rax, %r12
    ++ asmCopyStackFrameToWorkFramePointer(exception_trap_frame_qword_count) ++
        \\mov %r12, %rcx
    ++ asmCallAligned("pageFaultDispatch") ++ std.fmt.comptimePrint("\ncmp ${d}, %rax\n", .{page_fault_resume_saved_frame}) ++
        \\je 7f
        \\test %rax, %rax
        \\jz 8f
    ++ asmCallAligned("restoreCurrentThreadXState") ++
        \\mov %r12, %rax
    ++ asmStageUserReturnFromWorkFramePointer(exception_trap_frame_iret_offset) ++
        \\jmp userReturnToSavedFrame
        \\7:
    ++ asmCallAligned("restoreCurrentThreadXState") ++ asmCallAligned("fatalExceptionResumeWorkFrameForCurrentCpuFromAsm") ++ asmStageUserReturnFromWorkFramePointer(trap_frame_iret_offset) ++
        \\jmp userReturnToSavedFrame
        \\8:
        \\mov $14, %rcx
        \\mov %r12, %rdx
    ++ asmCallAligned("fatalUserExceptionWithErrorDispatch") ++ asmCallAligned("restoreCurrentThreadXState") ++ asmCallAligned("fatalExceptionResumeWorkFrameForCurrentCpuFromAsm") ++ asmStageUserReturnFromWorkFramePointer(trap_frame_iret_offset) ++
        \\jmp userReturnToSavedFrame
        \\9:
        \\mov %rsp, %rcx
        \\mov %rsp, %r15
        \\and $-16, %rsp
        \\sub $32, %rsp
        \\call pageFaultDispatch
        \\mov %r15, %rsp
        \\test %rax, %rax
        \\jz 1f
        \\mov 136(%rsp), %rax
        \\and $0x3, %rax
        \\cmp $0x3, %rax
        \\jne 2f
    ++ asmCallAligned("restoreCurrentThreadXState") ++
        \\mov %rsp, %rax
    ++ asmStageUserReturnFromWorkFramePointer(exception_trap_frame_iret_offset) ++
        \\jmp userReturnToSavedFrame
        \\2:
        \\pop %r15
        \\pop %r14
        \\pop %r13
        \\pop %r12
        \\pop %r11
        \\pop %r10
        \\pop %r9
        \\pop %r8
        \\pop %rbp
        \\pop %rdi
        \\pop %rsi
        \\pop %rdx
        \\pop %rcx
        \\pop %rbx
        \\pop %rax
        \\add $8, %rsp
        \\iretq
        \\1:
        \\mov %rsp, %rdx
        \\mov %rsp, %r15
        \\and $-16, %rsp
        \\sub $32, %rsp
        \\mov $14, %rcx
        \\call exceptionWithErrorCommon
        \\ud2
    );
}

pub export fn doubleFaultHandlerStub() callconv(.naked) noreturn {
    asm volatile (
        \\push %r10
        \\mov kernel_cr3_entry_value(%rip), %r10
        \\mov %r10, %cr3
        \\pop %r10
        \\mov (%rsp), %rdi
        \\mov %rdi, %rcx
        \\and $-16, %rsp
        \\sub $8, %rsp
        \\jmp doubleFaultHandlerCommon
    );
}

pub export fn timerInterruptHandlerStub() callconv(.naked) noreturn {
    if (debug_skip_kernel_fx_state) {
        asm volatile (
            \\push %r10
            \\mov kernel_cr3_entry_value(%rip), %r10
            \\mov %r10, %cr3
            \\pop %r10
            \\push %rax
            \\push %rbx
            \\push %rcx
            \\push %rdx
            \\push %rsi
            \\push %rdi
            \\push %rbp
            \\push %r8
            \\push %r9
            \\push %r10
            \\push %r11
            \\push %r12
            \\push %r13
            \\push %r14
            \\push %r15
            \\mov 128(%rsp), %rax
            \\and $0x3, %rax
            \\cmp $0x3, %rax
            \\jne 9f
        ++ asmCallAligned("leaveUserFromAsm") ++ asmCopyUserInterruptFrameToCpuWorkFrame("timer_interrupt_work_frames") ++
            \\mov (%rsp), %r12
            \\mov %r12, %rcx
        ++ asmCallAligned("timerInterruptDispatch") ++
            \\mov (%rsp), %r12
            \\add $8, %rsp
            \\mov %r12, %rax
        ++ asmStageUserReturnFromWorkFramePointer(trap_frame_iret_offset) ++
            \\jmp userReturnToSavedFrame
            \\9:
        ++ asmDispatchKernelInterruptPreservingFx("timerInterruptDispatch") ++
            \\pop %r15
            \\pop %r14
            \\pop %r13
            \\pop %r12
            \\pop %r11
            \\pop %r10
            \\pop %r9
            \\pop %r8
            \\pop %rbp
            \\pop %rdi
            \\pop %rsi
            \\pop %rdx
            \\pop %rcx
            \\pop %rbx
            \\pop %rax
            \\iretq
        );
    } else {
        asm volatile (
            \\push %r10
            \\mov kernel_cr3_entry_value(%rip), %r10
            \\mov %r10, %cr3
            \\pop %r10
            \\push %rax
            \\push %rbx
            \\push %rcx
            \\push %rdx
            \\push %rsi
            \\push %rdi
            \\push %rbp
            \\push %r8
            \\push %r9
            \\push %r10
            \\push %r11
            \\push %r12
            \\push %r13
            \\push %r14
            \\push %r15
            \\mov 128(%rsp), %rax
            \\and $0x3, %rax
            \\cmp $0x3, %rax
            \\jne 9f
        ++ asmCallAligned("leaveUserFromAsm") ++ asmCopyUserInterruptFrameToCpuWorkFrame("timer_interrupt_work_frames") ++
            asmCallAligned("saveCurrentThreadXState") ++
            \\mov (%rsp), %r12
            \\mov %r12, %rcx
        ++ asmCallAligned("timerInterruptDispatch") ++ asmCallAligned("restoreCurrentThreadXState") ++
            \\mov (%rsp), %r12
            \\add $8, %rsp
            \\mov %r12, %rax
        ++ asmStageUserReturnFromWorkFramePointer(trap_frame_iret_offset) ++
            \\jmp userReturnToSavedFrame
            \\9:
        ++ asmDispatchKernelInterruptPreservingFx("timerInterruptDispatch") ++
            \\pop %r15
            \\pop %r14
            \\pop %r13
            \\pop %r12
            \\pop %r11
            \\pop %r10
            \\pop %r9
            \\pop %r8
            \\pop %rbp
            \\pop %rdi
            \\pop %rsi
            \\pop %rdx
            \\pop %rcx
            \\pop %rbx
            \\pop %rax
            \\iretq
        );
    }
}

pub export fn deviceInterruptHandlerStub() callconv(.naked) noreturn {
    if (debug_skip_kernel_fx_state) {
        asm volatile (
            \\push %r10
            \\mov kernel_cr3_entry_value(%rip), %r10
            \\mov %r10, %cr3
            \\pop %r10
            \\push %rax
            \\push %rbx
            \\push %rcx
            \\push %rdx
            \\push %rsi
            \\push %rdi
            \\push %rbp
            \\push %r8
            \\push %r9
            \\push %r10
            \\push %r11
            \\push %r12
            \\push %r13
            \\push %r14
            \\push %r15
            \\mov 128(%rsp), %rax
            \\and $0x3, %rax
            \\cmp $0x3, %rax
            \\jne 9f
        ++ asmCallAligned("leaveUserFromAsm") ++ asmCopyUserInterruptFrameToCpuWorkFrame("timer_interrupt_work_frames") ++
            \\mov (%rsp), %r12
            \\mov %r12, %rcx
        ++ asmCallAligned("deviceInterruptDispatch") ++
            \\mov (%rsp), %r12
            \\add $8, %rsp
            \\mov %r12, %rax
        ++ asmStageUserReturnFromWorkFramePointer(trap_frame_iret_offset) ++
            \\jmp userReturnToSavedFrame
            \\9:
        ++ asmDispatchKernelInterruptPreservingFx("deviceInterruptDispatch") ++
            \\pop %r15
            \\pop %r14
            \\pop %r13
            \\pop %r12
            \\pop %r11
            \\pop %r10
            \\pop %r9
            \\pop %r8
            \\pop %rbp
            \\pop %rdi
            \\pop %rsi
            \\pop %rdx
            \\pop %rcx
            \\pop %rbx
            \\pop %rax
            \\iretq
        );
    } else {
        asm volatile (
            \\push %r10
            \\mov kernel_cr3_entry_value(%rip), %r10
            \\mov %r10, %cr3
            \\pop %r10
            \\push %rax
            \\push %rbx
            \\push %rcx
            \\push %rdx
            \\push %rsi
            \\push %rdi
            \\push %rbp
            \\push %r8
            \\push %r9
            \\push %r10
            \\push %r11
            \\push %r12
            \\push %r13
            \\push %r14
            \\push %r15
            \\mov 128(%rsp), %rax
            \\and $0x3, %rax
            \\cmp $0x3, %rax
            \\jne 9f
        ++ asmCallAligned("leaveUserFromAsm") ++ asmCopyUserInterruptFrameToCpuWorkFrame("timer_interrupt_work_frames") ++
            asmCallAligned("saveCurrentThreadXState") ++
            \\mov (%rsp), %r12
            \\mov %r12, %rcx
        ++ asmCallAligned("deviceInterruptDispatch") ++ asmCallAligned("restoreCurrentThreadXState") ++
            \\mov (%rsp), %r12
            \\add $8, %rsp
            \\mov %r12, %rax
        ++ asmStageUserReturnFromWorkFramePointer(trap_frame_iret_offset) ++
            \\jmp userReturnToSavedFrame
            \\9:
        ++ asmDispatchKernelInterruptPreservingFx("deviceInterruptDispatch") ++
            \\pop %r15
            \\pop %r14
            \\pop %r13
            \\pop %r12
            \\pop %r11
            \\pop %r10
            \\pop %r9
            \\pop %r8
            \\pop %rbp
            \\pop %rdi
            \\pop %rsi
            \\pop %rdx
            \\pop %rcx
            \\pop %rbx
            \\pop %rax
            \\iretq
        );
    }
}

pub export fn schedulerWakeIpiHandlerStub() callconv(.naked) noreturn {
    asm volatile (
        \\push %r10
        \\mov kernel_cr3_entry_value(%rip), %r10
        \\mov %r10, %cr3
        \\pop %r10
        \\push %rax
        \\push %rbx
        \\push %rcx
        \\push %rdx
        \\push %rsi
        \\push %rdi
        \\push %rbp
        \\push %r8
        \\push %r9
        \\push %r10
        \\push %r11
        \\push %r12
        \\push %r13
        \\push %r14
        \\push %r15
        \\mov 128(%rsp), %rax
        \\and $0x3, %rax
        \\cmp $0x3, %rax
        \\jne 9f
    ++ asmCallAligned("leaveUserFromAsm") ++ asmCopyUserInterruptFrameToCpuWorkFrame("timer_interrupt_work_frames") ++
        asmCallAligned("saveCurrentThreadXState") ++
        \\mov (%rsp), %r12
        \\mov %r12, %rcx
    ++ asmCallAligned("schedulerWakeIpiDispatch") ++ asmCallAligned("restoreCurrentThreadXState") ++
        \\mov (%rsp), %r12
        \\add $8, %rsp
        \\mov %r12, %rax
    ++ asmStageUserReturnFromWorkFramePointer(trap_frame_iret_offset) ++
        \\jmp userReturnToSavedFrame
        \\9:
    ++ asmDispatchKernelInterruptPreservingFx("schedulerMaintenanceIpiDispatch") ++
        \\pop %r15
        \\pop %r14
        \\pop %r13
        \\pop %r12
        \\pop %r11
        \\pop %r10
        \\pop %r9
        \\pop %r8
        \\pop %rbp
        \\pop %rdi
        \\pop %rsi
        \\pop %rdx
        \\pop %rcx
        \\pop %rbx
        \\pop %rax
        \\iretq
    );
}

pub export fn generalProtectionHandlerStub() callconv(.naked) noreturn {
    asm volatile (
        \\push %r10
        \\mov kernel_cr3_entry_value(%rip), %r10
        \\mov %r10, %cr3
        \\pop %r10
        \\push %rax
        \\push %rbx
        \\push %rcx
        \\push %rdx
        \\push %rsi
        \\push %rdi
        \\push %rbp
        \\push %r8
        \\push %r9
        \\push %r10
        \\push %r11
        \\push %r12
        \\push %r13
        \\push %r14
        \\push %r15
    ++ asmExceptionWithErrorHandlerBody(13));
}

pub export fn invalidTssHandlerStub() callconv(.naked) noreturn {
    asm volatile (
        \\push %r10
        \\mov kernel_cr3_entry_value(%rip), %r10
        \\mov %r10, %cr3
        \\pop %r10
        \\push %rax
        \\push %rbx
        \\push %rcx
        \\push %rdx
        \\push %rsi
        \\push %rdi
        \\push %rbp
        \\push %r8
        \\push %r9
        \\push %r10
        \\push %r11
        \\push %r12
        \\push %r13
        \\push %r14
        \\push %r15
    ++ asmExceptionWithErrorHandlerBody(10));
}

pub export fn segmentNotPresentHandlerStub() callconv(.naked) noreturn {
    asm volatile (
        \\push %r10
        \\mov kernel_cr3_entry_value(%rip), %r10
        \\mov %r10, %cr3
        \\pop %r10
        \\push %rax
        \\push %rbx
        \\push %rcx
        \\push %rdx
        \\push %rsi
        \\push %rdi
        \\push %rbp
        \\push %r8
        \\push %r9
        \\push %r10
        \\push %r11
        \\push %r12
        \\push %r13
        \\push %r14
        \\push %r15
    ++ asmExceptionWithErrorHandlerBody(11));
}

pub export fn stackSegmentFaultHandlerStub() callconv(.naked) noreturn {
    asm volatile (
        \\push %r10
        \\mov kernel_cr3_entry_value(%rip), %r10
        \\mov %r10, %cr3
        \\pop %r10
        \\push %rax
        \\push %rbx
        \\push %rcx
        \\push %rdx
        \\push %rsi
        \\push %rdi
        \\push %rbp
        \\push %r8
        \\push %r9
        \\push %r10
        \\push %r11
        \\push %r12
        \\push %r13
        \\push %r14
        \\push %r15
    ++ asmExceptionWithErrorHandlerBody(12));
}

pub export fn divideErrorHandlerStub() callconv(.naked) noreturn {
    asm volatile (
        \\push %r10
        \\mov kernel_cr3_entry_value(%rip), %r10
        \\mov %r10, %cr3
        \\pop %r10
        \\push %rax
        \\push %rbx
        \\push %rcx
        \\push %rdx
        \\push %rsi
        \\push %rdi
        \\push %rbp
        \\push %r8
        \\push %r9
        \\push %r10
        \\push %r11
        \\push %r12
        \\push %r13
        \\push %r14
        \\push %r15
    ++ asmCallAligned("trapFaultWorkFrameForCurrentCpuFromAsm") ++
        \\mov %rax, %r12
    ++ asmCopyStackFrameToWorkFramePointer(trap_frame_qword_count) ++
        \\mov 128(%r12), %rax
        \\and $0x3, %rax
        \\cmp $0x3, %rax
        \\jne 1f
    ++ asmCallAligned("leaveUserFromAsm") ++ asmCallAligned("saveCurrentThreadXState") ++
        \\mov $0, %rcx
        \\mov %r12, %rdx
    ++ asmCallAligned("fatalUserTrapDispatch") ++ asmCallAligned("restoreCurrentThreadXState") ++ asmCallAligned("fatalExceptionResumeWorkFrameForCurrentCpuFromAsm") ++ asmStageUserReturnFromWorkFramePointer(trap_frame_iret_offset) ++
        \\jmp userReturnToSavedFrame
        \\1:
        \\mov %r12, %rcx
    ++ asmCallAligned("divideErrorHandlerCommon") ++
        \\ud2
    );
}

pub export fn breakpointHandlerStub() callconv(.naked) noreturn {
    asm volatile (
        \\push %r10
        \\mov kernel_cr3_entry_value(%rip), %r10
        \\mov %r10, %cr3
        \\pop %r10
        \\push %rax
        \\push %rbx
        \\push %rcx
        \\push %rdx
        \\push %rsi
        \\push %rdi
        \\push %rbp
        \\push %r8
        \\push %r9
        \\push %r10
        \\push %r11
        \\push %r12
        \\push %r13
        \\push %r14
        \\push %r15
    ++ asmCallAligned("trapFaultWorkFrameForCurrentCpuFromAsm") ++
        \\mov %rax, %r12
    ++ asmCopyStackFrameToWorkFramePointer(trap_frame_qword_count) ++
        \\mov 128(%r12), %rax
        \\and $0x3, %rax
        \\cmp $0x3, %rax
        \\jne 1f
    ++ asmCallAligned("leaveUserFromAsm") ++ asmCallAligned("saveCurrentThreadXState") ++
        \\mov $3, %rcx
        \\mov %r12, %rdx
    ++ asmCallAligned("fatalUserTrapDispatch") ++ asmCallAligned("restoreCurrentThreadXState") ++ asmCallAligned("fatalExceptionResumeWorkFrameForCurrentCpuFromAsm") ++ asmStageUserReturnFromWorkFramePointer(trap_frame_iret_offset) ++
        \\jmp userReturnToSavedFrame
        \\1:
        \\mov %r12, %rcx
    ++ asmCallAligned("breakpointHandlerCommon") ++
        \\ud2
    );
}

pub export fn invalidOpcodeHandlerStub() callconv(.naked) noreturn {
    asm volatile (
        \\push %r10
        \\mov kernel_cr3_entry_value(%rip), %r10
        \\mov %r10, %cr3
        \\pop %r10
        \\push %rax
        \\push %rbx
        \\push %rcx
        \\push %rdx
        \\push %rsi
        \\push %rdi
        \\push %rbp
        \\push %r8
        \\push %r9
        \\push %r10
        \\push %r11
        \\push %r12
        \\push %r13
        \\push %r14
        \\push %r15
    ++ asmCallAligned("trapFaultWorkFrameForCurrentCpuFromAsm") ++
        \\mov %rax, %r12
    ++ asmCopyStackFrameToWorkFramePointer(trap_frame_qword_count) ++
        \\mov 128(%r12), %rax
        \\and $0x3, %rax
        \\cmp $0x3, %rax
        \\jne 1f
    ++ asmCallAligned("leaveUserFromAsm") ++ asmCallAligned("saveCurrentThreadXState") ++
        \\mov $6, %rcx
        \\mov %r12, %rdx
    ++ asmCallAligned("fatalUserTrapDispatch") ++ asmCallAligned("restoreCurrentThreadXState") ++ asmCallAligned("fatalExceptionResumeWorkFrameForCurrentCpuFromAsm") ++ asmStageUserReturnFromWorkFramePointer(trap_frame_iret_offset) ++
        \\jmp userReturnToSavedFrame
        \\1:
        \\mov %r12, %rcx
    ++ asmCallAligned("invalidOpcodeHandlerCommon") ++
        \\ud2
    );
}
