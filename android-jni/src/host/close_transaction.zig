//! Order retirement and return the first phase that could not finish.
const Phase = enum(c_int) {
    complete,
    prepare,
    unbind,
    check,
    elf,
    release,
};

fn run(context: *anyopaque, step: *const fn (*anyopaque, c_int) callconv(.c) c_int) callconv(.c) c_int {
    const phases = [_]Phase{ .prepare, .unbind, .check, .elf, .release };
    for (phases) |phase| {
        if (step(context, @intFromEnum(phase)) == 0) return @intFromEnum(phase);
    }
    return @intFromEnum(Phase.complete);
}

comptime {
    @export(&run, .{ .name = "gw_host_close_transaction", .visibility = .hidden });
}
