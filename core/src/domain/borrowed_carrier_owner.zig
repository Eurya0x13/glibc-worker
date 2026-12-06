//! GNU owner-side admission, reclamation and DTV snapshots.
const std = @import("std");
const builtin = @import("builtin");
const c = std.c;
const carrier_abi = @import("carrier_abi");
const Carrier = carrier_abi.Carrier;
const Operation = carrier_abi.Operation;

const InitTls = *const fn (usize, usize) callconv(.c) c_int;
const ModuleIds = std.ArrayList(usize);
const allocator = std.heap.c_allocator;

const Provider = struct {
    allocate: *const fn (*anyopaque, usize, *?*anyopaque, *?*anyopaque, *?*anyopaque) callconv(.c) c_int,
    bind: *const fn (usize, *anyopaque, c_int) callconv(.c) c_int,
    discard: *const fn (*anyopaque) callconv(.c) c_int,
    ticket: *const fn (*anyopaque) callconv(.c) u64,
    prepare: InitTls,
    enter: Operation,
    leave: Operation,
    finish: Operation,
    detach: ?Operation,
    reap: Operation,
    self: *const fn () callconv(.c) usize,
    errno_slot: *const fn () callconv(.c) ?*c_int,

    fn resolve() error{MissingSymbol}!Provider {
        return .{
            .allocate = try require(@FieldType(Provider, "allocate"), "__gw_domain_alloc"),
            .bind = try require(@FieldType(Provider, "bind"), "__gw_trial_register"),
            .discard = try require(@FieldType(Provider, "discard"), "__gw_trial_discard"),
            .ticket = try require(@FieldType(Provider, "ticket"), "__gw_trial_ticket"),
            .prepare = try require(InitTls, "__gw_trial_tls_prepare"),
            .enter = try require(Operation, "__gw_trial_enter"),
            .leave = try require(Operation, "__gw_trial_leave"),
            .finish = try require(Operation, "__gw_trial_finish"),
            .detach = lookup(Operation, "__gw_trial_detach"),
            .reap = try require(Operation, "__gw_trial_reap"),
            .self = try require(@FieldType(Provider, "self"), "pthread_self"),
            .errno_slot = try require(@FieldType(Provider, "errno_slot"), "__errno_location"),
        };
    }

    fn draft(self: Provider) Carrier {
        return .{
            .errno_offset = @intFromPtr(self.errno_slot()) -% ownerThreadPointer(),
            .enter = self.enter,
            .leave = self.leave,
            .finish = self.finish,
            .detach = self.detach,
            .reap = self.reap,
            .self = self.self,
            .errno_slot = self.errno_slot,
        };
    }
};

fn code(value: c.E) c_int {
    return @intFromEnum(value);
}

fn lookup(comptime T: type, symbol: [:0]const u8) ?T {
    // RTLD_DEFAULT is the null lookup handle in GNU libc.
    return @ptrCast(@alignCast(c.dlsym(null, symbol)));
}

fn require(comptime T: type, symbol: [:0]const u8) error{MissingSymbol}!T {
    return lookup(T, symbol) orelse error.MissingSymbol;
}

fn ownerThreadPointer() usize {
    return switch (builtin.cpu.arch) {
        .aarch64 => asm volatile ("mrs %[value], tpidr_el0"
            : [value] "=r" (-> usize),
        ),
        .x86_64 => asm volatile ("movq %%fs:0, %[value]"
            : [value] "=r" (-> usize),
        ),
        else => @compileError("Unsupported GNU owner architecture"),
    };
}

// A rejected admission leaves the caller's lease alone. An uncertain
// admission publishes exactly the resources that still require retention.
const Admission = union(enum) {
    ready: Carrier,
    rejected: c_int,
    retained: Carrier,

    fn cancel(lease: Carrier, failure: c_int) Admission {
        var mapping = lease;
        mapping.token = null;
        if (unmap(mapping.storage.?, mapping.size) != 0) return .{ .retained = mapping };
        return .{ .rejected = failure };
    }

    fn publish(self: Admission, out: *Carrier) c_int {
        switch (self) {
            .ready => |lease| {
                out.* = lease;
                return 0;
            },
            .retained => |lease| {
                out.* = lease;
                return code(.OWNERDEAD);
            },
            .rejected => |failure| return failure,
        }
    }
};

extern "c" fn munmap(address: *const anyopaque, bytes: usize) c_int;

fn unmap(address: *const anyopaque, bytes: usize) c_int {
    return code(c.errno(munmap(address, bytes)));
}

fn prepareModules(prepare: InitTls, physical: usize, modules: []const usize) c_int {
    for (modules) |module| {
        const failure = prepare(physical, module);
        if (failure != 0) return failure;
    }
    return 0;
}

fn beginAdmission(provider: Provider, physical: usize, tid: c_int, modules: []const usize, stack_size: usize) Admission {
    var lease = provider.draft();
    const storage = c.mmap(null, stack_size, .{ .READ = true, .WRITE = true }, .{ .TYPE = .PRIVATE, .ANONYMOUS = true }, -1, 0);
    if (storage == c.MAP_FAILED) return .{ .rejected = code(c.errno(@as(c_int, -1))) };
    lease.storage = storage;
    lease.size = stack_size;

    var tp: ?*anyopaque = null;
    var top: ?*anyopaque = null;
    const allocated = provider.allocate(storage, stack_size, &lease.token, &tp, &top);
    if (allocated != 0) return Admission.cancel(lease, allocated);
    lease.tp = @intFromPtr(tp);
    const token = lease.token orelse return .{ .retained = lease };

    const bound = provider.bind(physical, token, tid);
    if (bound != 0) {
        if (provider.discard(token) != 0) return .{ .retained = lease };
        return Admission.cancel(lease, bound);
    }

    lease.ticket = provider.ticket(token);
    const prepared = prepareModules(provider.prepare, physical, modules);
    return if (prepared == 0 and lease.ticket != 0 and lease.tp != physical)
        .{ .ready = lease }
    else
        .{ .retained = lease };
}

fn admit(carrier: ?*Carrier, physical: usize, tid: c_int, ids: ?[*]const usize, count: usize, stack_size: usize) callconv(.c) c_int {
    const out = carrier orelse return code(.INVAL);
    if (physical == 0 or tid <= 0 or (count != 0 and ids == null) or stack_size < 65536)
        return code(.INVAL);
    if (out.storage != null) return code(.BUSY);

    const modules = if (ids) |p| p[0..count] else &.{};
    if (std.mem.indexOfScalar(usize, modules, 0) != null) return code(.INVAL);
    const provider = Provider.resolve() catch return code(.NOSYS);
    return beginAdmission(provider, physical, tid, modules, stack_size).publish(out);
}

fn release(carrier: ?*Carrier) callconv(.c) c_int {
    const lease = carrier orelse return code(.INVAL);
    const storage = lease.storage orelse return code(.SRCH);
    if (lease.token) |token| {
        const reap = lease.reap orelse return code(.OWNERDEAD);
        if (lease.ticket == 0) return code(.OWNERDEAD);
        const failure = reap(token, lease.ticket);
        if (failure != 0) return failure;

        // A retry after an unmap failure skips the completed provider reap.
        lease.token = null;
    }

    const failure = unmap(storage, lease.size);
    if (failure == 0) lease.* = .{};
    return failure;
}

const Snapshot = extern struct {
    ids: ?[*]usize = null,
    count: usize = 0,
    capacity: usize = 0,
    prepare: ?InitTls = null,
    check: ?InitTls = null,

    fn modules(self: Snapshot) []const usize {
        return if (self.ids) |ids| ids[0..self.count] else &.{};
    }

    fn list(self: Snapshot) ModuleIds {
        var ids = if (self.ids) |memory| ModuleIds.fromOwnedSlice(memory[0..self.capacity]) else ModuleIds.empty;
        ids.clearRetainingCapacity();
        return ids;
    }
};

// The GNU iterator's size describes which extensions follow the base header.
const GnuPhdrInfo = extern struct {
    base: c.dl_phdr_info,
    adds: c_ulonglong,
    subs: c_ulonglong,
    tls_modid: usize,
    tls_data: ?*anyopaque,
};

fn collectModule(info: *c.dl_phdr_info, size: usize, arg: ?*anyopaque) callconv(.c) c_int {
    if (size < @offsetOf(GnuPhdrInfo, "tls_data")) return 0;
    const gnu: *const GnuPhdrInfo = @ptrCast(info);
    if (gnu.tls_modid == 0) return 0;

    const ids: *ModuleIds = @ptrCast(@alignCast(arg.?));
    ids.append(allocator, gnu.tls_modid) catch return code(.NOMEM);
    return 0;
}

fn collect(snapshot: *Snapshot) callconv(.c) c_int {
    snapshot.count = 0;
    snapshot.prepare = lookup(InitTls, "__gw_trial_tls_prepare");
    snapshot.check = lookup(InitTls, "__gw_trial_tls_check");
    if (snapshot.prepare == null) return code(.NOSYS);

    // Iterate under the loader lock, then use the snapshot outside that lock.
    var ids = snapshot.list();
    const failure = c.dl_iterate_phdr(collectModule, &ids);
    snapshot.ids = if (ids.capacity != 0) ids.items.ptr else null;
    snapshot.count = ids.items.len;
    snapshot.capacity = ids.capacity;
    return failure;
}

fn apply(snapshot: *const Snapshot, carrier: ?*const Carrier, physical: usize, initialized: c_int) callconv(.c) c_int {
    const lease = carrier orelse return code(.INVAL);
    if (lease.token == null or lease.ticket == 0 or physical == 0) return code(.INVAL);

    const modules = snapshot.modules();
    if (modules.len == 0) return 0;
    // A generation witness applies only after all slots of this lease have
    // already been prepared once.
    if (initialized != 0) {
        if (snapshot.check) |check| {
            if (check(physical, modules[0]) == 0) return 0;
        }
    }
    const prepare = snapshot.prepare orelse return code(.INVAL);
    return prepareModules(prepare, physical, modules);
}

fn dispose(snapshot: *Snapshot) callconv(.c) void {
    var ids = snapshot.list();
    ids.deinit(allocator);
    snapshot.* = .{};
}

fn refresh(carrier: ?*const Carrier, physical: usize) callconv(.c) c_int {
    var snapshot: Snapshot = .{};
    defer dispose(&snapshot);
    const failure = collect(&snapshot);
    return if (failure != 0) failure else apply(&snapshot, carrier, physical, 0);
}

comptime {
    if (@sizeOf(Snapshot) != 40 or @offsetOf(Snapshot, "prepare") != 24 or
        @offsetOf(GnuPhdrInfo, "tls_modid") != 48)
        @compileError("GNU TLS snapshot C ABI");
    @export(&admit, .{ .name = "gw_borrowed_carrier_admit" });
    @export(&release, .{ .name = "gw_borrowed_carrier_release" });
    @export(&collect, .{ .name = "gw_borrowed_tls_collect" });
    @export(&apply, .{ .name = "gw_borrowed_tls_apply" });
    @export(&dispose, .{ .name = "gw_borrowed_tls_dispose" });
    @export(&refresh, .{ .name = "gw_borrowed_carrier_refresh" });
}
