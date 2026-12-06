//! Logical signal dispositions. C owns the libc-specific sigaction payload;
//! the writer here covers the disposition, target selection and queue changes.
const std = @import("std");
const linux = std.os.linux;
const queue = @import("signal_pending.zig");
const Number = queue.Number;
const Info = queue.Info;
const Target = opaque {};
const Targets = opaque {};

const Publication = extern struct { status: c_int = 0, wake_error: c_int = 0 };
const Source = enum(c_int) { none, thread, process };
const Kind = enum(c_int) { default, ignore, handler };
const Shape = extern struct {
    kind: Kind,
    one_shot: c_int,

    fn ignored(self: Shape, number: Number) bool {
        if (self.kind == .ignore) return true;
        if (self.kind == .handler) return false;
        return switch (@intFromEnum(number)) {
            @intFromEnum(linux.SIG.CHLD),
            @intFromEnum(linux.SIG.URG),
            @intFromEnum(linux.SIG.WINCH),
            @intFromEnum(linux.SIG.CONT),
            => true,
            else => false,
        };
    }
};

const Operations = extern struct {
    reserved: *const fn (*const Targets) callconv(.c) u64,
    pin: *const fn (*Target) callconv(.c) c_int,
    unpin: *const fn (*Target) callconv(.c) c_int,
    discard: *const fn (*Targets, c_int) callconv(.c) c_int,
    send: *const fn (*Targets, usize, c_int, *const Info, c_int, ?*Target) callconv(.c) Publication,
    deliver: *const fn (*Target, *Info, *Source) callconv(.c) c_int,
    shape: *const fn (*const State, c_int, ?*const anyopaque) callconv(.c) Shape,
    update: *const fn (*State, c_int, ?*const anyopaque, ?*anyopaque, u64) callconv(.c) void,
    snapshot: *const fn (*const State, c_int, *anyopaque) callconv(.c) Shape,
    reset: *const fn (*State, c_int) callconv(.c) void,
};

const State = extern struct {
    writer: queue.Writer = .{},
    targets: ?*Targets = null,
    representative: ?*Target = null,
    reserved: u64 = 0,
    revision: u64 = 0,
    closed: c_int = 0,

    fn validate(self: *const State, number: Number) linux.E {
        if (self.reserved & number.bit() != 0) return .BUSY;
        return if (self.closed != 0) .SRCH else .SUCCESS;
    }

    fn select(self: *State, number: c_int, selected: *anyopaque, ops: *const Operations) void {
        const shape = ops.snapshot(self, number, selected);
        if (shape.kind == .handler and shape.one_shot != 0) ops.reset(self, number);
    }
};

fn status(error_code: linux.E) c_int {
    return @intFromEnum(error_code);
}

fn init(self: *State, targets: ?*Targets, reserved: u64) callconv(.c) void {
    self.* = .{ .targets = targets, .reserved = reserved };
}

fn representative(self: *State, target: *Target, ops: *const Operations) callconv(.c) c_int {
    self.writer.acquire();
    defer self.writer.release();
    if (self.closed != 0) return status(.SRCH);
    if (self.representative != null) return status(.ALREADY);
    const pin_status = ops.pin(target);
    if (pin_status == 0) self.representative = target;
    return pin_status;
}

fn change(self: *State, raw: c_int, next: ?*const anyopaque, previous: ?*anyopaque, ops: *const Operations) callconv(.c) c_int {
    self.writer.acquire();
    defer self.writer.release();
    const number = Number.parse(raw) orelse return status(.INVAL);
    const validation = self.validate(number);
    if (validation != .SUCCESS) return status(validation);

    if (next) |input| {
        if (self.revision == std.math.maxInt(u64)) return status(.OVERFLOW);
        if (self.targets) |targets| {
            // Changing to an ignored disposition discards accepted packets
            // before another sender can observe the new action.
            if (ops.shape(self, raw, input).ignored(number) and ops.reserved(targets) & number.bit() == 0) {
                const discarded = ops.discard(targets, raw);
                if (discarded != 0) return discarded;
            }
        }
        self.revision += 1;
    }
    ops.update(self, raw, next, previous, self.revision);
    return 0;
}

fn select(self: *State, raw: c_int, selected: ?*anyopaque, ops: *const Operations) callconv(.c) c_int {
    const output = selected orelse return status(.INVAL);
    self.writer.acquire();
    defer self.writer.release();
    const number = Number.parse(raw) orelse return status(.INVAL);
    const validation = self.validate(number);
    if (validation != .SUCCESS) return status(validation);

    self.select(raw, output, ops);
    return 0;
}

fn send(self: *State, key: usize, tid: c_int, packet: ?*const Info, ops: *const Operations) callconv(.c) Publication {
    const info = packet orelse return .{ .status = status(.INVAL) };
    const targets = self.targets orelse return .{ .status = status(.INVAL) };
    const raw: c_int = @bitCast(@intFromEnum(info.signo));
    self.writer.acquire();
    defer self.writer.release();

    const number = if (raw == 0) null else Number.parse(raw) orelse return .{ .status = status(.INVAL) };
    if (number) |signal| {
        const validation = self.validate(signal);
        if (validation != .SUCCESS) return .{ .status = status(validation) };
        if (info.code > 0) return .{ .status = status(.INVAL) };
        if (ops.reserved(targets) & signal.bit() != 0) return .{ .status = status(.BUSY) };
    } else if (self.closed != 0) return .{ .status = status(.SRCH) };
    if (key == 0 and self.representative == null) return .{ .status = status(.OPNOTSUPP) };

    // The target registry samples the explicit representative's real and
    // logical masks when deciding whether an ignored process signal queues.
    const ignored = if (number) |signal| ops.shape(self, raw, null).ignored(signal) else false;
    return ops.send(targets, key, tid, info, @intFromBool(ignored), self.representative);
}

fn deliver(self: *State, target: *Target, info: *Info, source: *Source, selected: *anyopaque, ops: *const Operations) callconv(.c) c_int {
    self.writer.acquire();
    defer self.writer.release();
    if (self.closed != 0) return -status(.SRCH);

    const result = ops.deliver(target, info, source);
    if (result > 0) self.select(result, selected, ops);
    return result;
}

fn close(self: *State, ops: *const Operations) callconv(.c) void {
    self.writer.acquire();
    defer self.writer.release();
    self.closed = 1;
    if (self.representative) |target| {
        _ = ops.unpin(target);
        self.representative = null;
    }
}

comptime {
    if (@sizeOf(State) != 48 or @offsetOf(State, "revision") != 32 or @sizeOf(Shape) != 8)
        @compileError("C signal action state layout mismatch");
    @export(&init, .{ .name = "gw_signal_action_state_init", .visibility = .hidden });
    @export(&representative, .{ .name = "gw_signal_action_representative", .visibility = .hidden });
    @export(&change, .{ .name = "gw_signal_action_change", .visibility = .hidden });
    @export(&select, .{ .name = "gw_signal_action_select", .visibility = .hidden });
    @export(&send, .{ .name = "gw_signal_action_send", .visibility = .hidden });
    @export(&deliver, .{ .name = "gw_signal_action_deliver", .visibility = .hidden });
    @export(&close, .{ .name = "gw_signal_action_close", .visibility = .hidden });
}
