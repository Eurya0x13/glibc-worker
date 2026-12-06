//! Own the trampoline, image scopes and VM local frame through one ordinary
//! native entry. C adapters handle the VM's JNI table and libffi ABI.
const Frame = extern struct {
    context: *anyopaque,
    module: *u64,
    depth: *c_int,
    marshal_error: *c_int,
};

const Operations = extern struct {
    scope_enter: *const fn (u64) callconv(.c) c_int,
    scope_leave: *const fn (u64) callconv(.c) c_int,
    push: *const fn (*anyopaque, *Frame) callconv(.c) c_int,
    invoke: *const fn (*anyopaque, *anyopaque, [*]*anyopaque, ?*anyopaque, *u64) callconv(.c) void,
    pop: *const fn (*anyopaque, *anyopaque, c_int, *u64, ?*anyopaque) callconv(.c) void,
};

fn enter(active: *c_int, module: u64, provider: u64, env: *anyopaque, binding: *anyopaque, arguments: [*]*anyopaque, locals: ?*anyopaque, result: ?*anyopaque, ops: *const Operations) callconv(.c) c_int {
    _ = @atomicRmw(c_int, active, .Add, 1, .seq_cst);
    var owner_held = false;
    var provider_held = false;
    defer {
        _ = @atomicRmw(c_int, active, .Sub, 1, .seq_cst);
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
    frame.module.* = module;
    frame.depth.* += 1;
    frame.marshal_error.* = 0;

    var value: u64 = 0;
    ops.invoke(frame.context, binding, arguments, locals, &value);
    ops.pop(frame.context, binding, saved_depth + 1, &value, result);

    frame.marshal_error.* = saved_error;
    frame.depth.* = saved_depth;
    frame.module.* = saved_module;
    return 0;
}

comptime {
    @export(&enter, .{ .name = "gw_host_forward_entry", .visibility = .hidden });
}
