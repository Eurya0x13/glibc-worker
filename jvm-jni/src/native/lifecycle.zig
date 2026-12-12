//! Own the verified libjava reference and JNI roots while any proxy can run.
const std = @import("std");
const jni = @import("jni.zig");
const families = @import("families.zig");
const profiles = @import("profiles.zig");
const bamboo = @import("bamboo.zig");

const Env = jni.Env;
const Backend = @import("backend.zig").Backend;
const Image = opaque {};
const Class = jni.Object;
const Field = jni.Field;
const Method = jni.Method;
const Throwable = jni.Object;
const Path = jni.Path;

const Identity = extern struct { device: u64, inode: u64 };
const Hook = extern struct { owner: ?*Class = null, original: ?*anyopaque = null };

pub const Runtime = extern struct {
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
    exchange: ?bamboo.Exchange = null,
    wrappers: ?bamboo.Wrappers = null,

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

        var identity: Identity = undefined;
        if (gw_jvm_identify_image(path, &identity) == 0) return error.Hooks;
        if (gw_jvm_original(image, bamboo.symbol, &identity)) |address| {
            if (family != .native_libraries_19) return error.Hooks;
            self.exchange = @ptrCast(@alignCast(address));
            // libjava depends on the resident libjvm. Accept the optional
            // wrapper hook only from the VM whose identity we just verified.
            var vm_identity: Identity = undefined;
            if (gw_jvm_identify_image(vm_image, &vm_identity) == 0) return error.WrongVm;
            if (gw_jvm_original(image, bamboo.Wrappers.symbol_name, &vm_identity)) |swap|
                self.wrappers = bamboo.Wrappers.prepare(swap);
        }
        try self.resolveHooks(env, image, &identity);
    }

    fn resolveHooks(self: *Prepared, env: *Env, image: *Image, identity: *const Identity) PrepareError!void {
        const shape = self.runtime.shape.?;
        {
            const impl = gw_jvm_get_class(env, shape.implementation) orelse return error.Hooks;
            defer jni.gw_jvm_drop_local(env, impl);

            self.runtime.handle = gw_jvm_field(env, impl, "handle", "J") orelse return error.Hooks;
            self.runtime.version = gw_jvm_field(env, impl, "jniVersion", "I") orelse return error.Hooks;
            if (self.exchange != null) return;
            self.runtime.from = gw_jvm_field(env, impl, "fromClass", "Ljava/lang/Class;") orelse
                return error.Hooks;
            if (shape.has_loaded_field != 0) {
                self.runtime.loaded = gw_jvm_field(env, impl, "loaded", "Z") orelse return error.Hooks;
            }
        }

        const helper = self.runtime.helper.?;
        self.runtime.remember = gw_jvm_method(env, helper, "remember", "(JLjava/lang/Class;)V", 1) orelse return error.Helpers;
        self.runtime.forget = gw_jvm_method(env, helper, "forget", "(J)V", 1) orelse return error.Helpers;
        self.runtime.signature = gw_jvm_method(env, helper, "nativeSignature", "(Ljava/lang/String;J)Ljava/lang/String;", 1) orelse return error.Helpers;
        for (&self.runtime.hooks, &shape.hooks) |*hook, *recipe| {
            hook.original = gw_jvm_original(image, recipe.symbol, identity) orelse return error.Hooks;
            const owner = gw_jvm_pin_class(env, recipe.owner) orelse return error.Hooks;
            hook.owner = owner;
            _ = gw_jvm_method(env, owner, recipe.name, recipe.descriptor, @intFromEnum(recipe.receiver)) orelse
                return error.Hooks;
        }
    }
};

const Integrated = struct {
    image: *Image,
    exchange: bamboo.Exchange,
    wrappers: ?bamboo.Wrappers = null,

    fn remove(self: *Integrated) bool {
        if (self.wrappers) |wrappers| {
            if (!wrappers.remove()) return false;
            // A subsequent loader removal may need a retry.
            self.wrappers = null;
        }
        return self.exchange(&bamboo.table, null) == 0;
    }
};

const State = union(enum) {
    idle,
    integrated: Integrated,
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
    if (prepared.exchange) |exchange| {
        // A busy or incompatible dispatch slot must never fall through to
        // RegisterNatives. Exchange is atomic and leaves no partial install.
        if (exchange(null, &bamboo.table) != 0) {
            runtime = .{};
            return .hooks;
        }
        var active: Integrated = .{ .image = prepared.image.?, .exchange = exchange };
        if (prepared.wrappers) |wrappers| {
            if (!wrappers.install()) {
                const restored = active.remove();
                gw_jvm_log_restore(1, @intFromBool(restored));
                if (restored) {
                    runtime = .{};
                    return .rolled_back;
                }
                state = .{ .integrated = active };
                prepared = .{};
                return .retained;
            }
            active.wrappers = wrappers;
        }
        state = .{ .integrated = active };
        prepared = .{};
        gw_jvm_log_installed(profile);
        return .ready;
    }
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
        .integrated => |active| active.image,
        .live, .retained => |image| image,
    };

    const restored = switch (state) {
        .integrated => |*active| active.remove(),
        else => restoreOriginals(env),
    };
    gw_jvm_log_restore(0, @intFromBool(restored));
    if (!restored) {
        if (state != .integrated) state = .{ .retained = image };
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
