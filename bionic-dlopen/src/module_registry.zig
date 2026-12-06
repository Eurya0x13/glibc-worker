//! Host ownership of module generations, admission and execution borrows.
const std = @import("std");

const slot_count = 64;
const handle_tag = 0x474c;
const Generation = enum(u32) { none = 0, _ };
const SlotIndex = enum(u6) {
    _,

    fn index(self: SlotIndex) usize {
        return @intFromEnum(self);
    }
};

const Handle = struct {
    slot: SlotIndex,
    generation: Generation,

    const Bits = packed struct(u64) {
        slot: u8,
        generation: Generation,
        reserved: u8 = 0,
        tag: u16 = handle_tag,
    };

    fn isClaimed(raw: u64) bool {
        const bits: Bits = @bitCast(raw);
        // Keep every tagged slot on the Guest side, even a stale generation
        // or an id with nonzero reserved bits.
        return bits.tag == handle_tag and bits.slot != 0 and bits.slot <= slot_count;
    }

    fn decode(raw: u64) ?Handle {
        const bits: Bits = @bitCast(raw);
        if (!isClaimed(raw) or bits.reserved != 0 or bits.generation == .none) return null;
        return .{ .slot = @enumFromInt(bits.slot - 1), .generation = bits.generation };
    }

    fn encode(self: Handle) u64 {
        return @bitCast(Bits{ .slot = @as(u8, @intFromEnum(self.slot)) + 1, .generation = self.generation });
    }
};

const Lifetime = struct {
    word: std.atomic.Value(u64) = .init(0),

    const Packed = packed struct(u64) {
        borrowers: u31 = 0,
        admitted: bool = false,
        generation: Generation = .none,
    };
    const Access = enum { published, initializing };
    const admission_bit: u64 = @bitCast(Packed{ .admitted = true });

    fn snapshot(self: *const Lifetime) Packed {
        return @bitCast(self.word.load(.acquire));
    }

    fn beginGeneration(self: *Lifetime) ?Generation {
        const previous = self.snapshot();
        std.debug.assert(previous.borrowers == 0 and !previous.admitted);
        const next = std.math.add(u32, @intFromEnum(previous.generation), 1) catch return null;
        const generation: Generation = @enumFromInt(next);
        self.word.store(@bitCast(Packed{ .generation = generation }), .release);
        return generation;
    }

    fn borrow(self: *Lifetime, generation: Generation, access: Access) bool {
        var old = self.word.load(.monotonic);
        while (true) {
            var next: Packed = @bitCast(old);
            if (next.generation != generation or
                (!next.admitted and access == .published) or
                next.borrowers == std.math.maxInt(u31))
                return false;

            next.borrowers += 1;
            old = self.word.cmpxchgWeak(old, @bitCast(next), .acquire, .monotonic) orelse return true;
        }
    }

    fn release(self: *Lifetime) bool {
        // Each caller first consumes a corresponding scope or pin. The
        // decrement cannot flow into the admission bit or generation.
        const previous: Packed = @bitCast(self.word.fetchSub(1, .release));
        std.debug.assert(previous.borrowers != 0);
        return previous.borrowers == 1 and !previous.admitted;
    }

    fn publish(self: *Lifetime) void {
        _ = self.word.fetchOr(admission_bit, .release);
    }

    fn close(self: *Lifetime, can_wait: bool) bool {
        var old = self.word.load(.acquire);
        while (true) {
            var next: Packed = @bitCast(old);
            if (!can_wait and next.borrowers != 0) return false;

            next.admitted = false;
            old = self.word.cmpxchgWeak(old, @bitCast(next), .acq_rel, .acquire) orelse return true;
        }
    }
};

const ThreadLease = struct {
    generation: Generation = .none,
    scopes: u31 = 0,
    initializing: bool = false,

    fn beginInitialization(self: *ThreadLease, generation: Generation) void {
        std.debug.assert(self.generation == .none);
        self.* = .{ .generation = generation, .initializing = true };
    }

    fn takeInitialization(self: *ThreadLease, generation: Generation) bool {
        if (!self.initializing or self.generation != generation) return false;
        self.initializing = false;
        self.clearWhenEmpty();
        return true;
    }

    fn access(self: ThreadLease, generation: Generation) ?Lifetime.Access {
        if (self.generation == .none) return .published;
        if (self.generation != generation) return null;
        return if (self.initializing) .initializing else .published;
    }

    fn holdsScope(self: ThreadLease, generation: Generation) bool {
        return self.scopes != 0 and self.generation == generation;
    }

    fn clearWhenEmpty(self: *ThreadLease) void {
        if (self.scopes == 0 and !self.initializing) self.generation = .none;
    }

    fn leave(self: *ThreadLease, lifetime: *Lifetime) void {
        self.scopes -= 1;
        self.clearWhenEmpty();
        if (lifetime.release()) gw_loader_scope_drained();
    }
};

const LoaderState = enum(c_int) { stale = -1, loading = 1, live = 2, closing = 3 };
const CloseMode = enum { synchronous, queued, executing };
const Phase = union(enum) { free, loading, live, closing: CloseMode };
const Identity = struct { device: u64, inode: u64 };

const Slot = struct {
    lifetime: Lifetime = .{},
    phase: Phase = .free,
    pins: u31 = 0,
    image: Identity = undefined,
    // The caller sees only this prefix in the duplicate-image diagnostic.
    requested: [180]u8 = undefined,
    requested_len: u8 = 0,

    fn name(self: *const Slot) []const u8 {
        return self.requested[0..self.requested_len];
    }
};

const Registry = struct {
    slots: [slot_count]Slot = @splat(.{}),
    retire_cursor: usize = 0,
    quarantined: std.atomic.Value(bool) = .init(false),

    const Reservation = union(enum) {
        handle: Handle,
        duplicate: []const u8,
        unloading,
        exhausted,
    };

    fn get(self: *Registry, id: Handle) ?*Slot {
        const slot = &self.slots[id.slot.index()];
        if (slot.phase == .free or slot.lifetime.snapshot().generation != id.generation) return null;
        return slot;
    }

    fn reserve(self: *Registry, image: Identity, requested: []const u8) Reservation {
        for (&self.slots) |*slot| {
            if (slot.phase == .free or !std.meta.eql(slot.image, image)) continue;
            if (slot.phase == .closing and slot.phase.closing != .synchronous) return .unloading;
            return .{ .duplicate = slot.name() };
        }

        for (&self.slots, 0..) |*slot, index| {
            if (slot.phase != .free) continue;
            const generation = slot.lifetime.beginGeneration() orelse continue;
            const prefix = requested[0..@min(requested.len, slot.requested.len)];
            @memcpy(slot.requested[0..prefix.len], prefix);
            slot.requested_len = @intCast(prefix.len);
            slot.image = image;
            slot.phase = .loading;
            return .{ .handle = .{ .slot = @enumFromInt(index), .generation = generation } };
        }
        return .exhausted;
    }

    fn claimReadyClose(self: *Registry) ?Handle {
        for (0..slot_count) |offset| {
            const index = (self.retire_cursor + offset) % slot_count;
            const slot = &self.slots[index];
            if (slot.phase != .closing or slot.phase.closing != .queued) continue;
            const snapshot = slot.lifetime.snapshot();
            if (snapshot.borrowers != 0) continue;

            slot.phase = .{ .closing = .executing };
            self.retire_cursor = (index + 1) % slot_count;
            return .{ .slot = @enumFromInt(index), .generation = snapshot.generation };
        }
        return null;
    }
};

// Only the packed lifetime and quarantine flag are shared with lock-free
// scope admission. The C adapter serializes all other Registry access.
var registry: Registry = .{};
threadlocal var thread_leases: [slot_count]ThreadLease = @splat(.{});
extern fn gw_loader_scope_drained() void;

fn anyScopeHeld() bool {
    for (&thread_leases) |*lease| {
        if (lease.scopes != 0) return true;
    }
    return false;
}

fn isQuarantined() callconv(.c) c_int {
    return @intFromBool(registry.quarantined.load(.acquire));
}

fn quarantine() callconv(.c) void {
    registry.quarantined.store(true, .release);
}

fn scopeEnter(raw: u64) callconv(.c) c_int {
    const id = Handle.decode(raw) orelse return 0;
    const index = id.slot.index();
    const lease = &thread_leases[index];
    const access = lease.access(id.generation) orelse return 0;
    const lifetime = &registry.slots[index].lifetime;
    if (registry.quarantined.load(.acquire) or !lifetime.borrow(id.generation, access)) return 0;

    lease.generation = id.generation;
    lease.scopes += 1;
    if (registry.quarantined.load(.acquire)) {
        lease.leave(lifetime);
        return 0;
    }
    return 1;
}

fn scopeLeave(raw: u64) callconv(.c) c_int {
    const id = Handle.decode(raw) orelse return 0;
    const index = id.slot.index();
    const lease = &thread_leases[index];
    if (!lease.holdsScope(id.generation)) return 0;

    lease.leave(&registry.slots[index].lifetime);
    return 1;
}

const Diagnostic = extern struct { code: c_int, message: [512]u8 };
const ReservationError = enum(c_int) { duplicate = 4, capacity = 5, busy = 9 };

fn setError(output: ?*Diagnostic, code: ReservationError, prefix: []const u8, suffix: []const u8) void {
    const diagnostic = output orelse return;
    const length = prefix.len + suffix.len;
    diagnostic.code = @intFromEnum(code);
    @memcpy(diagnostic.message[0..prefix.len], prefix);
    @memcpy(diagnostic.message[prefix.len..length], suffix);
    diagnostic.message[length] = 0;
}

fn reserve(device: u64, inode: u64, requested: [*:0]const u8, diagnostic: ?*Diagnostic) callconv(.c) u64 {
    switch (registry.reserve(.{ .device = device, .inode = inode }, std.mem.span(requested))) {
        .handle => |id| return id.encode(),
        .duplicate => |name| setError(diagnostic, .duplicate, "Installed Guest image already owned by another load: ", name),
        .unloading => setError(diagnostic, .busy, "Guest image is still unloading", ""),
        .exhausted => setError(diagnostic, .capacity, "Guest library table exhausted", ""),
    }
    return 0;
}

fn ownsHandle(raw: u64) callconv(.c) c_int {
    return @intFromBool(Handle.isClaimed(raw));
}

fn hasSlots() callconv(.c) c_int {
    for (&registry.slots) |*slot| {
        if (slot.phase != .free) return 1;
    }
    return 0;
}

fn moduleState(raw: u64) callconv(.c) LoaderState {
    const id = Handle.decode(raw) orelse return .stale;
    const slot = registry.get(id) orelse return .stale;
    return switch (slot.phase) {
        .free => unreachable,
        .loading => .loading,
        .live => .live,
        .closing => .closing,
    };
}

fn pin(raw: u64) callconv(.c) c_int {
    const id = Handle.decode(raw) orelse return 0;
    const slot = registry.get(id) orelse return 0;
    if (!slot.lifetime.borrow(id.generation, .published)) return 0;

    slot.pins += 1;
    return 1;
}

fn unpin(raw: u64) callconv(.c) c_int {
    const id = Handle.decode(raw) orelse return 0;
    const slot = registry.get(id) orelse return 0;
    if (slot.pins == 0) return 0;

    slot.pins -= 1;
    return @intFromBool(slot.lifetime.release());
}

fn beginInitialization(raw: u64) callconv(.c) void {
    const id = Handle.decode(raw) orelse unreachable;
    thread_leases[id.slot.index()].beginInitialization(id.generation);
}

fn takeInitialization(raw: u64) callconv(.c) c_int {
    const id = Handle.decode(raw) orelse return 0;
    return @intFromBool(thread_leases[id.slot.index()].takeInitialization(id.generation));
}

fn hasBorrowers(raw: u64) callconv(.c) c_int {
    const id = Handle.decode(raw) orelse unreachable;
    const slot = registry.get(id) orelse unreachable;
    return @intFromBool(slot.lifetime.snapshot().borrowers != 0);
}

fn finishLoad(raw: u64, committed: c_int) callconv(.c) void {
    const id = Handle.decode(raw) orelse unreachable;
    const slot = registry.get(id) orelse unreachable;
    std.debug.assert(slot.phase == .loading and slot.lifetime.snapshot().borrowers == 0);

    if (committed != 0) {
        slot.phase = .live;
        slot.lifetime.publish();
    } else {
        slot.phase = .free;
    }
}

const CloseConflict = enum(c_int) { allowed = 0, held = 1, would_wait = 2 };

fn closeConflict(raw: u64) callconv(.c) CloseConflict {
    const id = Handle.decode(raw) orelse unreachable;
    const slot = registry.get(id) orelse unreachable;
    if (thread_leases[id.slot.index()].holdsScope(id.generation)) return .held;
    if (slot.lifetime.snapshot().borrowers != 0 and anyScopeHeld()) return .would_wait;
    return .allowed;
}

fn startClose(raw: u64, deferred: c_int) callconv(.c) c_int {
    const id = Handle.decode(raw) orelse unreachable;
    const slot = registry.get(id) orelse unreachable;
    std.debug.assert(slot.phase == .live);
    const mode: CloseMode = if (deferred != 0) .queued else .synchronous;
    if (!slot.lifetime.close(mode == .queued or !anyScopeHeld())) return 0;

    slot.phase = .{ .closing = mode };
    return 1;
}

fn claimClose(raw: u64) callconv(.c) c_int {
    const id = Handle.decode(raw) orelse return 0;
    const slot = registry.get(id) orelse return 0;
    if (slot.phase != .closing or slot.phase.closing != .queued) return 0;

    slot.phase = .{ .closing = .executing };
    return 1;
}

fn claimReadyClose() callconv(.c) u64 {
    const id = registry.claimReadyClose() orelse return 0;
    return id.encode();
}

fn finishClose(raw: u64, closed: c_int) callconv(.c) void {
    const id = Handle.decode(raw) orelse unreachable;
    const slot = registry.get(id) orelse unreachable;
    std.debug.assert(slot.phase == .closing and slot.lifetime.snapshot().borrowers == 0);

    if (closed != 0) {
        slot.phase = .free;
    } else {
        slot.phase = .live;
        slot.lifetime.publish();
    }
}

comptime {
    @export(&scopeEnter, .{ .name = "gw_dlopen_scope_enter" });
    @export(&scopeLeave, .{ .name = "gw_dlopen_scope_leave" });
    @export(&isQuarantined, .{ .name = "gw_dlopen_is_quarantined" });

    @export(&isQuarantined, .{ .name = "gw_module_is_quarantined", .visibility = .hidden });
    @export(&quarantine, .{ .name = "gw_module_quarantine", .visibility = .hidden });
    @export(&reserve, .{ .name = "gw_module_reserve", .visibility = .hidden });
    @export(&ownsHandle, .{ .name = "gw_module_owns_handle", .visibility = .hidden });
    @export(&hasSlots, .{ .name = "gw_module_has_slots", .visibility = .hidden });
    @export(&moduleState, .{ .name = "gw_module_state", .visibility = .hidden });
    @export(&pin, .{ .name = "gw_module_pin", .visibility = .hidden });
    @export(&unpin, .{ .name = "gw_module_unpin", .visibility = .hidden });
    @export(&beginInitialization, .{ .name = "gw_module_begin_initialization", .visibility = .hidden });
    @export(&takeInitialization, .{ .name = "gw_module_take_initialization", .visibility = .hidden });
    @export(&hasBorrowers, .{ .name = "gw_module_has_borrowers", .visibility = .hidden });
    @export(&finishLoad, .{ .name = "gw_module_finish_load", .visibility = .hidden });
    @export(&closeConflict, .{ .name = "gw_module_close_conflict", .visibility = .hidden });
    @export(&startClose, .{ .name = "gw_module_start_close", .visibility = .hidden });
    @export(&claimClose, .{ .name = "gw_module_claim_close", .visibility = .hidden });
    @export(&claimReadyClose, .{ .name = "gw_module_claim_ready_close", .visibility = .hidden });
    @export(&finishClose, .{ .name = "gw_module_finish_close", .visibility = .hidden });
}
