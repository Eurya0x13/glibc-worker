//! Own the daemon from the first deferred close until the loader has stopped.
const c = @import("std").c;

const Diagnostic = opaque {};
const Queue = *const fn (u64, ?*Diagnostic) callconv(.c) c_int;
const Run = *const fn (?*anyopaque) callconv(.c) ?*anyopaque;
const Outcome = enum(c_int) { queued, rejected, stopped, start_failed };
const State = union(enum) {
    idle,
    running: c.pthread_t,
    start_failed,
    stopped,
};

var mutex: c.pthread_mutex_t = c.PTHREAD_MUTEX_INITIALIZER;
var state: State = .idle;
threadlocal var worker = false;

fn markWorker() callconv(.c) void {
    worker = true;
}

fn isWorker() callconv(.c) c_int {
    return @intFromBool(worker);
}

fn enqueue(id: u64, diagnostic: ?*Diagnostic, queue: Queue, run: Run, result: *c_int) callconv(.c) Outcome {
    _ = c.pthread_mutex_lock(&mutex);
    defer _ = c.pthread_mutex_unlock(&mutex);

    switch (state) {
        .stopped => return .stopped,
        .start_failed => return .start_failed,
        .idle, .running => {},
    }

    // Queue and startup are serialized so a successful enqueue always has
    // a retirement worker. The caller quarantines a failed startup.
    result.* = queue(id, diagnostic);
    if (result.* != 1) return .rejected; // GW_OK
    if (state == .idle) {
        var thread: c.pthread_t = undefined;
        if (c.pthread_create(&thread, null, run, null) != .SUCCESS) {
            state = .start_failed;
            return .start_failed;
        }
        state = .{ .running = thread };
    }
    return .queued;
}

fn stop() callconv(.c) c_int {
    _ = c.pthread_mutex_lock(&mutex);
    const prior = state;
    state = .stopped;
    _ = c.pthread_mutex_unlock(&mutex);

    // The loader has closed admission and woken the daemon. A successful
    // join owns its completion and keeps the VM out of the critical section.
    return switch (prior) {
        .running => |thread| @intFromEnum(c.pthread_join(thread, null)),
        .start_failed => 1,
        .idle, .stopped => 0,
    };
}

comptime {
    @export(&markWorker, .{ .name = "gw_retirement_mark_worker", .visibility = .hidden });
    @export(&isWorker, .{ .name = "gw_retirement_is_worker", .visibility = .hidden });
    @export(&enqueue, .{ .name = "gw_retirement_enqueue", .visibility = .hidden });
    @export(&stop, .{ .name = "gw_retirement_stop", .visibility = .hidden });
}
