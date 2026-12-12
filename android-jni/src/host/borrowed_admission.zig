//! Host-side admission for borrowed carriers. A reader belongs to one carrier
//! until its outermost native call leaves. C owns pthread waits and TLS.
const std = @import("std");
const linux = std.os.linux;
const busy = @intFromEnum(linux.E.BUSY);

const membarrier_cmd_query: usize = 0;
const membarrier_cmd_private_expedited: usize = 1 << 3;
const membarrier_cmd_register_private_expedited: usize = 1 << 4;

const MembarrierState = enum(u8) { unknown = 0, unsupported = 1, ready = 2 };
var membarrier_state: std.atomic.Value(u8) = .init(@intFromEnum(MembarrierState.unknown));

inline fn compilerBarrier() void {
    asm volatile ("" ::: .{ .memory = true });
}

fn initMembarrier() bool {
    const query = linux.syscall2(.membarrier, membarrier_cmd_query, 0);
    if (@as(isize, @bitCast(query)) >= 0 and (query & membarrier_cmd_private_expedited) != 0) {
        const reg = linux.syscall2(.membarrier, membarrier_cmd_register_private_expedited, 0);
        if (@as(isize, @bitCast(reg)) == 0) {
            membarrier_state.store(@intFromEnum(MembarrierState.ready), .release);
            return true;
        }
    }
    membarrier_state.store(@intFromEnum(MembarrierState.unsupported), .release);
    return false;
}

pub inline fn membarrierReady() bool {
    const state: MembarrierState = @enumFromInt(membarrier_state.load(.monotonic));
    if (state == .ready) return true;
    if (state == .unsupported) return false;
    return initMembarrier();
}

pub fn expeditedBarrier() void {
    if (membarrierReady()) {
        _ = linux.syscall2(.membarrier, membarrier_cmd_private_expedited, 0);
    } else {
        _ = membarrier_state.fetchOr(0, .seq_cst);
    }
}

const Context = opaque {};

const Reader = extern struct {
    active: c_int,
    registered: c_int,
    next: ?*Context,
};

const Mode = enum(c_int) { read, write };
const Plan = enum(c_int) { entered, try_locked, wait_locked };
const Attempt = enum(c_int) { no_wait, begin_wait, resume_wait };
const retry = 1;

const Carrier = extern struct {
    calls: c_uint,
    loads: c_uint,
    reader: ?*Context,

    fn depth(self: *Carrier, mode: Mode) *c_uint {
        return switch (mode) {
            .read => &self.calls,
            .write => &self.loads,
        };
    }
};

const LockOps = extern struct {
    lock: *const fn () callconv(.c) void,
    broadcast: *const fn () callconv(.c) void,
    unlock: *const fn () callconv(.c) void,
    bad_leave: *const fn () callconv(.c) noreturn,
};

const Admission = extern struct {
    epoch: u64,
    waiters: c_uint,
    writer: c_int,
    carriers: ?*Context,
    transport_epoch: *u64,
    reader_offset: usize,
    locks: *const LockOps,

    fn reader(self: *const Admission, context: *Context) *Reader {
        const bytes: [*]u8 = @ptrCast(context);
        return @ptrCast(@alignCast(bytes + self.reader_offset));
    }

    fn register(self: *Admission, context: *Context) void {
        const node = self.reader(context);
        if (@atomicLoad(c_int, &node.registered, .monotonic) != 0) return;

        _ = membarrierReady();
        node.next = self.carriers;
        self.carriers = context;
        @atomicStore(c_int, &node.registered, 1, .release);
    }

    fn otherReaders(self: *const Admission, owner: ?*Context) bool {
        var next = self.carriers;
        while (next) |context| {
            const node = self.reader(context);
            if (context != owner and @atomicLoad(c_int, &node.active, .acquire) != 0)
                return true;
            next = node.next;
        }
        return false;
    }

    fn unpublish(self: *Admission, node: *Reader) void {
        if (membarrierReady()) {
            compilerBarrier();
            @atomicStore(c_int, &node.active, 0, .monotonic);
            compilerBarrier();
            if (@atomicLoad(c_uint, &self.waiters, .monotonic) != 0) {
                @atomicStore(c_int, &node.active, 0, .seq_cst);
                self.locks.lock();
                self.locks.broadcast();
                self.locks.unlock();
            }
            return;
        }
        @atomicStore(c_int, &node.active, 0, .seq_cst);
        if (@atomicLoad(c_uint, &self.waiters, .seq_cst) != 0) {
            self.locks.lock();
            self.locks.broadcast();
            self.locks.unlock();
        }
    }

    fn publish(self: *Admission, node: *Reader) bool {
        if (@atomicLoad(c_int, &node.registered, .monotonic) == 0) return false;
        if (membarrierReady()) {
            const epoch = @atomicLoad(u64, &self.epoch, .monotonic);
            if (epoch & 1 != 0) return false;

            @atomicStore(c_int, &node.active, 1, .monotonic);
            compilerBarrier();
            if (@atomicLoad(u64, &self.epoch, .monotonic) == epoch) return true;
            self.unpublish(node);
            return false;
        }

        const epoch = @atomicLoad(u64, &self.epoch, .seq_cst);
        if (epoch & 1 != 0) return false;

        // Either the writer observes this publication or the reader sees an
        // epoch change. Registering a new reader still needs the writer lock.
        @atomicStore(c_int, &node.active, 1, .seq_cst);
        if (@atomicLoad(u64, &self.epoch, .seq_cst) == epoch) return true;
        self.unpublish(node);
        return false;
    }

    fn changeEpoch(self: *Admission) void {
        _ = @atomicRmw(u64, &self.epoch, .Add, 1, .seq_cst);
    }

    fn beginWrite(self: *Admission, owner: ?*Context) bool {
        if (self.writer != 0) return false;
        self.changeEpoch();
        expeditedBarrier();
        if (self.otherReaders(owner)) {
            // A refused or queued writer must reopen reader admission
            // before sleeping or returning to its caller.
            self.changeEpoch();
            return false;
        }

        self.writer = 1;
        @atomicStore(u64, self.transport_epoch, @atomicLoad(u64, &self.epoch, .seq_cst), .release);
        return true;
    }

    fn beginRead(self: *Admission, carrier: *Carrier, context: *Context) bool {
        if (self.writer != 0 and carrier.loads == 0) return false;
        self.register(context);
        @atomicStore(c_int, &self.reader(context).active, 1, .seq_cst);
        carrier.reader = context;
        return true;
    }

    fn endWrite(self: *Admission) void {
        self.locks.lock();
        defer self.locks.unlock();

        @atomicStore(u64, self.transport_epoch, 0, .release);
        self.writer = 0;
        self.changeEpoch();
        if (@atomicLoad(c_uint, &self.waiters, .monotonic) != 0) self.locks.broadcast();
    }
};

fn fastEnter(admission: *Admission, carrier: *Carrier, mode: Mode, wait: c_int, context: ?*Context) callconv(.c) Plan {
    const depth = carrier.depth(mode);
    if (depth.* != 0) {
        depth.* +%= 1;
        return .entered;
    }

    if (mode == .read and admission.publish(admission.reader(context.?))) {
        carrier.reader = context;
        depth.* = 1;
        return .entered;
    }
    return if (wait != 0 and carrier.calls == 0) .wait_locked else .try_locked;
}

fn enterLocked(admission: *Admission, carrier: *Carrier, mode: Mode, attempt: Attempt, context: ?*Context) callconv(.c) c_int {
    if (attempt == .begin_wait) {
        // Register before probing so a final reader sees the waiter or its
        // departure is visible to the probe.
        _ = @atomicRmw(c_uint, &admission.waiters, .Add, 1, .seq_cst);
        expeditedBarrier();
    }
    const entered = switch (mode) {
        .write => admission.beginWrite(carrier.reader),
        .read => admission.beginRead(carrier, context.?),
    };
    if (!entered) return if (attempt == .no_wait) busy else retry;

    if (attempt != .no_wait) {
        _ = @atomicRmw(c_uint, &admission.waiters, .Sub, 1, .seq_cst);
    }
    carrier.depth(mode).* = 1;
    return 0;
}

fn leave(admission: *Admission, carrier: *Carrier, mode: Mode) callconv(.c) void {
    const depth = carrier.depth(mode);
    if (depth.* == 0) admission.locks.bad_leave();
    depth.* -= 1;
    if (depth.* != 0) return;

    switch (mode) {
        .read => {
            const context = carrier.reader.?;
            carrier.reader = null;
            admission.unpublish(admission.reader(context));
        },
        .write => admission.endWrite(),
    }
}

fn currentEpoch(admission: *const Admission, carrier: *const Carrier) callconv(.c) u64 {
    return if (carrier.loads != 0) @atomicLoad(u64, admission.transport_epoch, .acquire) else 0;
}

comptime {
    if (@sizeOf(Carrier) != 16 or @offsetOf(Carrier, "reader") != 8 or
        @sizeOf(Reader) != 16 or @offsetOf(Reader, "next") != 8 or
        @sizeOf(Admission) != 48 or @offsetOf(Admission, "carriers") != 16)
        @compileError("borrowed carrier admission C ABI");
    // Fast binding publication uses the same dynamic readiness test.
    if (@intFromEnum(MembarrierState.ready) != 2 or @sizeOf(@TypeOf(membarrier_state)) != 1)
        @compileError("binding membarrier state C ABI");
    @export(&membarrier_state, .{ .name = "gw_binding_membarrier_state", .visibility = .hidden });
    @export(&fastEnter, .{ .name = "gw_borrowed_fast_enter", .visibility = .hidden });
    @export(&enterLocked, .{ .name = "gw_borrowed_enter_locked", .visibility = .hidden });
    @export(&leave, .{ .name = "gw_borrowed_leave", .visibility = .hidden });
    @export(&currentEpoch, .{ .name = "gw_borrowed_current_epoch", .visibility = .hidden });
}
