//! Per-process SYSCALL admission by the executing thread's PKRU.
//!
//! Why the kernel: a SYSCALL executed by any code in the process enters here
//! directly; no user-mode component can interpose on it, and the PKRU that was
//! live at that instruction is reliably observable only at kernel entry (the
//! kernel does not change PKRU on entry). A personality that isolates its own
//! state with a protection key can then require every native call to come
//! from code that has opened that key. The kernel holds no notion of which
//! key or domain means what: it compares bits that the creator supplied.
const std = @import("std");
const process_abi = @import("kernel_abi_root").process_abi;

pub const Gate = struct {
    mask: u32 = 0,
    value: u32 = 0,

    pub const none: Gate = .{};

    pub fn enabled(self: Gate) bool {
        return self.mask != 0;
    }

    /// A gate with mask 0 admits everything without reading PKRU, so a
    /// process created without the flag never executes RDPKRU (which faults
    /// with #UD on CPUs where CR4.PKE is clear).
    pub fn admits(self: Gate, pkru: u32) bool {
        return (pkru & self.mask) == self.value;
    }
};

pub const DecodeError = error{ Invalid, Unsupported };

/// PROCESS_CREATE RDI flags and R9, all of the request's scalar validation.
/// The user-buffer preflight and createProcess both call this, so a bad
/// scalar fails before any grant-array access (which may issue a pager
/// request). A value bit outside mask could never match and would make the
/// process unable to issue any syscall; reject it instead.
pub fn decodeCreate(flags: u64, word: u64, pku_enabled: bool) DecodeError!Gate {
    if ((flags & ~process_abi.process_known_flags_mask) != 0) return error.Invalid;
    if ((flags & process_abi.process_flag_syscall_pkru_gate) == 0) {
        if (word != 0) return error.Invalid;
        return .none;
    }
    const gate: Gate = .{
        .mask = @truncate(word >> process_abi.process_pkru_gate_mask_shift),
        .value = @truncate(word >> process_abi.process_pkru_gate_value_shift),
    };
    if (gate.mask == 0 or (gate.value & ~gate.mask) != 0) return error.Invalid;
    // Without PKE the check could not be evaluated; refusing creation keeps a
    // requested isolation from silently degrading into no isolation.
    if (!pku_enabled) return error.Unsupported;
    return gate;
}

/// PROCESS_EXEC_FROM: the result is the staged image's gate. A gated process
/// may only keep exactly its gate; an ungated one may acquire one. This is
/// what makes "never weakened" hold across image replacement.
pub fn execResult(current: Gate, staged: Gate) ?Gate {
    if (!current.enabled()) return staged;
    if (staged.mask != current.mask or staged.value != current.value) return null;
    return current;
}

test "gate admits only matching PKRU bits and mask zero admits all" {
    const key1_closed: Gate = .{ .mask = 0b1100, .value = 0b1100 };
    try std.testing.expect(key1_closed.admits(0b1100));
    try std.testing.expect(key1_closed.admits(0xffff_fffc));
    try std.testing.expect(!key1_closed.admits(0));
    try std.testing.expect(!key1_closed.admits(0b0100));
    const key1_open: Gate = .{ .mask = 0b1100, .value = 0 };
    try std.testing.expect(key1_open.admits(0b0011));
    try std.testing.expect(!key1_open.admits(0b1000));
    try std.testing.expect(Gate.none.admits(0xffff_ffff));
    try std.testing.expect(!Gate.none.enabled());
}

test "create decoding rejects stray words, empty masks, impossible values, and missing PKE" {
    const flag = process_abi.process_flag_syscall_pkru_gate;
    try std.testing.expectEqual(Gate.none, try decodeCreate(0, 0, false));
    try std.testing.expectError(error.Invalid, decodeCreate(0, 1, true));
    try std.testing.expectError(error.Invalid, decodeCreate(1 << 1, 0, true));
    try std.testing.expectError(error.Invalid, decodeCreate(flag, 0, true));
    try std.testing.expectError(error.Invalid, decodeCreate(flag, (@as(u64, 0b10000) << 32) | 0b1100, true));
    try std.testing.expectError(error.Unsupported, decodeCreate(flag, 0b1100, false));
    const gate = try decodeCreate(flag, (@as(u64, 0b0100) << 32) | 0b1100, true);
    try std.testing.expectEqual(@as(u32, 0b1100), gate.mask);
    try std.testing.expectEqual(@as(u32, 0b0100), gate.value);
}

test "exec keeps or adds a gate and never removes or changes one" {
    const a: Gate = .{ .mask = 0b1100, .value = 0 };
    const b: Gate = .{ .mask = 0b1100, .value = 0b0100 };
    try std.testing.expectEqual(a, execResult(.none, a).?);
    try std.testing.expectEqual(Gate.none, execResult(.none, .none).?);
    try std.testing.expectEqual(a, execResult(a, a).?);
    try std.testing.expectEqual(@as(?Gate, null), execResult(a, .none));
    try std.testing.expectEqual(@as(?Gate, null), execResult(a, b));
}
