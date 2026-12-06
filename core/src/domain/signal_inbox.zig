//! Linearize delivery and wait selection across directed and shared queues.
const std = @import("std");
const LinuxError = std.os.linux.E;
const queue = @import("signal_pending.zig");
const Number = queue.Number;
const Info = queue.Info;
const Pending = queue.Pending;

const Receiver = extern struct {
    owner: ?*Inbox,
    directed: Pending,
    blocked: u64,
    closed: c_int,

    fn available(self: *const Receiver, inbox: *const Inbox) u64 {
        return self.directed.bits() | inbox.shared.bits();
    }
};

const Notify = ?*const fn (?*anyopaque, ?*Receiver) callconv(.c) c_int;
const Publication = extern struct { status: c_int = 0, wake_error: c_int = 0 };
const Source = enum(c_int) { none, thread, process };

const Inbox = extern struct {
    writer: queue.Writer,
    shared: Pending,
    reserved: u64,
    limit: u64,
    queued: u64,
    receivers: c_uint,
    closed: c_int,

    fn isClosed(self: *const Inbox, recipient: ?*const Receiver) bool {
        return self.closed != 0 or if (recipient) |receiver| receiver.closed != 0 else false;
    }

    fn admissible(self: *const Inbox, recipient: ?*const Receiver, number: Number) LinuxError {
        if (recipient) |receiver| {
            if (receiver.owner != self) return .INVAL;
        }
        if (self.reserved & number.bit() != 0) return .BUSY;
        return .SUCCESS;
    }

    fn pending(self: *Inbox, recipient: ?*Receiver) *Pending {
        return if (recipient) |receiver| &receiver.directed else &self.shared;
    }

    fn selectUnderWriter(self: *Inbox, receiver: *Receiver, eligible: u64, info: *Info, source: *Source) c_int {
        source.* = .none;
        if (self.isClosed(receiver)) return 0;

        // Linux selects thread pending before process pending, even when a
        // shared fault number would outrank every eligible directed number.
        // https://github.com/torvalds/linux/blob/v6.12/kernel/signal.c
        const number = if (receiver.directed.take(eligible, info)) |directed| directed: {
            source.* = .thread;
            break :directed directed;
        } else shared: {
            const common = self.shared.take(eligible, info) orelse return 0;
            source.* = .process;
            break :shared common;
        };
        if (number.realtime()) self.queued -= 1;
        return @intFromEnum(number);
    }
};

fn init(inbox: *Inbox, reserved: u64, limit: u64) callconv(.c) void {
    queue.clearStorage(Inbox, inbox);
    inbox.reserved = reserved;
    inbox.limit = limit;
}

fn open(inbox: *Inbox, receiver: *Receiver, blocked: u64) callconv(.c) c_int {
    inbox.writer.acquire();
    defer inbox.writer.release();
    if (receiver.owner != null) return errorNumber(.ALREADY);
    if (inbox.closed != 0) return errorNumber(.SRCH);
    if (inbox.receivers == std.math.maxInt(c_uint)) return errorNumber(.OVERFLOW);

    queue.clearStorage(Receiver, receiver);
    receiver.owner = inbox;
    receiver.blocked = blocked;
    inbox.receivers += 1;
    return 0;
}

fn errorNumber(status: LinuxError) c_int {
    return @intFromEnum(status);
}

fn put(inbox: *Inbox, receiver: ?*Receiver, info: *const Info, notify: Notify, argument: ?*anyopaque) callconv(.c) Publication {
    const number = Number.parse(@bitCast(@intFromEnum(info.signo))) orelse return .{ .status = errorNumber(.INVAL) };
    if (info.code > 0) return .{ .status = errorNumber(.INVAL) };
    const admission = inbox.admissible(receiver, number);
    if (admission != .SUCCESS) return .{ .status = errorNumber(admission) };

    inbox.writer.acquire();
    defer inbox.writer.release();
    if (inbox.isClosed(receiver)) return .{ .status = errorNumber(.SRCH) };
    if (number.realtime() and inbox.queued >= inbox.limit) return .{ .status = errorNumber(.AGAIN) };
    const result = inbox.pending(receiver).put(number, info, inbox.limit);
    if (result != .accepted) return .{ .status = @intFromEnum(result) };

    if (number.realtime()) inbox.queued += 1;
    // Publish before issuing the nonblocking wake and before release can
    // close the recipient. An unsuccessful wake never retracts a packet.
    if (notify) |wake| {
        if (receiver == null or receiver.?.blocked & number.bit() == 0) {
            return .{ .wake_error = wake(argument, receiver) };
        }
    }
    return .{};
}

fn mask(receiver: *Receiver, blocked: u64, notify: Notify, argument: ?*anyopaque) callconv(.c) c_int {
    const inbox = receiver.owner.?;
    inbox.writer.acquire();
    defer inbox.writer.release();
    if (inbox.isClosed(receiver)) return errorNumber(.SRCH);

    receiver.blocked = blocked;
    if (notify) |wake| {
        if (receiver.available(inbox) & ~blocked != 0) return wake(argument, receiver);
    }
    return 0;
}

fn take(receiver: *Receiver, eligible: u64, info: *Info, source: *Source) callconv(.c) c_int {
    const inbox = receiver.owner.?;
    inbox.writer.acquire();
    defer inbox.writer.release();
    return inbox.selectUnderWriter(receiver, eligible, info, source);
}

fn deliver(receiver: *Receiver, info: *Info, source: *Source) callconv(.c) c_int {
    const inbox = receiver.owner.?;
    inbox.writer.acquire();
    defer inbox.writer.release();
    return inbox.selectUnderWriter(receiver, ~receiver.blocked, info, source);
}

fn pending(receiver: *Receiver) callconv(.c) u64 {
    const inbox = receiver.owner.?;
    inbox.writer.acquire();
    defer inbox.writer.release();
    return if (inbox.isClosed(receiver)) 0 else receiver.available(inbox);
}

fn discard(inbox: *Inbox, receiver: ?*Receiver, value: c_int) callconv(.c) c_int {
    const number = Number.parse(value) orelse return errorNumber(.INVAL);
    const admission = inbox.admissible(receiver, number);
    if (admission != .SUCCESS) return errorNumber(admission);

    inbox.writer.acquire();
    defer inbox.writer.release();
    if (inbox.isClosed(receiver)) return errorNumber(.SRCH);
    const selected = inbox.pending(receiver);
    const before = selected.queued;
    selected.discard(number);
    inbox.queued -= before - selected.queued;
    return 0;
}

fn closeReceiver(receiver: *Receiver) callconv(.c) void {
    const inbox = receiver.owner.?;
    inbox.writer.acquire();
    defer inbox.writer.release();
    if (receiver.closed != 0) return;

    inbox.queued -= receiver.directed.queued;
    receiver.directed.close();
    receiver.closed = 1;
    inbox.receivers -= 1;
}

fn closeInbox(inbox: *Inbox) callconv(.c) void {
    inbox.writer.acquire();
    defer inbox.writer.release();
    inbox.queued -= inbox.shared.queued;
    inbox.shared.close();
    inbox.closed = 1;
}

fn destroyReceiver(receiver: *Receiver) callconv(.c) c_int {
    if (receiver.closed == 0) return errorNumber(.BUSY);
    receiver.directed.destroy();
    queue.clearStorage(Receiver, receiver);
    return 0;
}

fn destroyInbox(inbox: *Inbox) callconv(.c) c_int {
    if (inbox.closed == 0 or inbox.receivers != 0) return errorNumber(.BUSY);
    inbox.shared.destroy();
    return 0;
}

comptime {
    _ = @import("signal_target_index.zig");
    _ = @import("signal_registry.zig");
    _ = @import("guest_fd_lease.zig");
    _ = @import("guest_epoll_registry.zig");
    _ = @import("guest_ready_plan.zig");
    _ = @import("signal_quiescence_state.zig");
    _ = @import("signal_dispositions.zig");
    _ = @import("signal_deferred.zig");
    _ = @import("signal_actions.zig");
    if (@sizeOf(Inbox) != 5224 or @offsetOf(Inbox, "reserved") != 5192 or
        @sizeOf(Receiver) != 5208 or @offsetOf(Receiver, "blocked") != 5192) @compileError("C signal inbox layout mismatch");

    @export(&init, .{ .name = "gw_signal_inbox_init" });
    @export(&open, .{ .name = "gw_signal_receiver_open" });
    @export(&put, .{ .name = "gw_signal_inbox_put" });
    @export(&mask, .{ .name = "gw_signal_receiver_mask" });
    @export(&take, .{ .name = "gw_signal_inbox_take" });
    @export(&deliver, .{ .name = "gw_signal_inbox_deliver" });
    @export(&pending, .{ .name = "gw_signal_inbox_pending" });
    @export(&discard, .{ .name = "gw_signal_inbox_discard" });
    @export(&closeReceiver, .{ .name = "gw_signal_receiver_close" });
    @export(&closeInbox, .{ .name = "gw_signal_inbox_close" });
    @export(&destroyReceiver, .{ .name = "gw_signal_receiver_destroy" });
    @export(&destroyInbox, .{ .name = "gw_signal_inbox_destroy" });
}
