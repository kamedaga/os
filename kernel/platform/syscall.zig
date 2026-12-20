const std = @import("std");
const abi = @cImport(@cInclude("pacha/syscall.h"));

comptime {
    @setEvalBranchQuota(50000);
    for (@typeInfo(abi).@"struct".decls) |decl| {
        const prefix = "struct_pacha_";
        if (std.mem.startsWith(u8, decl.name, prefix)) {
            const name = decl.name[prefix.len..];
            const T = @field(abi, decl.name);
            // 全ての空きを明示的な予約フィールドにし、未初期化の隙間を出力しない。
            var end: usize = 0;
            for (@typeInfo(T).@"struct".fields) |field| {
                if (@offsetOf(T, field.name) != end)
                    @compileError("Unexpected padding before pacha_" ++ name ++ "." ++ field.name);
                end += @sizeOf(field.type);
            }
            if (end != @sizeOf(T))
                @compileError("Unexpected trailing padding in pacha_" ++ name);
            if (@sizeOf(T) != @field(abi, "PACHA_SIZE_" ++ name) or
                @alignOf(T) != @field(abi, "PACHA_ALIGN_" ++ name))
                @compileError("ABI size or alignment mismatch for pacha_" ++ name);
        }
    }
    if (@offsetOf(abi.struct_pacha_regs, "r10") != 32 or
        @offsetOf(abi.struct_pacha_delivery, "message") != 8)
        @compileError("Unexpected offset for pacha_regs.r10 or pacha_delivery.message");
}

extern fn sys_dispatch(*anyopaque, *const abi.struct_pacha_regs) i64;

// 保存済みのレジスタを一度だけ読む。短いIPCもCの通常の権限検査を通す。
export fn pacha_syscall(context: *anyopaque, saved: *const abi.struct_pacha_regs) i64 {
    const registers = saved.*;
    return sys_dispatch(context, &registers);
}
