//! Dispatch an already validated synchronous callback on its own carrier.
const Frame = @import("handoff_frame").Frame;
const Transfer = *const fn (*Frame) callconv(.c) c_int;
const Resume = *const fn () callconv(.c) c_int;

pub fn invoke(frame: *Frame, module: u64, api: c_int, depth: c_int, args: ?[*]const u64, count: u32, hit: *u32, transfer: Transfer, resume_call: Resume, result: *u64) callconv(.c) c_int {
    frame.depth = depth;
    frame.module = module;
    frame.api = api;
    frame.failure = 0;
    frame.result = 0;
    switch (count) {
        0 => {},
        inline 1...4 => |n| @memcpy(frame.arguments[0..n], args.?[0..n]),
        5...8 => @memcpy(frame.arguments[0..count], args.?[0..count]),
        else => @trap(),
    }
    _ = @atomicRmw(u32, hit, .Add, 1, .monotonic);

    var pending = transfer(frame);
    while (pending != 0) pending = resume_call();
    result.* = frame.result;
    return frame.failure;
}

comptime {
    @export(&invoke, .{ .name = "gw_guest_direct_callback", .visibility = .hidden });
}
