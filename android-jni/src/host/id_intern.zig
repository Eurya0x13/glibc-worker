//! Keep VM allocation and parameter parsing outside the shared handle lock.
const Plan = @import("jni_layout").Plan;
const Metadata = extern struct { class: ?*anyopaque = null, parameters: ?*anyopaque = null };
const Operations = extern struct {
    lookup: *const fn (*anyopaque, *anyopaque, c_int, *anyopaque, *u64) callconv(.c) ?*anyopaque,
    prepare: *const fn (*anyopaque, ?*const Plan, *anyopaque, *Metadata) callconv(.c) c_int,
    publish: *const fn (*anyopaque, *anyopaque, c_int, *anyopaque, u64, *const Metadata, *?*anyopaque) callconv(.c) c_int,
    discard: *const fn (*anyopaque, *Metadata) callconv(.c) void,
};

fn intern(env: *anyopaque, value: *anyopaque, kind: c_int, plan: ?*const Plan, class: *anyopaque, ops: *const Operations) callconv(.c) ?*anyopaque {
    var revision: u64 = undefined;
    if (ops.lookup(env, value, kind, class, &revision)) |token| return token;

    var metadata = Metadata{};
    var published = false;
    defer if (!published) ops.discard(env, &metadata);
    if (ops.prepare(env, plan, class, &metadata) == 0) return null;

    var token: ?*anyopaque = null;
    published = ops.publish(env, value, kind, class, revision, &metadata, &token) != 0;
    return token;
}

comptime {
    @export(&intern, .{ .name = "gw_id_intern", .visibility = .hidden });
}
