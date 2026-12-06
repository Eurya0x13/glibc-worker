//! One receiver census probe, independent of the signal frame's current libc.
const linux = @import("std").os.linux;

const retry_cookie = 1 << 63;
const State = enum(c_int) { quiet, retry, wait };
const Sample = extern struct { progress: c_uint, state: State };
const Probe = extern struct {
    cursor: u64,
    pending: u64,
    recipient: c_int,
    progress: c_uint,
};

fn next(probe: *Probe) callconv(.c) u64 {
    // A late signal can arrive after the census stops waiting. Never reuse
    // its cookie even if the previous recipient has already exited.
    if (probe.cursor == retry_cookie - 1) return 0;
    probe.cursor += 1;
    return probe.cursor;
}

fn publish(probe: *Probe, cookie: u64, tid: c_int) callconv(.c) void {
    @atomicStore(c_int, &probe.recipient, tid, .monotonic);
    @atomicStore(u64, &probe.pending, cookie, .release);
}

fn matches(probe: *const Probe, cookie: u64) callconv(.c) c_int {
    if (cookie == 0 or @atomicLoad(u64, &probe.pending, .acquire) != cookie) return 0;
    const recipient = @atomicLoad(c_int, &probe.recipient, .monotonic);
    const running_tid: c_int = @bitCast(@as(c_uint, @truncate(linux.syscall0(.gettid))));
    return @intFromBool(recipient == running_tid);
}

fn acknowledge(probe: *Probe, cookie: u64, retry: c_int) callconv(.c) void {
    const reply: u64 = if (retry != 0) retry_cookie else 0;
    if (@cmpxchgStrong(u64, &probe.pending, cookie, reply, .release, .monotonic) != null) return;

    _ = @atomicRmw(c_uint, &probe.progress, .Add, 1, .release);
    const op: linux.FUTEX_OP = .{ .cmd = .WAKE, .private = true };
    _ = linux.syscall3(.futex, @intFromPtr(&probe.progress), @as(u32, @bitCast(op)), 1);
}

fn sample(probe: *const Probe, cookie: u64) callconv(.c) Sample {
    const progress = @atomicLoad(c_uint, &probe.progress, .acquire);
    const reply = @atomicLoad(u64, &probe.pending, .acquire);
    return .{
        .progress = progress,
        .state = if (reply == cookie) .wait else if (reply == retry_cookie) .retry else .quiet,
    };
}

fn clear(probe: *Probe) callconv(.c) void {
    @atomicStore(u64, &probe.pending, 0, .release);
}

comptime {
    if (@sizeOf(Probe) != 24 or @offsetOf(Probe, "progress") != 20 or @sizeOf(Sample) != 8)
        @compileError("C signal probe layout mismatch");
    @export(&next, .{ .name = "gw_signal_probe_next", .visibility = .hidden });
    @export(&publish, .{ .name = "gw_signal_probe_publish", .visibility = .hidden });
    @export(&matches, .{ .name = "gw_signal_probe_matches", .visibility = .hidden });
    @export(&acknowledge, .{ .name = "gw_signal_probe_ack", .visibility = .hidden });
    @export(&sample, .{ .name = "gw_signal_probe_sample", .visibility = .hidden });
    @export(&clear, .{ .name = "gw_signal_probe_clear", .visibility = .hidden });
}
