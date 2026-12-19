const std = @import("std");
const c = @cImport({
    @cInclude("fd.h");
});
const expect = std.testing.expect;

test "replace never grants extra rights and never edits inputs" {
    const dst = c.struct_slot{ .object = 7, .generation = 8, .rights = c.FD_WRITE };
    for (0..8) |held| {
        const src = c.struct_slot{ .object = 7, .generation = 2, .rights = @intCast(held) };
        for (0..16) |requested| {
            var out = dst;
            const ok = c.plan_replace(&src, &dst, @intCast(requested), &out);
            const allowed = held & c.FD_DUP != 0 and held & requested == requested;
            try expect((ok == 1) == allowed);
            if (allowed) {
                try expect(out.rights == requested and out.object == src.object);
                try expect(c.wait_current(&out, dst.generation) == 0);
                try expect(c.wait_current(&out, dst.generation + 1) == 1);
            } else try std.testing.expectEqualDeep(dst, out);
        }
    }
}

test "closed source, self replacement and overflow leave the plan untouched" {
    const src = c.struct_slot{ .object = 4, .generation = 3, .rights = c.FD_DUP };
    const full = c.struct_slot{ .generation = std.math.maxInt(u64) };
    const empty = c.struct_slot{ .rights = c.FD_DUP };
    var out = src;
    try expect(c.wait_current(&empty, 0) == 0);
    try expect(c.plan_replace(&empty, &src, 0, &out) == 0);
    try expect(c.plan_replace(&src, &src, 0, &out) == 0);
    try expect(c.plan_replace(&src, &full, 0, &out) == 0);
    try std.testing.expectEqualDeep(src, out);
    try expect(c.plan_replace(&src, &empty, 0, &out) == 1);
    try expect(out.object == src.object and out.generation == 1);
}
