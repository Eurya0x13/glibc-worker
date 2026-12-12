//! JVM publication is a transaction after the Guest loader accepts an image.
const loader = @import("backend.zig");
const jni = @import("jni.zig");
const lifecycle = @import("lifecycle.zig");
const runtime = &lifecycle.runtime;

pub const Lookup = union(enum) { platform, guest: i64 };
const PathResult = enum { valid, invalid, unavailable };

extern fn gw_jvm_log_load(jni.Path, u64, c_int) void;
extern fn gw_jvm_log_failed_retirement(u64) void;

fn handleAsLong(handle: u64) i64 {
    return @bitCast(handle);
}

pub fn libraryHandle(env: *jni.Env, impl: jni.Reference) u64 {
    return @bitCast(jni.gw_jvm_long_field(env, impl, runtime.handle.?));
}

fn raiseFailure(env: *jni.Env, diagnostic: *const loader.Diagnostic) void {
    if (jni.hasException(env)) return;

    const bytes = jni.gw_jvm_new_bytes(env, diagnostic.text().ptr) orelse return;
    const args = [_]jni.Value{.{ .reference = bytes }};
    const failure = jni.gw_jvm_static_object(env, runtime.helper.?, runtime.load_error.?, &args);
    jni.gw_jvm_drop_local(env, bytes);
    const pending = jni.hasException(env);
    if (failure) |exception| {
        if (pending) {
            jni.gw_jvm_drop_local(env, exception);
        } else {
            jni.gw_jvm_rethrow(env, exception);
        }
    }
}

fn forget(env: *jni.Env, handle: u64) void {
    if (runtime.forget == null) return;
    const args = [_]jni.Value{.{ .long = handleAsLong(handle) }};
    jni.gw_jvm_static_void(env, runtime.helper.?, runtime.forget.?, &args);
}

fn rollback(env: *jni.Env, handle: u64) void {
    const cause = jni.gw_jvm_capture_exception(env);
    defer jni.restoreException(env, cause);

    forget(env, handle);
    jni.clearException(env);
    var diagnostic: loader.Diagnostic = .{};
    if (runtime.backend.?.retireOwned(env, handle, &diagnostic) != .ok)
        gw_jvm_log_failed_retirement(handle);
}

fn publish(env: *jni.Env, impl: jni.Reference, library: loader.Library) bool {
    if (jni.hasException(env)) return false;
    if (runtime.remember != null) {
        const from = jni.gw_jvm_object_field(env, impl, runtime.from.?);
        defer if (from) |local| jni.gw_jvm_drop_local(env, local);
        if (jni.hasException(env)) return false;

        // Descriptor lookup needs the owner before the VM sees the new handle.
        const args = [_]jni.Value{ .{ .long = handleAsLong(library.handle) }, .{ .reference = from } };
        jni.gw_jvm_static_void(env, runtime.helper.?, runtime.remember.?, &args);
    }
    if (jni.hasException(env)) return false;

    jni.gw_jvm_store_library(env, impl, runtime.handle.?, runtime.version.?, runtime.loaded, handleAsLong(library.handle), library.jni_version);
    return !jni.hasException(env);
}

fn readPath(env: *jni.Env, name: jni.Reference, storage: *[loader.path_capacity]u8) PathResult {
    const args = [_]jni.Value{.{ .reference = name }};
    const bytes = jni.gw_jvm_static_object(env, runtime.helper.?, runtime.encode_path.?, &args);
    defer if (bytes) |local| jni.gw_jvm_drop_local(env, local);
    if (jni.hasException(env)) return .unavailable;
    const local = bytes orelse return .unavailable;
    return if (jni.gw_jvm_read_path(env, local, storage, storage.len) != 0) .valid else .invalid;
}

pub fn open(env: *jni.Env, impl: jni.Reference, name: jni.Reference, throw_if_missing: bool) loader.Status {
    var path: [loader.path_capacity]u8 = undefined;
    var diagnostic: loader.Diagnostic = .{};
    switch (readPath(env, name, &path)) {
        .valid => {},
        .invalid => {
            diagnostic.set(.argument, "Invalid native library path");
            raiseFailure(env, &diagnostic);
            return .failed;
        },
        .unavailable => return .failed,
    }

    var library: loader.Library = .{};
    const result = runtime.backend.?.autoOpen(env, @ptrCast(&path), &library, &diagnostic);
    switch (result) {
        .ok => {
            gw_jvm_log_load(@ptrCast(&path), library.handle, library.jni_version);
            if (!publish(env, impl, library)) {
                rollback(env, library.handle);
                return .failed;
            }
        },
        .platform => {},
        // throwIfFail applies only to the loader not finding an image.
        else => if (throw_if_missing or diagnostic.code != .load) raiseFailure(env, &diagnostic),
    }
    return result;
}

pub fn close(env: *jni.Env, handle: u64) loader.Status {
    var diagnostic: loader.Diagnostic = .{};
    const result = runtime.backend.?.retireOwned(env, handle, &diagnostic);
    switch (result) {
        .ok => {
            // A synchronous OnUnload may raise after finishing retirement.
            // Forget the owner with a clear JNI state, then rethrow its cause.
            const cause = jni.gw_jvm_capture_exception(env);
            defer jni.restoreException(env, cause);
            forget(env, handle);
            if (cause != null or jni.hasException(env)) return .failed;
        },
        .platform => {},
        else => raiseFailure(env, &diagnostic),
    }
    return result;
}

fn resolve(env: *jni.Env, handle: u64, name: jni.Reference, descriptor: *jni.Object, entry: *?*anyopaque, diagnostic: *loader.Diagnostic) loader.Status {
    // Native symbol and descriptor lookup use JNI's modified UTF-8.
    // Image paths instead use the normal UTF-8 bytes provided by Java.
    const symbol = jni.gw_jvm_utf_chars(env, name) orelse return .failed;
    defer jni.gw_jvm_release_utf(env, name, symbol);
    const signature = jni.gw_jvm_utf_chars(env, descriptor) orelse return .failed;
    defer jni.gw_jvm_release_utf(env, descriptor, signature);
    return runtime.backend.?.find(env, handle, symbol, signature, entry, diagnostic);
}

pub fn findGuest(env: *jni.Env, handle: u64, name: jni.Reference, vm_descriptor: jni.Reference) i64 {
    var diagnostic: loader.Diagnostic = .{};
    if (runtime.backend.?.module_state(handle) != .live) {
        diagnostic.set(.handle, "Guest library is stale or closing");
        raiseFailure(env, &diagnostic);
        return 0;
    }

    const args = [_]jni.Value{ .{ .reference = name }, .{ .long = handleAsLong(handle) } };
    // BambooJDK supplies a borrowed local reference from the current Method.
    // Only the legacy adapter owns a descriptor returned by reflection.
    const reflected = if (vm_descriptor == null)
        jni.gw_jvm_static_object(env, runtime.helper.?, runtime.signature.?, &args)
    else
        null;
    defer if (reflected) |local| jni.gw_jvm_drop_local(env, local);
    if (vm_descriptor == null and jni.hasException(env)) return 0;
    const descriptor = vm_descriptor orelse reflected orelse return 0;

    var entry: ?*anyopaque = null;
    return switch (resolve(env, handle, name, descriptor, &entry, &diagnostic)) {
        .ok => @bitCast(@as(u64, @intFromPtr(entry))),
        .failed => failure: {
            raiseFailure(env, &diagnostic);
            break :failure 0;
        },
        else => 0,
    };
}

pub fn find(env: *jni.Env, handle: u64, name: jni.Reference) Lookup {
    // The backend also recognizes stale Guest tags. Never pass those ids
    // into the original HotSpot lookup as if they were dlopen handles.
    if (runtime.backend.?.owns_handle(handle) == 0) return .platform;
    return .{ .guest = findGuest(env, handle, name, null) };
}
