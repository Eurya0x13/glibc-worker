//! Loader ABI used by JVM calls. The retire slot was added after the v1 prefix.
const std = @import("std");
const jni = @import("jni.zig");

pub const path_capacity = 4096;
pub const Status = enum(c_int) { failed = -1, platform = 0, ok = 1, not_found = 2, _ };
pub const Code = enum(c_int) { none = 0, argument = 1, load = 6, handle = 8, _ };
const ModuleState = enum(c_int) { stale = -1, loading = 1, live = 2, closing = 3, _ };
const OpenMode = enum(u32) { auto = 0 };

pub const Diagnostic = extern struct {
    code: Code = .none,
    message: [512]u8 = @splat(0),

    pub fn set(self: *Diagnostic, code: Code, message: []const u8) void {
        std.debug.assert(message.len < self.message.len);
        self.code = code;
        @memcpy(self.message[0..message.len], message);
        self.message[message.len] = 0;
    }

    pub fn text(self: *const Diagnostic) [:0]const u8 {
        const end = std.mem.indexOfScalar(u8, &self.message, 0) orelse return "Guest operation failed";
        return if (end == 0) "Guest operation failed" else self.message[0..end :0];
    }
};

pub const Library = extern struct { handle: u64 = 0, jni_version: c_int = 0 };

const Close = *const fn (*jni.Env, u64, *Diagnostic) callconv(.c) Status;

const WithRetire = extern struct { base: Backend, retire: ?Close };

pub const Backend = extern struct {
    abi_version: u32,
    struct_size: u32,
    open: *const fn (*jni.Env, jni.Path, OpenMode, *Library, *Diagnostic) callconv(.c) Status,
    find: *const fn (*jni.Env, u64, jni.Path, jni.Path, *?*anyopaque, *Diagnostic) callconv(.c) Status,
    close: Close,
    owns_handle: *const fn (u64) callconv(.c) c_int,
    module_state: *const fn (u64) callconv(.c) ModuleState,

    pub fn autoOpen(self: *const Backend, env: *jni.Env, path: jni.Path, result: *Library, diagnostic: *Diagnostic) Status {
        return self.open(env, path, .auto, result, diagnostic);
    }

    pub fn retireOwned(self: *const Backend, env: *jni.Env, handle: u64, diagnostic: *Diagnostic) Status {
        if (self.struct_size >= @sizeOf(WithRetire)) {
            const extended: *const WithRetire = @ptrCast(self);
            if (extended.retire) |retire| return retire(env, handle, diagnostic);
        }
        return self.close(env, handle, diagnostic);
    }
};

comptime {
    if (@sizeOf(Backend) != 48 or @sizeOf(WithRetire) != 56 or @offsetOf(WithRetire, "retire") != 48 or
        @sizeOf(Library) != 16 or @offsetOf(Library, "jni_version") != 8 or
        @sizeOf(Diagnostic) != 516 or @offsetOf(Diagnostic, "message") != 4 or
        @sizeOf(jni.Value) != 8 or @alignOf(jni.Value) != 8) @compileError("JVM loader calls C ABI");
}
