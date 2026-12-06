const std = @import("std");
const Frame = @import("handoff_frame").Frame;
const guest = @import("guest_handoff");
const host = @import("host_handoff");

const State = struct {
    module: u64 = 91,
    failure: c_int = 8,
    emergency: c_int = 1,
    host_errno: c_int = 32,
    reports: usize = 0,
};

var resumed: usize = 0;

fn dispatch(opaque_state: *anyopaque, frame: *Frame) callconv(.c) void {
    const state: *State = @ptrCast(@alignCast(opaque_state));
    std.debug.assert(state.module == 23 and state.failure == 0);
    std.debug.assert(frame.api == 14 and frame.depth == 3);
    state.host_errno = 55;
    state.emergency = 0;
    state.failure = 7;
    frame.result = frame.arguments[0] + frame.arguments[3];
}

fn report(opaque_state: *anyopaque) callconv(.c) void {
    const state: *State = @ptrCast(@alignCast(opaque_state));
    state.reports += 1;
    std.debug.assert(state.failure == 8 and state.emergency == 1);
}

fn switch_to_host(frame: *Frame) callconv(.c) c_int {
    var state = State{};
    host.serve(frame, &state, &state.module, &state.failure, &state.emergency, &state.host_errno, dispatch, report);
    std.debug.assert(state.module == 91 and state.host_errno == 32 and state.reports == 1);
    return 1;
}

fn resume_call() callconv(.c) c_int {
    resumed += 1;
    return @intFromBool(resumed < 2);
}

test "direct crossing leaves mailbox words untouched and restores Host state" {
    var frame = std.mem.zeroes(Frame);
    frame.request = 101;
    frame.response = 101;
    frame.active = 0;
    const arguments = [_]u64{ 1, 8, 16, 7 };
    var hits: u32 = 0;
    var result: u64 = 0;

    const failure = guest.invoke(&frame, 23, 14, 3, &arguments, arguments.len, &hits, switch_to_host, resume_call, &result);

    try std.testing.expectEqual(@as(u64, 8), result);
    try std.testing.expectEqual(@as(c_int, 7), failure);
    try std.testing.expectEqual(@as(u32, 1), hits);
    try std.testing.expectEqual(@as(usize, 2), resumed);
    try std.testing.expectEqual(@as(c_int, 101), frame.request);
    try std.testing.expectEqual(@as(c_int, 101), frame.response);
    try std.testing.expectEqual(@as(c_int, 0), frame.active);
}
