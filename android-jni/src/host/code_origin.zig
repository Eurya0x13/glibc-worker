//! Retain the registration owner and any independently loaded code providers.
pub const Retention = enum(c_int) { unknown, dependency, independent, _ };
pub const Origin = extern struct {
    serial: u64,
    module: u64,
    retention: Retention,
};

const Refusal = enum(c_int) { no_owner, provider_retiring };
const Ops = extern struct {
    discover: *const fn (*anyopaque, usize, *Origin) callconv(.c) c_int,
    enter: *const fn (u64) callconv(.c) c_int,
    leave: *const fn (u64) callconv(.c) c_int,
    publish: *const fn (*anyopaque, u64) callconv(.c) c_int,
    refuse: *const fn (*anyopaque, Refusal) callconv(.c) c_int,
};

fn resolveOwner(context: *anyopaque, active: u64, origins: []Origin, discover: @FieldType(Ops, "discover")) ?u64 {
    var owner = active;
    for (origins, 0..) |*origin, index| {
        if (discover(context, index, origin) == 0) return null;
        switch (origin.retention) {
            .dependency => {},
            .independent => if (origin.module == 0) return null,
            else => return null,
        }

        if (active == 0) {
            if (owner != 0 and owner != origin.module) return null;
            owner = origin.module;
        }
        if (origin.module == owner) origin.retention = .dependency;
    }
    return if (owner != 0) owner else null;
}

const ProviderScopes = struct {
    origins: []const Origin,
    entered: usize = 0,

    fn acquire(self: *ProviderScopes, ops: *const Ops) bool {
        while (self.entered < self.origins.len) : (self.entered += 1) {
            const origin = self.origins[self.entered];
            if (origin.retention == .independent and ops.enter(origin.module) == 0) return false;
        }
        return true;
    }

    fn release(self: ProviderScopes, ops: *const Ops) void {
        var held = self.entered;
        while (held != 0) {
            held -= 1;
            const origin = self.origins[held];
            if (origin.retention == .independent) _ = ops.leave(origin.module);
        }
    }
};

fn register(context: *anyopaque, active: u64, entries: [*]Origin, count: usize, ops: *const Ops) callconv(.c) c_int {
    const origins = entries[0..count];
    const owner = resolveOwner(context, active, origins, ops.discover) orelse return ops.refuse(context, .no_owner);
    if (ops.enter(owner) == 0) return ops.refuse(context, .no_owner);
    defer _ = ops.leave(owner);

    var providers: ProviderScopes = .{ .origins = origins };
    defer providers.release(ops);
    if (!providers.acquire(ops)) return ops.refuse(context, .provider_retiring);
    return ops.publish(context, owner);
}

comptime {
    @export(&register, .{ .name = "gw_registration_with_code_scopes", .visibility = .hidden });
}
