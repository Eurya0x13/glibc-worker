//! Restore the carrier's parent state after dispatch through the real VM.
const Frame = @import("handoff_frame").Frame;
const Dispatch = *const fn (*anyopaque, *Frame) callconv(.c) void;
const Report = *const fn (*anyopaque) callconv(.c) void;

pub fn serve(frame: *Frame, context: *anyopaque, module: *u64, marshal_failure: *c_int, emergency: *c_int, host_errno: *c_int, dispatch: Dispatch, report: Report) callconv(.c) void {
    const previous_module = module.*;
    const previous_failure = marshal_failure.*;
    const previous_emergency = emergency.*;
    const saved_errno = host_errno.*;

    module.* = frame.module;
    marshal_failure.* = 0;
    dispatch(context, frame);

    if (frame.failure == 0) frame.failure = marshal_failure.*;
    marshal_failure.* = previous_failure;
    emergency.* = previous_emergency;
    if (frame.failure != 0) report(context);
    module.* = previous_module;
    host_errno.* = saved_errno;
}

comptime {
    @export(&serve, .{ .name = "gw_host_direct_callback", .visibility = .hidden });
}
