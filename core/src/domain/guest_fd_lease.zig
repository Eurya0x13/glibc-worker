//! Own descriptor leases for one executing carrier. The libc adapters choose
//! the carrier's head and mask signals while changing its list.
const Target = opaque {};

const Lease = extern struct {
    target: ?*Target,
    next: ?*Lease,
    scope: ?*const anyopaque,
    retire: ?*const fn (*Lease) callconv(.c) void,
    storage: ?[*]u8,
    size: usize,
    stack: usize,
    fd: c_int,
    subscribed: c_int,
};

const Ops = extern struct {
    allocate: *const fn (usize, *[*]u8) callconv(.c) c_int,
    unmap: *const fn ([*]u8, usize) callconv(.c) void,
    duplicate: *const fn (c_int) callconv(.c) c_int,
    scope: *const fn () callconv(.c) ?*const anyopaque,
    disarm: *const fn (?*Target) callconv(.c) void,
    close_owned: *const fn (*Lease) callconv(.c) void,
};

// A standalone 64-byte lease already costs at least one Linux page.
// Request the full 4 KiB explicitly, leaving the shared C layout intact.
const allocation_size = 4096;
const inline_capacity = allocation_size - @sizeOf(Lease);

fn inlineStorage(loan: *Lease) [*]u8 {
    const base: [*]u8 = @ptrCast(loan);
    return base + @sizeOf(Lease);
}

fn create(head: *?*Lease, out: *?*Lease, target: ?*Target, fd: c_int, stack: usize, ops: *const Ops) callconv(.c) c_int {
    var memory: [*]u8 = undefined;
    const status = ops.allocate(allocation_size, &memory);
    if (status != 0) return status;

    const copy = if (fd >= 0) ops.duplicate(fd) else -1;
    if (fd >= 0 and copy < 0) {
        ops.unmap(memory, allocation_size);
        return copy;
    }

    const loan: *Lease = @ptrCast(@alignCast(memory));
    loan.* = .{
        .target = target,
        .next = head.*,
        .scope = ops.scope(),
        .retire = null,
        .storage = null,
        .size = 0,
        .stack = stack,
        .fd = copy,
        .subscribed = 0,
    };
    head.* = loan;
    out.* = loan;
    return if (fd < 0) 0 else copy;
}

fn grow(loan: *Lease, size: usize, ops: *const Ops) callconv(.c) ?[*]u8 {
    if (size <= loan.size) return loan.storage;
    if (size <= inline_capacity) {
        loan.storage = inlineStorage(loan);
        loan.size = size;
        return loan.storage;
    }

    var memory: [*]u8 = undefined;
    if (ops.allocate(size, &memory) != 0) return null;
    if (loan.storage) |previous| {
        const initialized = previous[0..loan.size];
        @memcpy(memory[0..initialized.len], initialized);
        if (previous != inlineStorage(loan)) ops.unmap(previous, initialized.len);
    }
    loan.storage = memory;
    loan.size = size;
    return memory;
}

const Rule = union(enum) {
    exact: *Lease,
    scope: ?*const anyopaque,
    target: ?*const Target,
    unwind: struct { scope: ?*const anyopaque, destination: usize, top: usize },
    context: struct { scope: ?*const anyopaque, destination: usize, low: usize, size: usize },

    fn matches(self: Rule, loan: *const Lease) bool {
        return switch (self) {
            .exact => |expected| loan == expected,
            .scope => |scope| loan.scope == scope,
            .target => |target| loan.target == target,
            // Measure both addresses relative to the pthread stack top.
            // This also covers an alternate signal stack above that top.
            // https://github.com/bminor/glibc/blob/master/nptl/pthread_cleanup_upto.c
            .unwind => |jump| loan.scope == jump.scope and loan.stack -% jump.top < jump.destination -% jump.top,
            .context => |jump| loan.scope == jump.scope and loan.stack -% jump.low < jump.size and loan.stack < jump.destination,
        };
    }
};

fn reclaim(head: *?*Lease, rule: Rule, ops: *const Ops) void {
    var link = head;
    while (link.*) |loan| {
        if (!rule.matches(loan)) {
            link = &loan.next;
            continue;
        }

        // Callbacks may inspect the carrier's list. Publish the unlink first
        // and keep the lease alive through its last descriptor callback.
        link.* = loan.next;
        if (loan.subscribed != 0) ops.disarm(loan.target);
        if (loan.fd >= 0) ops.close_owned(loan);
        if (loan.retire) |retire| retire(loan);
        if (loan.storage) |memory| {
            if (memory != inlineStorage(loan)) ops.unmap(memory, loan.size);
        }
        ops.unmap(@ptrCast(loan), allocation_size);
        if (rule == .exact) break;
    }
}

fn detach(head: *?*Lease, out: *?*Lease, ops: *const Ops) callconv(.c) void {
    const loan = out.* orelse return;
    reclaim(head, .{ .exact = loan }, ops);
    out.* = null;
}

const Selection = enum(c_int) { unwind, context, scope, target };

fn cReclaim(head: *?*Lease, selection: Selection, scope_or_target: ?*const anyopaque, destination: usize, origin: usize, size: usize, ops: *const Ops) callconv(.c) void {
    const rule: Rule = switch (selection) {
        .unwind => .{ .unwind = .{ .scope = scope_or_target, .destination = destination, .top = origin } },
        .context => .{ .context = .{ .scope = scope_or_target, .destination = destination, .low = origin, .size = size } },
        .scope => .{ .scope = scope_or_target },
        .target => .{ .target = @ptrCast(scope_or_target) },
    };
    reclaim(head, rule, ops);
}

comptime {
    if (@sizeOf(Lease) != 64 or @offsetOf(Lease, "scope") != 16 or
        @offsetOf(Lease, "storage") != 32 or @offsetOf(Lease, "stack") != 48 or
        @offsetOf(Lease, "fd") != 56)
        @compileError("descriptor lease C ABI");
    @export(&create, .{ .name = "gw_fd_lease_create", .visibility = .hidden });
    @export(&grow, .{ .name = "gw_fd_lease_grow", .visibility = .hidden });
    @export(&detach, .{ .name = "gw_fd_lease_detach", .visibility = .hidden });
    @export(&cReclaim, .{ .name = "gw_fd_lease_reclaim", .visibility = .hidden });
}
