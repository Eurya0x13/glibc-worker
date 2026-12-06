//! Publish a diagnostic row once per shared context slot.
const linux = @import("std").os.linux;

extern fn calloc(usize, usize) ?*anyopaque;
extern fn free(*anyopaque) void;

fn prepare(slot: *usize, size: usize) callconv(.c) c_int {
    if (@atomicLoad(usize, slot, .acquire) != 0) return 0;

    const allocation = calloc(1, size) orelse return @intFromEnum(linux.E.NOMEM);
    if (@cmpxchgStrong(usize, slot, 0, @intFromPtr(allocation), .acq_rel, .acquire) != null)
        free(allocation);
    return 0;
}

fn row(slot: *const usize) callconv(.c) ?*anyopaque {
    return @ptrFromInt(@atomicLoad(usize, slot, .acquire));
}

comptime {
    @export(&prepare, .{ .name = "gw_guest_profile_prepare", .visibility = .hidden });
    @export(&row, .{ .name = "gw_guest_profile_row", .visibility = .hidden });
}
