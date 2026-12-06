//! Route ELF operations to the GNU owner, including calls from a Guest pthread.
const Frame = opaque {};
const Origin = enum(c_int) { guest_pthread, owner, carrier };
const Mailbox = extern struct { request: usize, done: c_int };
const Operations = extern struct {
    lock: *const fn () callconv(.c) void,
    unlock: *const fn () callconv(.c) void,
    notify_owner: *const fn () callconv(.c) void,
    park: *const fn (*c_int, c_int) callconv(.c) void,
    wake: *const fn (*c_int) callconv(.c) void,
    execute: *const fn (*Frame) callconv(.c) void,
};

fn submit(box: *Mailbox, source: Origin, frame: *Frame, ops: *const Operations) callconv(.c) void {
    if (source == .owner) {
        ops.execute(frame);
        return;
    }

    ops.lock();
    defer ops.unlock();
    @atomicStore(c_int, &box.done, 0, .monotonic);
    @atomicStore(usize, &box.request, @intFromPtr(frame), .release);
    ops.notify_owner();
    while (@atomicLoad(c_int, &box.done, .acquire) == 0) ops.park(&box.done, 0);
}

fn poll(box: *Mailbox, ops: *const Operations) callconv(.c) void {
    const address = @atomicRmw(usize, &box.request, .Xchg, 0, .acquire);
    if (address == 0) return;
    ops.execute(@ptrFromInt(address));
    @atomicStore(c_int, &box.done, 1, .release);
    ops.wake(&box.done);
}

comptime {
    @export(&submit, .{ .name = "gw_elf_submit", .visibility = .hidden });
    @export(&poll, .{ .name = "gw_elf_poll", .visibility = .hidden });
}
