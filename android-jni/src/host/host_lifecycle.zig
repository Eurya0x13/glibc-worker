//! Process lifecycle, stable Host slots, and Guest attachment decisions.
const std = @import("std");

const Phase = enum(c_int) { new, starting, started, ready, stopping, stopped, quarantined };
const Claim = enum(c_int) { claimed, refused, missing_adapter };
const Completion = enum(c_int) { start, guest_ready };
const LoaderStop = enum(c_int) { stopped, busy, unsafe };
const Adapter = opaque {};
const has_adapter = !@import("builtin").target.abi.isAndroid();
const jni_ok = 0;
const jni_err = -1;

const ClaimOps = extern struct {
    lock: *const fn () callconv(.c) void,
    unlock: *const fn () callconv(.c) void,
    quarantined: *const fn () callconv(.c) c_int,
};

const ShutdownOps = extern struct {
    stop_loader: *const fn (*anyopaque) callconv(.c) LoaderStop,
    restore_vm: *const fn (*anyopaque) callconv(.c) c_int,
    join_threads: *const fn (*anyopaque) callconv(.c) c_int,
    release: *const fn (*anyopaque) callconv(.c) void,
    quarantine: *const fn () callconv(.c) void,
};

const Lifecycle = struct {
    phase: std.atomic.Value(Phase) = .init(.new),
    // Only registration and the start claim touch this field. Both hold the
    // same native mutex and neither calls the VM while holding it.
    adapter: if (has_adapter) ?*const Adapter else void = if (has_adapter) null else {},

    fn available(self: *const Lifecycle, ops: *const ClaimOps) bool {
        return self.phase.load(.acquire) == .new and ops.quarantined() == 0;
    }

    fn advance(self: *Lifecycle, expected: Phase, next: Phase) void {
        // After claiming startup, only the lifecycle owner publishes phases.
        std.debug.assert(self.phase.load(.acquire) == expected);
        self.phase.store(next, .release);
    }
};

var lifecycle: Lifecycle = .{};

fn phase(quarantined: c_int) callconv(.c) Phase {
    return if (quarantined != 0) .quarantined else lifecycle.phase.load(.acquire);
}

fn registerAdapter(candidate: *const Adapter, ops: *const ClaimOps) callconv(.c) c_int {
    ops.lock();
    defer ops.unlock();
    if (!lifecycle.available(ops)) return 0;
    if (lifecycle.adapter) |existing| {
        if (existing != candidate) return 0;
    }
    lifecycle.adapter = candidate;
    return 1;
}

fn claimStart(require_vm: c_int, selected: *?*const Adapter, ops: *const ClaimOps) callconv(.c) Claim {
    ops.lock();
    defer ops.unlock();
    if (require_vm != 0 and (!has_adapter or lifecycle.adapter == null)) return .missing_adapter;
    if (!lifecycle.available(ops)) return .refused;

    selected.* = if (has_adapter) lifecycle.adapter else null;
    lifecycle.advance(.new, .starting);
    return .claimed;
}

fn complete(mark: Completion) callconv(.c) void {
    switch (mark) {
        .start => lifecycle.advance(.starting, .started),
        .guest_ready => lifecycle.advance(.started, .ready),
    }
}

fn shutdown(context: *anyopaque, ops: *const ShutdownOps) callconv(.c) c_int {
    lifecycle.advance(.ready, .stopping);
    switch (ops.stop_loader(context)) {
        .stopped => {},
        .busy => {
            lifecycle.advance(.stopping, .ready);
            return jni_err;
        },
        .unsafe => {
            ops.quarantine();
            return jni_err;
        },
    }

    if (ops.restore_vm(context) == 0 or ops.join_threads(context) == 0) {
        ops.quarantine();
        return jni_err;
    }

    // Stop admission and prove the owned threads joined before dropping
    // the holder of their VM references.
    ops.release(context);
    lifecycle.advance(.stopping, .stopped);
    return jni_ok;
}

const Allocate = *const fn () callconv(.c) ?*anyopaque;
const Discard = *const fn (*anyopaque) callconv(.c) void;

fn lookupSlot(word: *usize, allocate: ?Allocate, discard: Discard) callconv(.c) ?*anyopaque {
    const published = @atomicLoad(usize, word, .acquire);
    if (published != 0) return @ptrFromInt(published);

    const create = allocate orelse return null;
    const candidate = create() orelse return null;
    if (@cmpxchgStrong(usize, word, 0, @intFromPtr(candidate), .acq_rel, .acquire)) |winner| {
        discard(candidate);
        return @ptrFromInt(winner);
    }
    // Only an unpublished candidate can be freed. The slot remains pinned
    // while any Host binding could still refer to its private storage.
    return candidate;
}

const SlotState = enum(c_int) {
    free = 0,
    running = 2,
    guest_attach = 6,
    attach_starting = 7,
    attach_failed = 9,
    _,
};
const SlotAction = enum(c_int) { keep, attach, reap };

fn slotAction(state: *SlotState, origin: *const c_int, host_done: *const c_int, guest_done: *const c_int) callconv(.c) SlotAction {
    const prior = @cmpxchgStrong(SlotState, state, .guest_attach, .attach_starting, .seq_cst, .seq_cst) orelse
        return .attach;
    if ((prior == .running or prior == .attach_failed) and @atomicLoad(c_int, origin, .seq_cst) != 0 and
        @atomicLoad(c_int, host_done, .seq_cst) != 0 and @atomicLoad(c_int, guest_done, .seq_cst) != 0)
        return .reap;
    return .keep;
}

fn slotIdle(state: *const SlotState, origin: *const c_int, closing: *const c_int) callconv(.c) c_int {
    // This is a quiescence check after producers are stopped, not admission.
    const observed = @atomicLoad(SlotState, state, .acquire);
    const idle = observed == .free or (observed == .running and
        @atomicLoad(c_int, origin, .seq_cst) == 0 and @atomicLoad(c_int, closing, .seq_cst) == 0);
    return @intFromBool(idle);
}

comptime {
    @export(&phase, .{ .name = "gw_host_lifecycle_phase", .visibility = .hidden });
    if (has_adapter) @export(&registerAdapter, .{ .name = "gw_host_lifecycle_register_adapter", .visibility = .hidden });
    @export(&claimStart, .{ .name = "gw_host_lifecycle_claim", .visibility = .hidden });
    @export(&complete, .{ .name = "gw_host_lifecycle_complete", .visibility = .hidden });
    @export(&shutdown, .{ .name = "gw_host_lifecycle_shutdown", .visibility = .hidden });
    @export(&lookupSlot, .{ .name = "gw_host_slot_lookup", .visibility = .hidden });
    @export(&slotAction, .{ .name = "gw_host_slot_action_for", .visibility = .hidden });
    @export(&slotIdle, .{ .name = "gw_host_slot_idle", .visibility = .hidden });
}
