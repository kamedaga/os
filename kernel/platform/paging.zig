const builtin = @import("builtin");
const native = builtin.os.tag == .freestanding;

const present = 1;
const writable = 2;
const user = 4;
const nx = @as(u64, 1) << 63;
const address_mask = 0x000f_ffff_ffff_f000;
const invalid = -1;
const denied = -3;
const cancelled = -8;
const busy = -10;
const fault = -11;

const Cpu = extern struct {
    acknowledged: u64,
    active: bool,
};

fn aligned(pa: u64) bool {
    return pa & ~@as(u64, address_mask) == 0;
}

// x86の通常ページは読み出せる。読取りを許さない要求を暗黙に拡大しない。
export fn x86_pte(pa: u64, prot: c_uint, branch: bool) u64 {
    if (!aligned(pa)) return 0;
    if (branch) return pa | present | writable | user;
    if (prot & 1 == 0 or prot > 7) return 0;
    var value = pa | present | user;
    if (prot & 2 != 0) value |= writable;
    if (prot & 4 == 0) value |= nx;
    return value;
}

// PAT[3]がUCであることは各CPUのAPIC初期化時に確認する。装置からの命令実行は禁止。
export fn x86_mmio_pte(pa: u64, prot: c_uint) u64 {
    if (prot & 4 != 0) return 0;
    const leaf = x86_pte(pa, prot, false);
    return if (leaf == 0) 0 else leaf | 0x18;
}

export fn x86_store(entry: *u64, value: u64) void {
    // 初期化済みの子を公開する。無効化要求はこの書込みより後に送る。
    @atomicStore(u64, entry, value, .seq_cst);
}

// 直結写像の外にある物理番地をポインタに変換しない。診断も実行時と同じ表を辿る。
extern fn buddy_direct(pool: *const anyopaque, pa: u64) ?[*]align(4096) const u8;
export fn x86_translate(root: [*]const u64, pool: *const anyopaque, va: u64, access: c_uint, out: *u64) c_int {
    if (va >= 1 << 47 or access == 0 or access > 7) return invalid;
    var table = root;
    for ([_]u6{ 39, 30, 21, 12 }) |shift| {
        const entry = @atomicLoad(u64, &table[(va >> shift) & 511], .acquire);
        if (entry & present == 0) return fault;
        if (entry & user == 0 or (access & 2 != 0 and entry & writable == 0) or
            (access & 4 != 0 and entry & nx != 0)) return denied;
        const pa = entry & address_mask;
        if (shift == 12) {
            if (entry & 0x18 != 0x18 and (buddy_direct(pool, pa) == null)) return fault;
            out.* = pa | (va & 4095);
            return 0;
        }
        const child = buddy_direct(pool, pa) orelse return fault;
        if (entry & 128 != 0) return invalid;
        table = @ptrCast(child);
    }
    unreachable;
}

// CR3の再設定でこのCPUの非グローバル変換をまとめて捨てる。
// 利用者PTEにはGlobalを付けず、PCIDは0、上位半分のカーネル写像は共通とする。
fn reload(root: u64) void {
    if (native) {
        asm volatile ("mov %[root], %%cr3"
            :
            : [root] "r" (root),
            : .{ .memory = true });
    }
}

export fn x86_invalidate(va: u64) void {
    if (native) {
        asm volatile ("invlpg (%[address])"
            :
            : [address] "r" (va),
            : .{ .memory = true });
    }
}

// 参加は空間変更と排他する。離脱は通知を待つ側のロックに依存せず、
// CR3の切替後にだけ非参加を公開する。
export fn x86_activate(cpu: *Cpu, root: u64, epoch: u64) c_int {
    if (!aligned(root)) return invalid;
    if (@atomicLoad(bool, &cpu.active, .acquire)) return busy;
    reload(root);
    @atomicStore(u64, &cpu.acknowledged, epoch, .release);
    @atomicStore(bool, &cpu.active, true, .release);
    return 0;
}

export fn x86_deactivate(cpu: *Cpu, replacement: u64) c_int {
    if (!aligned(replacement) or !@atomicLoad(bool, &cpu.active, .acquire)) return invalid;
    reload(replacement);
    @atomicStore(bool, &cpu.active, false, .release);
    return 0;
}

export fn x86_ack(cpu: *Cpu, root: u64, current: u64, received: u64) c_int {
    // 遅延したIPIで以前の空間を再び有効にしない。送信側が保持した空間と世代を照合する。
    if (!@atomicLoad(bool, &cpu.active, .acquire) or received != current or !aligned(root)) return cancelled;
    if (native) {
        const cr3 = asm volatile ("mov %%cr3, %[value]"
            : [value] "=r" (-> u64),
        );
        if (cr3 & address_mask != root) return cancelled;
    }
    reload(root);
    @atomicStore(u64, &cpu.acknowledged, current, .release);
    return 0;
}

export fn x86_synced(cpus: [*c]const Cpu, count: u32, epoch: u64) bool {
    for (0..count) |i| {
        if (@atomicLoad(bool, &cpus[i].active, .acquire) and @atomicLoad(u64, &cpus[i].acknowledged, .acquire) != epoch)
            return false;
    }
    return true;
}
