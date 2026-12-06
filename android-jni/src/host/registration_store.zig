//! Change registration ownership only while the caller holds the store lock.
//! A removal claim keeps the weak reference alive for unlocked VM operations.
const Store = opaque {};
const State = enum(c_int) { fresh, live, updating, removing };
const Record = extern struct { owner: u64, weak: *anyopaque, state: State };
const Same = *const fn (*anyopaque, *anyopaque, *anyopaque) callconv(.c) c_int;

extern fn gw_slot_get(?*Store, u64) ?*anyopaque;
extern fn gw_slot_insert(?*Store, c_int, c_int, *u64) ?*anyopaque;
extern fn gw_slot_index_insert(?*Store, u64, c_int, usize) c_int;
extern fn gw_slot_index_at(?*Store, usize) u64;
extern fn gw_slot_erase(?*Store, u64) c_int;

fn lookup(store: ?*Store, token: u64) ?*Record {
    return @ptrCast(@alignCast(gw_slot_get(store, token)));
}

fn find(store: ?*Store, env: *anyopaque, class: *anyopaque, same: Same) callconv(.c) u64 {
    var position: usize = 0;
    while (true) : (position += 1) {
        const token = gw_slot_index_at(store, position);
        const record = lookup(store, token) orelse return 0;
        if (same(env, record.weak, class) != 0) return token;
    }
}

fn insert(store: ?*Store, owner: u64, weak: *anyopaque, removing: c_int) callconv(.c) u64 {
    var token: u64 = 0;
    const record: *Record = @ptrCast(@alignCast(gw_slot_insert(store, -1, 0, &token) orelse return 0));
    if (gw_slot_index_insert(store, token, 0, owner) == 0) {
        _ = gw_slot_erase(store, token);
        return 0;
    }

    record.* = .{ .owner = owner, .weak = weak, .state = if (removing != 0) .removing else .fresh };
    return token;
}

fn update(record: *Record, owner: u64) callconv(.c) c_int {
    if (record.owner != owner or record.state != .live) return 0;
    record.state = .updating;
    return 1;
}

fn claim(record: *Record) callconv(.c) c_int {
    if (record.state != .live) return 0;
    record.state = .removing;
    return 1;
}

fn erase(store: ?*Store, token: u64, record: *Record) *anyopaque {
    const weak = record.weak;
    _ = gw_slot_erase(store, token);
    return weak;
}

fn publish(store: ?*Store, token: u64, reached_vm: c_int) callconv(.c) ?*anyopaque {
    const record = lookup(store, token) orelse return null;
    if (record.state == .fresh and reached_vm == 0) return erase(store, token, record);
    record.state = .live;
    return null;
}

fn finish(store: ?*Store, token: u64, safe: c_int) callconv(.c) ?*anyopaque {
    const record = lookup(store, token) orelse return null;
    if (safe != 0 or record.owner == 0) return erase(store, token, record);
    return null;
}

const UnbindOps = extern struct {
    promote: *const fn (*anyopaque, *anyopaque) callconv(.c) ?*anyopaque,
    pending: *const fn (*anyopaque) callconv(.c) c_int,
    unbind: *const fn (*anyopaque, *anyopaque) callconv(.c) c_int,
    drop_local: *const fn (*anyopaque, *anyopaque) callconv(.c) void,
    finish: *const fn (u64, c_int) callconv(.c) ?*anyopaque,
    drop_weak: *const fn (*anyopaque, *anyopaque) callconv(.c) void,
};

fn unbind(env: *anyopaque, token: u64, weak: *anyopaque, strong: ?*anyopaque, ops: *const UnbindOps) callconv(.c) c_int {
    const class = strong orelse ops.promote(env, weak);
    const success = ops.pending(env) == 0 and
        (if (class) |cls| ops.unbind(env, cls) == 0 else true);
    if (strong == null) {
        if (class) |cls| ops.drop_local(env, cls);
    }

    const safe = success and ops.pending(env) == 0;
    if (ops.finish(token, @intFromBool(safe))) |reference| ops.drop_weak(env, reference);
    return if (safe) 0 else -1;
}

const max_methods = @import("jni_layout").max_registration;
const Origin = extern struct { module: u64, serial: u64, retention: c_int };
const Method = extern struct { name: ?*anyopaque, signature: ?*anyopaque, entry: ?*anyopaque };
const Batch = extern struct {
    origins: ?[*]Origin = null,
    methods: ?[*]Method = null,
    bindings: ?[*]?*anyopaque = null,
};

fn allocateBatch(count: c_int, alloc: *const fn (usize, usize) callconv(.c) ?*anyopaque, batch: *Batch) callconv(.c) c_int {
    batch.* = .{};
    if (count < 0 or count > max_methods) return 2;
    if (count == 0) return 0;

    const length: usize = @intCast(count);
    const element_size = @sizeOf(Origin) + @sizeOf(Method) + @sizeOf(?*anyopaque);
    const memory: [*]u8 = @ptrCast(alloc(length, element_size) orelse return 1);
    const methods = memory + @sizeOf(Origin) * length;
    const bindings = methods + @sizeOf(Method) * length;
    batch.* = .{
        .origins = @ptrCast(@alignCast(memory)),
        .methods = @ptrCast(@alignCast(methods)),
        .bindings = @ptrCast(@alignCast(bindings)),
    };
    return 0;
}

comptime {
    if (@sizeOf(Origin) != 24 or @sizeOf(Method) != 24 or @sizeOf(?*anyopaque) != 8)
        @compileError("JNI registration workspace ABI");
    @export(&allocateBatch, .{ .name = "gw_registration_batch_allocate", .visibility = .hidden });
    @export(&find, .{ .name = "gw_registration_find", .visibility = .hidden });
    @export(&insert, .{ .name = "gw_registration_insert", .visibility = .hidden });
    @export(&update, .{ .name = "gw_registration_update", .visibility = .hidden });
    @export(&claim, .{ .name = "gw_registration_claim", .visibility = .hidden });
    @export(&publish, .{ .name = "gw_registration_publish", .visibility = .hidden });
    @export(&finish, .{ .name = "gw_registration_finish", .visibility = .hidden });
    @export(&unbind, .{ .name = "gw_registration_unbind", .visibility = .hidden });
}
