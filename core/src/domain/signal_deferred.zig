//! Shadow fault packets and the recipient-owned Linux notification lanes.
const linux = @import("std").os.linux;
const queue = @import("signal_pending.zig");
const Info = queue.Info;
const Number = queue.Number;
const Pending = queue.Pending;

const fault_lanes = [_]Number{
    @enumFromInt(@intFromEnum(linux.SIG.SEGV)),
    @enumFromInt(@intFromEnum(linux.SIG.BUS)),
    @enumFromInt(@intFromEnum(linux.SIG.ILL)),
    @enumFromInt(@intFromEnum(linux.SIG.FPE)),
    @enumFromInt(@intFromEnum(linux.SIG.TRAP)),
    @enumFromInt(@intFromEnum(linux.SIG.SYS)),
};

fn bit(value: c_int) u64 {
    const number: Number = @enumFromInt(value);
    return number.bit();
}

fn faultLane(number: c_int) ?Number {
    for (fault_lanes) |fault| {
        if (fault.index() == number) return fault;
    }
    return null;
}

fn mask(numbers: *const [fault_lanes.len]c_int) u64 {
    var result: u64 = 0;
    for (numbers) |number| result |= bit(number);
    return result;
}

fn drain(eligible: u64, info: *Info) usize {
    const zero: linux.timespec = .{ .sec = 0, .nsec = 0 };
    return linux.syscall4(.rt_sigtimedwait, @intFromPtr(&eligible), @intFromPtr(info), @intFromPtr(&zero), @sizeOf(u64));
}

fn status(code: linux.E) c_int {
    return @intFromEnum(code);
}

fn numberOrZero(value: ?Number) c_int {
    return if (value) |number| @intFromEnum(number) else 0;
}

const Deferred = extern struct {
    pending: Pending,
    process: c_int,
    recipient: c_int,
    notification: [fault_lanes.len]c_int,
    armed: u64,
    promoted: u64,
    closed: c_int,

    fn level(self: *const Deferred, lane: usize) c_int {
        const original = fault_lanes[lane];
        return if (self.promoted & original.bit() != 0) @intFromEnum(original) else self.notification[lane];
    }

    fn arm(self: *Deferred) linux.E {
        if (self.closed != 0) return .SRCH;
        const unarmed = self.pending.bits() & ~(self.armed | self.promoted);
        for (fault_lanes, self.notification) |fault, notification| {
            if (unarmed & fault.bit() == 0) continue;

            // A level notification carries no pointer or payload. The
            // original packet stays in the logical pending queue.
            const result = linux.errno(linux.syscall3(.tgkill, @intCast(self.process), @intCast(self.recipient), @intCast(notification)));
            if (result != .SUCCESS) return result;
            self.armed |= fault.bit();
        }
        return .SUCCESS;
    }

    fn consumeOriginal(self: *Deferred, value: c_int, info: *Info) ?c_int {
        if (value < 1 or value > 64) return null;
        const original = bit(value);
        if (self.promoted & original == 0) return null;

        self.promoted &= ~original;
        self.armed &= ~original;
        return numberOrZero(self.pending.take(original, info));
    }

    fn consumeLane(self: *Deferred, lane: usize, info: *Info) c_int {
        const original = fault_lanes[lane].bit();
        self.armed &= ~original;
        return numberOrZero(self.pending.take(original, info));
    }

    fn notificationLane(self: *const Deferred, notification: c_int) ?usize {
        for (self.notification, 0..) |number, lane| {
            if (number == notification) return lane;
        }
        return null;
    }

    fn promote(self: *Deferred, eligible: u64, kernel_error: *c_int) linux.E {
        kernel_error.* = 0;
        for (fault_lanes, self.notification) |fault, notification| {
            const original = fault.bit();
            if (eligible & original == 0 or self.promoted & original != 0) continue;

            var packet: Info = undefined;
            _ = self.pending.peek(original, &packet) orelse continue;
            if (self.armed & original != 0) {
                var ignored: Info = undefined;
                const error_code = linux.errno(drain(bit(notification), &ignored));
                if (error_code != .SUCCESS) {
                    kernel_error.* = status(error_code);
                    return if (error_code == .AGAIN) .BUSY else error_code;
                }
                self.armed &= ~original;
            }

            // Materialize the original number for kernel ordering/restart.
            // Retain our earlier metadata across coalescence until selection.
            // https://github.com/torvalds/linux/blob/v6.12/kernel/signal.c
            const sent = linux.syscall4(.rt_tgsigqueueinfo, @intCast(self.process), @intCast(self.recipient), fault.index(), @intFromPtr(&packet));
            const error_code = linux.errno(sent);
            if (error_code != .SUCCESS) {
                kernel_error.* = status(error_code);
                return if (self.arm() != .SUCCESS) .IO else error_code;
            }
            self.armed |= original;
            self.promoted |= original;
        }
        return .SUCCESS;
    }
};

fn setup(self: *Deferred, numbers: *const [fault_lanes.len]c_int, process: c_int, recipient: c_int) callconv(.c) void {
    queue.clearStorage(Deferred, self);
    self.notification = numbers.*;
    self.process = process;
    self.recipient = recipient;
}

fn faultBits() callconv(.c) u64 {
    var bits: u64 = 0;
    for (fault_lanes) |fault| bits |= fault.bit();
    return bits;
}

fn notificationMask(numbers: *const [fault_lanes.len]c_int, logical: u64) callconv(.c) u64 {
    var physical = logical & ~mask(numbers);
    for (numbers, fault_lanes) |number, fault| {
        if (physical & fault.bit() != 0) physical |= bit(number);
    }
    return physical;
}

fn level(self: *const Deferred, lane: c_int) callconv(.c) c_int {
    return self.level(@intCast(lane));
}

fn levels(self: *const Deferred) callconv(.c) u64 {
    var result: u64 = 0;
    for (fault_lanes, 0..) |fault, lane| {
        if (self.armed & fault.bit() != 0) result |= bit(self.level(lane));
    }
    return result;
}

fn takeOriginal(self: *Deferred, value: c_int, info: *Info) callconv(.c) c_int {
    return self.consumeOriginal(value, info) orelse -1;
}

fn promote(self: *Deferred, eligible: u64, kernel_error: *c_int) callconv(.c) c_int {
    return status(self.promote(eligible, kernel_error));
}

fn prune(self: *Deferred) callconv(.c) void {
    const stale = self.armed & ~self.pending.bits();
    var cancelled: u64 = 0;
    for (fault_lanes, 0..) |fault, lane| {
        if (stale & fault.bit() != 0) cancelled |= bit(self.level(lane));
    }
    if (cancelled == 0) return;

    var info: Info = undefined;
    while (true) {
        const result = drain(cancelled, &info);
        if (linux.errno(result) != .SUCCESS) return;
        const number: c_int = @intCast(result);
        if (self.consumeOriginal(number, &info) == null) _ = take(self, number, &info);
    }
}

fn arm(self: *Deferred) callconv(.c) c_int {
    return status(self.arm());
}

fn put(self: *Deferred, info: *const Info) callconv(.c) c_int {
    if (self.closed != 0) return status(.SRCH);
    if (info.code > 0) return status(.INVAL);
    const fault = faultLane(@bitCast(@intFromEnum(info.signo))) orelse return status(.INVAL);
    const result = self.pending.put(fault, info, 0);
    return if (result == .accepted) status(self.arm()) else @intFromEnum(result);
}

fn take(self: *Deferred, notification: c_int, info: *Info) callconv(.c) c_int {
    return self.consumeLane(self.notificationLane(notification) orelse return 0, info);
}

fn discard(self: *Deferred, number: c_int) callconv(.c) void {
    // The original metadata is gone. A kernel-pending notification can
    // still be reused by a later send of the same standard signal.
    self.pending.discard(faultLane(number) orelse return);
}

fn collect(self: *Deferred, notification: c_int, info: *Info) callconv(.c) c_int {
    const lane = self.notificationLane(notification) orelse return -1;
    if (self.armed & fault_lanes[lane].bit() == 0) return -1;
    return self.consumeLane(lane, info);
}

fn notifications(self: *const Deferred) callconv(.c) u64 {
    return mask(&self.notification);
}

fn physicalMask(self: *const Deferred, logical: u64, guest: c_int) callconv(.c) u64 {
    var physical = logical & ~mask(&self.notification);
    for (fault_lanes, self.notification) |fault, notification| {
        if (guest != 0 or (logical | self.promoted) & fault.bit() != 0) physical |= bit(notification);
    }
    return physical;
}

fn visible(self: *const Deferred, kernel_mask: u64) callconv(.c) u64 {
    return (kernel_mask & ~mask(&self.notification)) | self.pending.bits();
}

fn close(self: *Deferred) callconv(.c) c_int {
    if (self.armed != 0 or self.pending.bits() != 0) return status(.BUSY);
    self.closed = 1;
    self.pending.close();
    self.pending.destroy();
    return 0;
}

comptime {
    if (@sizeOf(Deferred) != 5240 or @offsetOf(Deferred, "armed") != 5216)
        @compileError("C deferred signal lane layout mismatch");
    @export(&setup, .{ .name = "gw_signal_deferred_setup", .visibility = .hidden });
    @export(&faultBits, .{ .name = "gw_signal_fault_bits" });
    @export(&notificationMask, .{ .name = "gw_signal_notification_mask" });
    @export(&level, .{ .name = "gw_signal_deferred_level" });
    @export(&levels, .{ .name = "gw_signal_deferred_levels" });
    @export(&takeOriginal, .{ .name = "gw_signal_deferred_take_original" });
    @export(&promote, .{ .name = "gw_signal_deferred_promote_raw", .visibility = .hidden });
    @export(&prune, .{ .name = "gw_signal_deferred_prune" });
    @export(&arm, .{ .name = "gw_signal_deferred_arm" });
    @export(&put, .{ .name = "gw_signal_deferred_put" });
    @export(&take, .{ .name = "gw_signal_deferred_take" });
    @export(&discard, .{ .name = "gw_signal_deferred_discard" });
    @export(&collect, .{ .name = "gw_signal_deferred_collect" });
    @export(&notifications, .{ .name = "gw_signal_deferred_notifications" });
    @export(&physicalMask, .{ .name = "gw_signal_deferred_mask" });
    @export(&visible, .{ .name = "gw_signal_deferred_visible" });
    @export(&close, .{ .name = "gw_signal_deferred_close" });
}
