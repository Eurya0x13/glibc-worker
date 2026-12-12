//! BambooJDK's libjava owns the dispatch point. The table is immutable
//! and remains valid until the VM has quiesced and removed it.
const calls = @import("calls.zig");
const jni = @import("jni.zig");
const runtime = &@import("lifecycle.zig").runtime;
const Env = jni.Env;
const Ref = jni.Reference;

const Loader = extern struct {
    version: i32 = 1,
    size: i32 = @sizeOf(Loader),
    load: *const fn (*Env, Ref, Ref, u8) callconv(.c) i32 = load,
    owns: *const fn (i64) callconv(.c) i32 = owns,
    find: *const fn (*Env, i64, Ref, *jni.Object) callconv(.c) i64 = find,
    unload: *const fn (*Env, i64) callconv(.c) void = unload,
};

pub const Exchange = *const fn (?*const Loader, ?*const Loader) callconv(.c) i32;
pub const symbol = "BambooJDK_ExchangeGuestLoaderV1";
pub const table: Loader = .{};

// The VM only sees the address of android-jni's process-lifetime table.
// Never copy a binding into generated code or keep a Guest module alive.
const Stubs = opaque {};
extern fn gw_jni_get_guest_stubs_v1() ?*const Stubs;

pub const Wrappers = struct {
    const Swap = *const fn (?*const Stubs, ?*const Stubs) callconv(.c) i32;
    pub const symbol_name = "JVM_BambooExchangeGuestStubsV1";
    stubs: *const Stubs,
    swap: Swap,

    pub fn prepare(address: *anyopaque) ?Wrappers {
        const target = @import("builtin").target;
        if (target.cpu.arch != .aarch64 or !target.abi.isAndroid()) return null;
        return .{
            .stubs = gw_jni_get_guest_stubs_v1() orelse return null,
            .swap = @ptrCast(@alignCast(address)),
        };
    }

    pub fn install(self: Wrappers) bool {
        return self.swap(null, self.stubs) == 0;
    }

    pub fn remove(self: Wrappers) bool {
        return self.swap(self.stubs, null) == 0;
    }
};

fn load(env: *Env, lib: Ref, name: Ref, throws: u8) callconv(.c) i32 {
    return switch (calls.open(env, lib, name, throws != 0)) {
        .platform => 0,
        .ok => 1,
        else => -1,
    };
}

fn owns(handle: i64) callconv(.c) i32 {
    return runtime.backend.?.owns_handle(@bitCast(handle));
}

fn find(env: *Env, handle: i64, name: Ref, descriptor: *jni.Object) callconv(.c) i64 {
    return calls.findGuest(env, @bitCast(handle), name, descriptor);
}

fn unload(env: *Env, handle: i64) callconv(.c) void {
    _ = calls.close(env, @bitCast(handle));
}

comptime {
    if (@sizeOf(Loader) != 40 or @offsetOf(Loader, "load") != 8)
        @compileError("BambooJDK loader ABI v1");
}
