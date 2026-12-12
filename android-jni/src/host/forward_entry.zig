//! Own the trampoline, image scopes and VM local frame through one ordinary
//! native entry. C adapters handle the VM's JNI table and libffi ABI.
const std = @import("std");
const admission = @import("borrowed_admission.zig");

const max_thread_slots = 128;
const max_nested_bindings = 16;

// Shared with gw_binding_thread in forward_entry.h.
const BindingThread = extern struct {
    in_use: std.atomic.Value(bool) align(64) = .init(false),
    depth: std.atomic.Value(u32) = .init(0),
    stack: [max_nested_bindings]std.atomic.Value(usize) = @splat(.init(0)),
};

comptime {
    if (@offsetOf(BindingThread, "depth") != 4 or
        @offsetOf(BindingThread, "stack") != 8 or
        @alignOf(BindingThread) != 64 or @sizeOf(BindingThread) != 192 or
        @sizeOf(std.atomic.Value(usize)) != 8)
        @compileError("binding thread publication C ABI");
}

var binding_threads: [max_thread_slots]BindingThread = @splat(.{});
var binding_high_water: std.atomic.Value(usize) = .init(0);
threadlocal var current_binding_thread: ?*BindingThread = null;

var key_state: std.atomic.Value(u8) = .init(0);
var thread_key: std.c.pthread_key_t = undefined;

extern fn pthread_key_create(*std.c.pthread_key_t, ?*const fn (?*anyopaque) callconv(.c) void) c_int;
extern fn pthread_setspecific(std.c.pthread_key_t, ?*const anyopaque) c_int;

inline fn compilerBarrier() void {
    asm volatile ("" ::: .{ .memory = true });
}

fn releaseBindingThread(raw: ?*anyopaque) callconv(.c) void {
    const node: *BindingThread = @ptrCast(@alignCast(raw orelse return));
    node.depth.store(0, .monotonic);
    for (&node.stack) |*slot| {
        slot.store(0, .monotonic);
    }
    if (current_binding_thread == node) {
        current_binding_thread = null;
    }
    node.in_use.store(false, .release);
}

fn ensureThreadKey() bool {
    var state = key_state.load(.acquire);
    if (state == 2) return true;
    while (state != 2) {
        if (state == 0 and key_state.cmpxchgWeak(0, 1, .acq_rel, .acquire) == null) {
            if (pthread_key_create(&thread_key, releaseBindingThread) != 0) {
                key_state.store(0, .release);
                return false;
            }
            key_state.store(2, .release);
            return true;
        }
        std.atomic.spinLoopHint();
        state = key_state.load(.acquire);
    }
    return true;
}

fn acquireBindingThread() ?*BindingThread {
    if (!ensureThreadKey()) return null;
    _ = admission.membarrierReady();
    for (&binding_threads, 0..) |*node, i| {
        if (!node.in_use.load(.monotonic) and
            node.in_use.cmpxchgStrong(false, true, .seq_cst, .monotonic) == null)
        {
            var cur = binding_high_water.load(.monotonic);
            while (cur < i + 1) {
                cur = binding_high_water.cmpxchgWeak(cur, i + 1, .seq_cst, .monotonic) orelse break;
            }
            current_binding_thread = node;
            _ = pthread_setspecific(thread_key, node);
            return node;
        }
    }
    return null;
}

const Guard = struct {
    node: ?*BindingThread,
    index: u32,
    fallback: ?*c_int,

    fn enterWithNode(binding: *const anyopaque, active: *c_int, node: ?*BindingThread) Guard {
        if (node) |slot| {
            const d = slot.depth.load(.monotonic);
            // The caller is synchronous. The enclosing guard keeps this
            // binding visible to retirement until the inner call returns.
            // Each entry still acquires its own module and provider scopes.
            if (d != 0 and slot.stack[d - 1].load(.monotonic) == @intFromPtr(binding)) {
                return .{ .node = null, .index = 0, .fallback = null };
            }
            if (d < max_nested_bindings) {
                const fast = admission.membarrierReady();
                slot.stack[d].store(@intFromPtr(binding), .monotonic);
                if (fast) {
                    slot.depth.store(d + 1, .monotonic);
                    compilerBarrier();
                } else {
                    slot.depth.store(d + 1, .seq_cst);
                }
                return .{ .node = slot, .index = d, .fallback = null };
            }
        }
        _ = @atomicRmw(c_int, active, .Add, 1, .acq_rel);
        return .{ .node = null, .index = 0, .fallback = active };
    }

    fn enter(binding: *const anyopaque, active: *c_int) Guard {
        return enterWithNode(binding, active, current_binding_thread orelse acquireBindingThread());
    }

    fn leave(self: Guard) void {
        if (self.node) |slot| {
            if (admission.membarrierReady()) {
                compilerBarrier();
                slot.depth.store(self.index, .monotonic);
                slot.stack[self.index].store(0, .monotonic);
                compilerBarrier();
            } else {
                slot.depth.store(self.index, .seq_cst);
                slot.stack[self.index].store(0, .release);
            }
        } else if (self.fallback) |active| {
            _ = @atomicRmw(c_int, active, .Sub, 1, .release);
        }
    }
};

fn bindingInUse(binding: *const anyopaque) callconv(.c) c_int {
    const target = @intFromPtr(binding);
    const count = binding_high_water.load(.acquire);
    if (count == 0) return 0;
    admission.expeditedBarrier();
    for (binding_threads[0..count]) |*node| {
        if (!node.in_use.load(.acquire)) continue;
        const depth = @min(node.depth.load(.acquire), max_nested_bindings);
        for (0..depth) |i| {
            if (node.stack[i].load(.acquire) == target) return 1;
        }
    }
    return 0;
}

const Frame = extern struct {
    context: *anyopaque,
    module: *u64,
    depth: *c_int,
    marshal_error: *c_int,
    entry_depth: *c_int,
    entry_pushed: *c_int,
    lazy_frame: c_int,
};

const Operations = extern struct {
    scope_enter: *const fn (u64) callconv(.c) c_int,
    scope_leave: *const fn (u64) callconv(.c) c_int,
    push: *const fn (*anyopaque, *Frame) callconv(.c) c_int,
    invoke: *const fn (*anyopaque, *anyopaque, [*]*anyopaque, ?*anyopaque, *u64) callconv(.c) void,
    pop: *const fn (*anyopaque, *anyopaque, c_int, *u64, ?*anyopaque) callconv(.c) void,
};

fn enter(active: *c_int, module: u64, provider: u64, env: *anyopaque, binding: *anyopaque, arguments: [*]*anyopaque, locals: ?*anyopaque, result: ?*anyopaque, ops: *const Operations) callconv(.c) c_int {
    const guard = Guard.enter(binding, active);
    var owner_held = false;
    var provider_held = false;
    defer {
        guard.leave();
        if (provider_held) _ = ops.scope_leave(provider);
        if (owner_held) _ = ops.scope_leave(module);
    }

    owner_held = ops.scope_enter(module) != 0;
    if (!owner_held) return 1;
    if (provider != 0) {
        provider_held = ops.scope_enter(provider) != 0;
        if (!provider_held) return 1;
    }

    // A failed push already left a VM exception. The caller has initialized
    // the ABI result to zero, and the defer still releases the image scopes.
    var frame: Frame = undefined;
    if (ops.push(env, &frame) == 0) return 0;

    const saved_module = frame.module.*;
    const saved_depth = frame.depth.*;
    const saved_error = frame.marshal_error.*;
    const saved_entry_depth = frame.entry_depth.*;
    const saved_entry_pushed = frame.entry_pushed.*;
    frame.module.* = module;
    frame.depth.* += 1;
    frame.marshal_error.* = 0;
    if (frame.lazy_frame != 0) {
        frame.entry_depth.* = saved_depth + 1;
        frame.entry_pushed.* = 0;
    } else {
        frame.entry_depth.* = 0;
        frame.entry_pushed.* = 1;
    }

    var value: u64 = 0;
    ops.invoke(frame.context, binding, arguments, locals, &value);
    ops.pop(frame.context, binding, saved_depth + 1, &value, result);

    frame.entry_pushed.* = saved_entry_pushed;
    frame.entry_depth.* = saved_entry_depth;
    frame.marshal_error.* = saved_error;
    frame.depth.* = saved_depth;
    frame.module.* = saved_module;
    return 0;
}

const GuardHandle = extern struct {
    node: ?*anyopaque,
    index: u32,
    used_fallback: c_int,
};

fn guardEnter(binding: *const anyopaque, active: *c_int, out: *GuardHandle) callconv(.c) void {
    const g = Guard.enter(binding, active);
    out.* = .{
        .node = g.node,
        .index = g.index,
        .used_fallback = @intFromBool(g.fallback != null),
    };
}

fn guardEnterCached(binding: *const anyopaque, active: *c_int, out: *GuardHandle, node_cache: *?*anyopaque) callconv(.c) void {
    const node: ?*BindingThread = if (node_cache.*) |ptr|
        @ptrCast(@alignCast(ptr))
    else blk: {
        const fresh = current_binding_thread orelse acquireBindingThread();
        node_cache.* = fresh;
        break :blk fresh;
    };
    const g = Guard.enterWithNode(binding, active, node);
    out.* = .{
        .node = g.node,
        .index = g.index,
        .used_fallback = @intFromBool(g.fallback != null),
    };
}

fn guardLeave(handle: *const GuardHandle, active: *c_int) callconv(.c) void {
    const g = Guard{
        .node = if (handle.node) |ptr| @ptrCast(@alignCast(ptr)) else null,
        .index = handle.index,
        .fallback = if (handle.used_fallback != 0) active else null,
    };
    g.leave();
}

comptime {
    @export(&enter, .{ .name = "gw_host_forward_entry", .visibility = .hidden });
    @export(&bindingInUse, .{ .name = "gw_host_binding_in_use", .visibility = .hidden });
    @export(&guardEnter, .{ .name = "gw_host_binding_guard_enter", .visibility = .hidden });
    @export(&guardEnterCached, .{ .name = "gw_host_binding_guard_enter_cached", .visibility = .hidden });
    @export(&guardLeave, .{ .name = "gw_host_binding_guard_leave", .visibility = .hidden });
}
