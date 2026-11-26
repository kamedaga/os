//! Generation-destroying operations are coordinator-only. Admission and all
//! scheduler/AS borrowers must already be stopped: these callbacks observe
//! quiescent F/PI state and must not acquire F from a state/inner lock.
var normal_probe: usize = 0;
var pi_probe: usize = 0;
pub fn registerNormal(probe: *const fn () bool) void {
    @atomicStore(usize, &normal_probe, @intFromPtr(probe), .release);
}
pub fn registerPi(probe: *const fn () bool) void {
    @atomicStore(usize, &pi_probe, @intFromPtr(probe), .release);
}
pub fn queuesEmpty() bool {
    for ([_]usize{ @atomicLoad(usize, &normal_probe, .acquire), @atomicLoad(usize, &pi_probe, .acquire) }) |address| {
        if (address != 0) {
            const probe: *const fn () bool = @ptrFromInt(address);
            if (!probe()) return false;
        }
    }
    return true;
}
pub fn assertQueuesEmpty() void {
    // Always on: ReleaseFast must not erase the scalar ABA boundary.
    if (!queuesEmpty()) @panic("VMO reset requires quiescent empty F/PI");
}

pub fn staticEnd() usize {
    return @max(@intFromPtr(&normal_probe) + @sizeOf(usize), @intFromPtr(&pi_probe) + @sizeOf(usize));
}
