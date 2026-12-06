//! Retire the GNU TLS lease on the live carrier without dropping an
//! unverified provider's storage.
const linux = @import("std").os.linux;

const Operation = *const fn (*anyopaque, u64) callconv(.c) c_int;
const Carrier = extern struct {
    token: ?*anyopaque,
    storage: ?*anyopaque,
    size: usize,
    tp: usize,
    errno_offset: usize,
    ticket: u64,
    enter: ?Operation,
    leave: ?Operation,
    finish: ?Operation,
    detach: ?Operation,
    reap: ?Operation,
    self: ?*const fn () callconv(.c) usize,
    errno_slot: ?*const fn () callconv(.c) ?*c_int,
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
    @export(&retire, .{ .name = "gw_borrowed_carrier_retire" });
}
