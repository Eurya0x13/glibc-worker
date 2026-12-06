//! Exact HotSpot native prototypes for the reviewed loader families.
const calls = @import("calls.zig");
const jni = @import("jni.zig");
const loader = @import("backend.zig");
const runtime = &@import("lifecycle.zig").runtime;

const Env = jni.Env;
const Ref = jni.Reference;
const Boolean = u8;
const Slot = enum(usize) { load, unload, find };

fn original(comptime slot: Slot, comptime Prototype: type) Prototype {
    return @ptrCast(@alignCast(runtime.hooks[@intFromEnum(slot)].original.?));
}

fn routeLoad(env: *Env, lib: Ref, name: Ref, builtin: Boolean, is_jni: Boolean, throws: Boolean) loader.Status {
    if (builtin != 0 or is_jni == 0) return .platform;
    return calls.open(env, lib, name, throws != 0);
}

pub fn load8(env: *Env, lib: Ref, name: Ref, builtin: Boolean) callconv(.c) void {
    if (routeLoad(env, lib, name, builtin, 1, 1) == .platform)
        original(.load, @TypeOf(&load8))(env, lib, name, builtin);
}

pub fn load10(env: *Env, lib: Ref, name: Ref, builtin: Boolean) callconv(.c) Boolean {
    const route = routeLoad(env, lib, name, builtin, 1, 1);
    return if (route == .platform)
        original(.load, @TypeOf(&load10))(env, lib, name, builtin)
    else
        @intFromBool(route == .ok);
}

pub fn load10Throw(env: *Env, lib: Ref, name: Ref, builtin: Boolean, throws: Boolean) callconv(.c) Boolean {
    const route = routeLoad(env, lib, name, builtin, 1, throws);
    return if (route == .platform)
        original(.load, @TypeOf(&load10Throw))(env, lib, name, builtin, throws)
    else
        @intFromBool(route == .ok);
}

pub fn load15(env: *Env, class: Ref, lib: Ref, name: Ref, builtin: Boolean, is_jni: Boolean) callconv(.c) Boolean {
    const route = routeLoad(env, lib, name, builtin, is_jni, 1);
    return if (route == .platform)
        original(.load, @TypeOf(&load15))(env, class, lib, name, builtin, is_jni)
    else
        @intFromBool(route == .ok);
}

pub fn load18(env: *Env, class: Ref, lib: Ref, name: Ref, builtin: Boolean, is_jni: Boolean, throws: Boolean) callconv(.c) Boolean {
    const route = routeLoad(env, lib, name, builtin, is_jni, throws);
    return if (route == .platform)
        original(.load, @TypeOf(&load18))(env, class, lib, name, builtin, is_jni, throws)
    else
        @intFromBool(route == .ok);
}

// This descriptor matches 15–17, with a throw policy in place of isJNI.
pub fn load19(env: *Env, class: Ref, lib: Ref, name: Ref, builtin: Boolean, throws: Boolean) callconv(.c) Boolean {
    const route = routeLoad(env, lib, name, builtin, 1, throws);
    return if (route == .platform)
        original(.load, @TypeOf(&load19))(env, class, lib, name, builtin, throws)
    else
        @intFromBool(route == .ok);
}

pub fn unload8(env: *Env, lib: Ref, name: Ref, builtin: Boolean) callconv(.c) void {
    if (calls.close(env, calls.libraryHandle(env, lib)) == .platform)
        original(.unload, @TypeOf(&unload8))(env, lib, name, builtin);
}

pub fn unload10(env: *Env, class: Ref, name: Ref, builtin: Boolean, handle: i64) callconv(.c) void {
    if (calls.close(env, @bitCast(handle)) == .platform)
        original(.unload, @TypeOf(&unload10))(env, class, name, builtin, handle);
}

pub fn unload15(env: *Env, class: Ref, name: Ref, builtin: Boolean, is_jni: Boolean, handle: i64) callconv(.c) void {
    if (calls.close(env, @bitCast(handle)) == .platform)
        original(.unload, @TypeOf(&unload15))(env, class, name, builtin, is_jni, handle);
}

pub fn find8(env: *Env, lib: Ref, name: Ref) callconv(.c) i64 {
    return switch (calls.find(env, calls.libraryHandle(env, lib), name)) {
        .platform => original(.find, @TypeOf(&find8))(env, lib, name),
        .guest => |entry| entry,
    };
}

pub fn find15(env: *Env, class: Ref, lib: Ref, name: Ref) callconv(.c) i64 {
    return switch (calls.find(env, calls.libraryHandle(env, lib), name)) {
        .platform => original(.find, @TypeOf(&find15))(env, class, lib, name),
        .guest => |entry| entry,
    };
}

pub fn find19(env: *Env, class: Ref, handle: i64, name: Ref) callconv(.c) i64 {
    return switch (calls.find(env, @bitCast(handle), name)) {
        .platform => original(.find, @TypeOf(&find19))(env, class, handle, name),
        .guest => |entry| entry,
    };
}
