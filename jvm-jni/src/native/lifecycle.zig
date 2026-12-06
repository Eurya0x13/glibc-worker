//! Own the verified libjava reference and JNI roots while any proxy can run.
const std = @import("std");
const families = @import("families.zig");
const profiles = @import("profiles.zig");

const Env = opaque {};
const Backend = opaque {};
const Image = opaque {};
const Class = opaque {};
const Field = opaque {};
const Method = opaque {};
const Throwable = opaque {};
const Path = [*:0]const u8;

const Identity = extern struct { device: u64, inode: u64 };
const Hook = extern struct { owner: ?*Class = null, original: ?*anyopaque = null };

const Runtime = extern struct {
    shape: ?*const families.Shape = null,
    backend: ?*const Backend = null,
    helper: ?*Class = null,
    handle: ?*Field = null,
    version: ?*Field = null,
    from: ?*Field = null,
    loaded: ?*Field = null,
    verify: ?*Method = null,
    remember: ?*Method = null,
    forget: ?*Method = null,
    signature: ?*Method = null,
    encode_path: ?*Method = null,
    load_error: ?*Method = null,
    hooks: [3]Hook = @splat(.{}),

    fn release(self: *Runtime, env: *Env) void {
        for (self.hooks) |hook| {
            if (hook.owner) |owner| gw_jvm_drop_global_class(env, owner);
        }
        if (self.helper) |helper| gw_jvm_drop_global_class(env, helper);
        self.* = .{};
    }
};

const Prepared = struct {
    runtime: Runtime = .{},
    image: ?*Image = null,

    fn release(self: *Prepared, env: *Env) void {
        self.runtime.release(env);
        if (self.image) |image| gw_jvm_unpin_resident(image);
    }

    fn resolve(self: *Prepared, env: *Env, path: Path, profile: *const profiles.Profile) PrepareError!void {
        const backend = gw_jvm_query_backend() orelse return error.Helpers;
        const family = families.Family.fromCode(profile.family) orelse return error.Helpers;
        self.runtime.backend = backend;
        self.runtime.shape = family.shape();
        const helper = gw_jvm_pin_class(env, "dev/glibc/worker/JvmAdapter") orelse return error.Helpers;
        self.runtime.helper = helper;

        const methods = .{
            .{ "verify", "verifyLibrary", "([BLjava/lang/String;)Z" },
            .{ "remember", "remember", "(JLjava/lang/Class;)V" },
            .{ "forget", "forget", "(J)V" },
            .{ "signature", "nativeSignature", "(Ljava/lang/String;J)Ljava/lang/String;" },
            .{ "encode_path", "encodePath", "(Ljava/lang/String;)[B" },
            .{ "load_error", "loadError", "([B)Ljava/lang/UnsatisfiedLinkError;" },
        };
        inline for (methods) |method| {
            @field(self.runtime, method[0]) = gw_jvm_method(env, helper, method[1], method[2], 1) orelse
                return error.Helpers;
        }

        const verify = self.runtime.verify.?;
        if (gw_jvm_check_digest(env, helper, verify, path, @ptrCast(&profile.libjava_sha256)) == 0)
            return error.LibjavaDigest;
        const image = gw_jvm_pin_resident(path) orelse return error.NotResident;
        self.image = image;
        const vm_image = gw_jvm_selected_vm_image(env, image) orelse return error.WrongVm;
        if (gw_jvm_check_digest(env, helper, verify, vm_image, @ptrCast(&profile.libjvm_sha256)) == 0)
            return error.WrongVm;

        try self.resolveHooks(env, image, path);
    }

    fn resolveHooks(self: *Prepared, env: *Env, image: *Image, path: Path) PrepareError!void {
        const shape = self.runtime.shape.?;
        {
            const impl = gw_jvm_get_class(env, shape.implementation) orelse return error.Hooks;
            defer gw_jvm_drop_local_class(env, impl);

            self.runtime.handle = gw_jvm_field(env, impl, "handle", "J") orelse return error.Hooks;
            self.runtime.version = gw_jvm_field(env, impl, "jniVersion", "I") orelse return error.Hooks;
            self.runtime.from = gw_jvm_field(env, impl, "fromClass", "Ljava/lang/Class;") orelse
                return error.Hooks;
            if (shape.has_loaded_field != 0) {
                self.runtime.loaded = gw_jvm_field(env, impl, "loaded", "Z") orelse return error.Hooks;
            }
        }

        var identity: Identity = undefined;
        if (gw_jvm_identify_image(path, &identity) == 0) return error.Hooks;
        for (&self.runtime.hooks, &shape.hooks) |*hook, *recipe| {
            hook.original = gw_jvm_original(image, recipe.symbol, &identity) orelse return error.Hooks;
            const owner = gw_jvm_pin_class(env, recipe.owner) orelse return error.Hooks;
            hook.owner = owner;
            _ = gw_jvm_method(env, owner, recipe.name, recipe.descriptor, @intFromEnum(recipe.receiver)) orelse
                return error.Hooks;
        }
    }
};

const State = union(enum) {
    idle,
    live: *Image,
    retained: *Image,
};

const Status = enum(c_int) {
    ready,
    no_target,
    path_limit,
    busy,
    helpers,
    libjava_digest,
    not_resident,
    wrong_vm,
    hooks,
    rolled_back,
    retained,
    no_env,
    restore_failed,
};

const PrepareError = error{ Helpers, LibjavaDigest, NotResident, WrongVm, Hooks };

extern fn gw_jvm_lock() void;
extern fn gw_jvm_unlock() void;
extern fn gw_jvm_query_backend() ?*const Backend;
extern fn gw_jvm_pin_resident(Path) ?*Image;
extern fn gw_jvm_unpin_resident(*Image) void;
extern fn gw_jvm_selected_vm_image(*Env, *Image) ?Path;
extern fn gw_jvm_identify_image(Path, *Identity) c_int;
extern fn gw_jvm_original(*Image, Path, *const Identity) ?*anyopaque;
extern fn gw_jvm_get_class(*Env, Path) ?*Class;
extern fn gw_jvm_pin_class(*Env, Path) ?*Class;
extern fn gw_jvm_drop_local_class(*Env, *Class) void;
extern fn gw_jvm_drop_global_class(*Env, *Class) void;
extern fn gw_jvm_field(*Env, *Class, Path, Path) ?*Field;
extern fn gw_jvm_method(*Env, *Class, Path, Path, c_int) ?*Method;
extern fn gw_jvm_check_digest(*Env, *Class, *Method, Path, Path) c_int;
extern fn gw_jvm_register_hook(*Env, *Class, *const families.Hook, *const anyopaque) c_int;
extern fn gw_jvm_capture_exception(*Env) ?*Throwable;
extern fn gw_jvm_has_exception(*Env) c_int;
extern fn gw_jvm_clear_exception(*Env) void;
extern fn gw_jvm_rethrow(*Env, *Throwable) void;
extern fn gw_jvm_log_installed(*const profiles.Profile) void;
extern fn gw_jvm_log_restore(c_int, c_int) void;

var state: State = .idle;
pub var runtime: Runtime = .{};

// Read under the lock shared with reviewed profile updates.
pub fn hasHooks() callconv(.c) c_int {
    return @intFromBool(state != .idle);
}

fn restoreOriginals(env: *Env) bool {
    var first_exception = gw_jvm_capture_exception(env);
    defer if (first_exception) |cause| gw_jvm_rethrow(env, cause);

    // Restore every slot. A failed registration can leave a replacement
    // reachable even when a later restoration succeeds.
    var restored = true;
    for (runtime.hooks, &runtime.shape.?.hooks) |hook, *recipe| {
        if (gw_jvm_register_hook(env, hook.owner.?, recipe, hook.original.?) != 0)
            restored = false;
        if (gw_jvm_has_exception(env) != 0) {
            if (first_exception == null) {
                first_exception = gw_jvm_capture_exception(env);
            } else {
                gw_jvm_clear_exception(env);
            }
            restored = false;
        }
    }
    return restored;
}

fn registerReplacements(env: *Env) bool {
    for (runtime.hooks, &runtime.shape.?.hooks) |hook, *recipe| {
        if (gw_jvm_register_hook(env, hook.owner.?, recipe, recipe.proxy) != 0 or
            gw_jvm_has_exception(env) != 0)
            return false;
    }
    return true;
}

pub fn install(raw_env: ?*Env, directory: ?Path, library: ?Path) callconv(.c) Status {
    const env = raw_env orelse return .no_target;
    var path_storage: [4096]u8 = undefined;
    const path = if (library) |exact|
        std.fmt.bufPrintZ(&path_storage, "{s}", .{exact}) catch return .path_limit
    else
        std.fmt.bufPrintZ(&path_storage, "{s}/libjava.so", .{directory orelse return .no_target}) catch
            return .path_limit;

    gw_jvm_lock();
    defer gw_jvm_unlock();
    if (state != .idle) return .busy;
    const profile = profiles.current();

    var prepared: Prepared = .{};
    defer prepared.release(env);
    prepared.resolve(env, path, profile) catch |err| return switch (err) {
        error.Helpers => .helpers,
        error.LibjavaDigest => .libjava_digest,
        error.NotResident => .not_resident,
        error.WrongVm => .wrong_vm,
        error.Hooks => .hooks,
    };

    // A proxy can become reachable during RegisterNatives. Publish only
    // after the complete recipe is available, and retain it unless rollback
    // proves no proxy is left registered.
    runtime = prepared.runtime;
    if (!registerReplacements(env)) {
        const restored = restoreOriginals(env);
        gw_jvm_log_restore(1, @intFromBool(restored));
        if (restored) {
            runtime = .{};
            return .rolled_back;
        }
        state = .{ .retained = prepared.image.? };
        prepared = .{};
        return .retained;
    }

    state = .{ .live = prepared.image.? };
    prepared = .{};
    gw_jvm_log_installed(profile);
    return .ready;
}

pub fn restore(raw_env: ?*Env) callconv(.c) Status {
    const env = raw_env orelse return .no_env;
    gw_jvm_lock();
    defer gw_jvm_unlock();
    const image = switch (state) {
        .idle => return .ready,
        .live, .retained => |image| image,
    };

    const restored = restoreOriginals(env);
    gw_jvm_log_restore(0, @intFromBool(restored));
    if (!restored) {
        state = .{ .retained = image };
        return .restore_failed;
    }

    runtime.release(env);
    gw_jvm_unpin_resident(image);
    state = .idle;
    return .ready;
}

comptime {
    if (@sizeOf(Runtime) != 152 or @offsetOf(Runtime, "hooks") != 104 or @sizeOf(Hook) != 16)
        @compileError("JVM runtime state C ABI");
}
