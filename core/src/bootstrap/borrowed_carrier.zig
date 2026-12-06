//! Retire the GNU TLS lease on the live carrier without dropping an
//! unverified provider's storage.
const linux = @import("std").os.linux;

pub const Operation = *const fn (*anyopaque, u64) callconv(.c) c_int;
pub const Carrier = extern struct {
    token: ?*anyopaque = null,
    storage: ?*anyopaque = null,
    size: usize = 0,
    tp: usize = 0,
    errno_offset: usize = 0,
    ticket: u64 = 0,
    enter: ?Operation = null,
    leave: ?Operation = null,
    finish: ?Operation = null,
    detach: ?Operation = null,
    reap: ?Operation = null,
    self: ?*const fn () callconv(.c) usize = null,
    errno_slot: ?*const fn () callconv(.c) ?*c_int = null,
};

fn retire(lease: ?*const Carrier) callconv(.c) c_int {
    const carrier = lease orelse return @intFromEnum(linux.E.INVAL);
    const token = carrier.token orelse return @intFromEnum(linux.E.INVAL);
    const ticket = carrier.ticket;
    if (ticket == 0) return @intFromEnum(linux.E.INVAL);
    const finish = carrier.finish orelse return @intFromEnum(linux.E.INVAL);
    const detach = carrier.detach orelse return @intFromEnum(linux.E.OPNOTSUPP);

    // Destructors may reenter the bridge. Keep the verified token and
    // provider entry across the finish callback.
    switch (finish(token, ticket)) {
        0 => {},
        @intFromEnum(linux.E.BUSY) => return @intFromEnum(linux.E.BUSY),
        @intFromEnum(linux.E.SRCH) => return @intFromEnum(linux.E.SRCH),
        else => return @intFromEnum(linux.E.OWNERDEAD),
    }
    return if (detach(token, ticket) == 0) 0 else @intFromEnum(linux.E.OWNERDEAD);
}

comptime {
    if (@sizeOf(Carrier) != 104 or @offsetOf(Carrier, "ticket") != 40 or
        @offsetOf(Carrier, "finish") != 64 or @offsetOf(Carrier, "detach") != 72)
        @compileError("GNU carrier lease C ABI");
}

pub fn exportRetirement() void {
    @export(&retire, .{ .name = "gw_borrowed_carrier_retire" });
}
