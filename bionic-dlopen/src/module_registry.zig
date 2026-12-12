//! Host ownership of module generations, admission and per-thread execution scopes.
const std = @import("std");
const linux = std.os.linux;

const slot_count = 64;
const static_thread_nodes = 128;
const handle_tag = 0x474c;
const Generation = enum(u32) { none = 0, _ };
const SlotIndex = enum(u6) {
    _,

    fn index(self: SlotIndex) usize {
        return @intFromEnum(self);
    }
};

const membarrier_cmd_query: usize = 0;
const membarrier_cmd_private_expedited: usize = 1 << 3;
const membarrier_cmd_register_private_expedited: usize = 1 << 4;

const MembarrierState = enum(u8) { unknown = 0, unsupported = 1, ready = 2 };
var membarrier_state: std.atomic.Value(u8) = .init(@intFromEnum(MembarrierState.unknown));

inline fn compilerBarrier() void {
    asm volatile ("" ::: .{ .memory = true });
}

noinline fn initMembarrier() bool {
    @branchHint(.cold);
    const query = linux.syscall2(.membarrier, membarrier_cmd_query, 0);
    if (@as(isize, @bitCast(query)) >= 0 and (query & membarrier_cmd_private_expedited) != 0) {
        const reg = linux.syscall2(.membarrier, membarrier_cmd_register_private_expedited, 0);
        if (@as(isize, @bitCast(reg)) == 0) {
            membarrier_state.store(@intFromEnum(MembarrierState.ready), .release);
            return true;
        }
    }
    membarrier_state.store(@intFromEnum(MembarrierState.unsupported), .release);
    return false;
}

inline fn membarrierReady() bool {
    const state: MembarrierState = @enumFromInt(membarrier_state.load(.monotonic));
    if (state == .ready) return true;
    if (state == .unsupported) return false;
    return initMembarrier();
}

fn expeditedBarrier() void {
    if (membarrierReady()) {
        _ = linux.syscall2(.membarrier, membarrier_cmd_private_expedited, 0);
    } else {
        // Without membarrier, readers use seq_cst stores/loads on their private
        // lease slots and writers use seq_cst on slot.state.
        _ = membarrier_state.fetchOr(0, .seq_cst);
    }
}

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

const SlotState = packed struct(u64) {
    generation: Generation = .none,
    admitted: bool = false,
    closing: bool = false,
    padding: u30 = 0,

    inline fn permits(self: SlotState, generation: Generation, initializing: bool) bool {
        // The common LIVE state is a single word comparison. Before
        // publication only the thread running the load callback may enter.
        const live = SlotState{ .generation = generation, .admitted = true };
        if (@as(u64, @bitCast(self)) == @as(u64, @bitCast(live))) return true;
        return initializing and self.generation == generation;
    }
};

const Lifetime = struct {
    word: std.atomic.Value(u64) align(64) = .init(0),

    fn snapshot(self: *const Lifetime) SlotState {
        return @bitCast(self.word.load(.acquire));
    }

    fn snapshotFast(self: *const Lifetime) SlotState {
        return @bitCast(self.word.load(.monotonic));
    }

    fn beginGeneration(self: *Lifetime) ?Generation {
        const previous = self.snapshot();
        std.debug.assert(!previous.admitted and !previous.closing);
        const next = std.math.add(u32, @intFromEnum(previous.generation), 1) catch return null;
        const generation: Generation = @enumFromInt(next);
        self.word.store(@bitCast(SlotState{ .generation = generation }), .release);
        return generation;
    }

    fn publish(self: *Lifetime) void {
        var cur = self.snapshot();
        cur.admitted = true;
        cur.closing = false;
        self.word.store(@bitCast(cur), .release);
    }

    fn beginClose(self: *Lifetime) Generation {
        var cur = self.snapshot();
        cur.admitted = false;
        cur.closing = true;
        self.word.store(@bitCast(cur), .seq_cst);
        return cur.generation;
    }

    fn reopen(self: *Lifetime) void {
        var cur = self.snapshot();
        cur.admitted = true;
        cur.closing = false;
        self.word.store(@bitCast(cur), .release);
    }

    fn clearClosing(self: *Lifetime) void {
        var cur = self.snapshot();
        cur.admitted = false;
        cur.closing = false;
        self.word.store(@bitCast(cur), .release);
    }
};

const LeaseBits = packed struct(u64) {
    generation: Generation = .none,
    scopes: u31 = 0,
    initializing: bool = false,

    fn holdsScope(self: LeaseBits, generation: Generation) bool {
        return self.scopes != 0 and self.generation == generation;
    }

    fn clearWhenEmpty(self: *LeaseBits) void {
        if (self.scopes == 0 and !self.initializing) self.generation = .none;
    }
};

const ThreadNode = struct {
    in_use: std.atomic.Value(bool) align(64) = .init(false),
    next: std.atomic.Value(?*ThreadNode) = .init(null),
    leases: [slot_count]std.atomic.Value(u64) = @splat(.init(0)),

    fn loadLease(self: *const ThreadNode, index: usize) LeaseBits {
        return @bitCast(self.leases[index].load(.monotonic));
    }

    fn loadLeaseAcquire(self: *const ThreadNode, index: usize) LeaseBits {
        return @bitCast(self.leases[index].load(.acquire));
    }

    fn storeLease(self: *ThreadNode, index: usize, bits: LeaseBits, comptime order: std.builtin.AtomicOrder) void {
        self.leases[index].store(@bitCast(bits), order);
    }
};

var thread_pool: [static_thread_nodes]ThreadNode = @splat(.{});
var thread_high_water: std.atomic.Value(usize) = .init(0);
var thread_overflow: std.atomic.Value(?*ThreadNode) = .init(null);
threadlocal var current_thread_node: ?*ThreadNode = null;

extern fn gw_loader_scope_drained() void;
extern fn gw_loader_register_thread_cleanup(*anyopaque) void;
extern fn gw_loader_alloc_thread_node(usize, usize) ?*anyopaque;

fn raiseHighWater(needed: usize) void {
    var cur = thread_high_water.load(.monotonic);
    while (cur < needed) {
        cur = thread_high_water.cmpxchgWeak(cur, needed, .seq_cst, .monotonic) orelse break;
    }
}

fn acquireThreadNode() ?*ThreadNode {
    _ = membarrierReady();
    for (&thread_pool, 0..) |*node, i| {
        if (!node.in_use.load(.monotonic) and
            node.in_use.cmpxchgStrong(false, true, .seq_cst, .monotonic) == null)
        {
            raiseHighWater(i + 1);
            current_thread_node = node;
            gw_loader_register_thread_cleanup(node);
            return node;
        }
    }

    var cursor = thread_overflow.load(.acquire);
    while (cursor) |node| : (cursor = node.next.load(.acquire)) {
        if (!node.in_use.load(.monotonic) and
            node.in_use.cmpxchgStrong(false, true, .seq_cst, .monotonic) == null)
        {
            current_thread_node = node;
            gw_loader_register_thread_cleanup(node);
            return node;
        }
    }

    const raw = gw_loader_alloc_thread_node(@alignOf(ThreadNode), @sizeOf(ThreadNode)) orelse return null;
    const node: *ThreadNode = @ptrCast(@alignCast(raw));
    node.in_use.store(true, .monotonic);
    var head = thread_overflow.load(.acquire);
    while (true) {
        node.next.store(head, .monotonic);
        head = thread_overflow.cmpxchgWeak(head, node, .seq_cst, .acquire) orelse break;
    }
    current_thread_node = node;
    gw_loader_register_thread_cleanup(node);
    return node;
}

inline fn getThreadNode() ?*ThreadNode {
    return current_thread_node orelse acquireThreadNode();
}

fn releaseThread(raw: *anyopaque) callconv(.c) void {
    const node: *ThreadNode = @ptrCast(@alignCast(raw));
    for (&node.leases) |*lease| {
        lease.store(0, .monotonic);
    }
    if (current_thread_node == node) {
        current_thread_node = null;
    }
    node.in_use.store(false, .release);
}

fn hasScopeBorrowers(index: usize, generation: Generation) bool {
    const count = thread_high_water.load(.acquire);
    for (thread_pool[0..count]) |*node| {
        if (!node.in_use.load(.acquire)) continue;
        if (node.loadLeaseAcquire(index).holdsScope(generation)) return true;
    }
    var cursor = thread_overflow.load(.acquire);
    while (cursor) |node| : (cursor = node.next.load(.acquire)) {
        if (!node.in_use.load(.acquire)) continue;
        if (node.loadLeaseAcquire(index).holdsScope(generation)) return true;
    }
    return false;
}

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

    fn hasAnyBorrowers(self: *const Slot, index: usize, generation: Generation) bool {
        return self.pins != 0 or hasScopeBorrowers(index, generation);
    }
};

const Registry = struct {
    slots: [slot_count]Slot = @splat(.{}),
    retire_cursor: usize = 0,
    quarantined: std.atomic.Value(bool) align(64) = .init(false),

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
        var synchronized = false;
        for (0..slot_count) |offset| {
            const index = (self.retire_cursor + offset) % slot_count;
            const slot = &self.slots[index];
            if (slot.phase != .closing or slot.phase.closing != .queued) continue;
            if (!synchronized) {
                expeditedBarrier();
                synchronized = true;
            }
            const snapshot = slot.lifetime.snapshot();
            if (slot.hasAnyBorrowers(index, snapshot.generation)) continue;

            slot.phase = .{ .closing = .executing };
            self.retire_cursor = (index + 1) % slot_count;
            return .{ .slot = @enumFromInt(index), .generation = snapshot.generation };
        }
        return null;
    }
};

// Only the per-slot state word and quarantine flag are shared with lock-free
// scope admission. The C adapter serializes all other Registry access.
var registry: Registry = .{};

fn anyScopeHeld() bool {
    const node = current_thread_node orelse return false;
    for (0..slot_count) |i| {
        if (node.loadLease(i).scopes != 0) return true;
    }
    return false;
}

fn isQuarantined() callconv(.c) c_int {
    return @intFromBool(registry.quarantined.load(.acquire));
}

fn quarantinedPtr() callconv(.c) *const u8 {
    comptime if (@sizeOf(std.atomic.Value(bool)) != 1) @compileError("expected 1-byte atomic bool");
    return @ptrCast(&registry.quarantined.raw);
}

fn quarantine() callconv(.c) void {
    registry.quarantined.store(true, .seq_cst);
    expeditedBarrier();
}

// See dlopen_scope_plan.h. A single live scope has the same bits as
// the admitted lifetime for its generation. No thread node is cached here.
const ScopePlan = extern struct {
    lifetime: ?*const u64 = null,
    live: u64 = 0,
    lease_offset: usize = 0,
};

comptime {
    if (@bitOffsetOf(SlotState, "generation") != 0 or
        @bitOffsetOf(SlotState, "admitted") != 32 or
        @bitOffsetOf(SlotState, "closing") != 33 or
        @bitOffsetOf(LeaseBits, "generation") != 0 or
        @bitOffsetOf(LeaseBits, "scopes") != 32 or
        @bitOffsetOf(LeaseBits, "initializing") != 63 or
        @sizeOf(std.atomic.Value(u64)) != 8 or @sizeOf(ScopePlan) != 24)
        @compileError("inline execution scope ABI");
}

fn prepareScope(raw: u64, plan: *ScopePlan) callconv(.c) void {
    plan.* = .{};
    const id = Handle.decode(raw) orelse return;
    if (!membarrierReady()) return;
    const index = id.slot.index();
    plan.* = .{
        .lifetime = &registry.slots[index].lifetime.word.raw,
        .live = @bitCast(SlotState{ .generation = id.generation, .admitted = true }),
        .lease_offset = @offsetOf(ThreadNode, "leases") + index * @sizeOf(std.atomic.Value(u64)),
    };
}

fn scopeNotifyClose() callconv(.c) void {
    gw_loader_scope_drained();
}

inline fn scopeEnterWithNode(raw: u64, node: *ThreadNode) c_int {
    const id = Handle.decode(raw) orelse return 0;
    const index = id.slot.index();
    const cur = node.loadLease(index);
    const slot = &registry.slots[index];

    const st = slot.lifetime.snapshotFast();
    if (registry.quarantined.load(.monotonic) or !st.permits(id.generation, cur.initializing)) return 0;
    if (cur.scopes != 0) {
        @branchHint(.unlikely);
        if (cur.generation != id.generation or cur.scopes == std.math.maxInt(u31)) return 0;
        var next = cur;
        next.scopes += 1;
        node.storeLease(index, next, .monotonic);
        return 1;
    }
    if (cur.initializing and cur.generation != id.generation) return 0;

    const next = LeaseBits{
        .generation = id.generation,
        .scopes = 1,
        .initializing = cur.initializing,
    };
    const fast = membarrierReady();
    if (fast) {
        node.storeLease(index, next, .monotonic);
        compilerBarrier();
    } else {
        node.storeLease(index, next, .seq_cst);
    }

    const st2: SlotState = @bitCast(if (fast) slot.lifetime.word.load(.monotonic) else slot.lifetime.word.load(.seq_cst));
    const q2 = if (fast) registry.quarantined.load(.monotonic) else registry.quarantined.load(.seq_cst);
    if (q2 or !st2.permits(id.generation, cur.initializing)) {
        @branchHint(.unlikely);
        var restored = cur;
        restored.scopes = 0;
        restored.clearWhenEmpty();
        node.storeLease(index, restored, .seq_cst);
        if (st2.closing) gw_loader_scope_drained();
        return 0;
    }
    return 1;
}

fn scopeEnter(raw: u64) callconv(.c) c_int {
    const node = getThreadNode() orelse return 0;
    return scopeEnterWithNode(raw, node);
}

fn scopeEnterCached(raw: u64, node_cache: *?*anyopaque) callconv(.c) c_int {
    const node: *ThreadNode = if (node_cache.*) |ptr|
        @ptrCast(@alignCast(ptr))
    else blk: {
        const fresh = getThreadNode() orelse return 0;
        node_cache.* = fresh;
        break :blk fresh;
    };
    return scopeEnterWithNode(raw, node);
}

inline fn scopeLeaveWithNode(raw: u64, node: *ThreadNode) c_int {
    const id = Handle.decode(raw) orelse return 0;
    const index = id.slot.index();
    var cur = node.loadLease(index);
    if (!cur.holdsScope(id.generation)) return 0;

    cur.scopes -= 1;
    if (cur.scopes != 0) {
        @branchHint(.unlikely);
        node.storeLease(index, cur, .monotonic);
        return 1;
    }

    cur.clearWhenEmpty();
    const fast = membarrierReady();
    if (fast) {
        compilerBarrier();
        node.storeLease(index, cur, .monotonic);
        compilerBarrier();
        const st: SlotState = @bitCast(registry.slots[index].lifetime.word.load(.monotonic));
        if (st.closing) {
            node.storeLease(index, cur, .seq_cst);
            gw_loader_scope_drained();
        }
    } else {
        node.storeLease(index, cur, .seq_cst);
        const st: SlotState = @bitCast(registry.slots[index].lifetime.word.load(.seq_cst));
        if (st.closing) gw_loader_scope_drained();
    }
    return 1;
}

fn scopeLeave(raw: u64) callconv(.c) c_int {
    const node = current_thread_node orelse return 0;
    return scopeLeaveWithNode(raw, node);
}

fn scopeLeaveCached(raw: u64, cached: ?*anyopaque) callconv(.c) c_int {
    const node: *ThreadNode = if (cached) |ptr|
        @ptrCast(@alignCast(ptr))
    else
        current_thread_node orelse return 0;
    return scopeLeaveWithNode(raw, node);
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
    const st = slot.lifetime.snapshot();
    if (!st.admitted or slot.pins == std.math.maxInt(u31)) return 0;

    slot.pins += 1;
    return 1;
}

fn unpin(raw: u64) callconv(.c) c_int {
    const id = Handle.decode(raw) orelse return 0;
    const slot = registry.get(id) orelse return 0;
    if (slot.pins == 0) return 0;

    slot.pins -= 1;
    return @intFromBool(slot.pins == 0 and slot.lifetime.snapshot().closing);
}

fn beginInitialization(raw: u64) callconv(.c) void {
    const id = Handle.decode(raw) orelse unreachable;
    const node = getThreadNode() orelse unreachable;
    const index = id.slot.index();
    const cur = node.loadLease(index);
    std.debug.assert(cur.generation == .none);
    node.storeLease(index, .{ .generation = id.generation, .initializing = true }, .release);
}

fn takeInitialization(raw: u64) callconv(.c) c_int {
    const id = Handle.decode(raw) orelse return 0;
    const node = current_thread_node orelse return 0;
    const index = id.slot.index();
    var cur = node.loadLease(index);
    if (!cur.initializing or cur.generation != id.generation) return 0;
    cur.initializing = false;
    cur.clearWhenEmpty();
    node.storeLease(index, cur, .release);
    return 1;
}

fn hasBorrowers(raw: u64) callconv(.c) c_int {
    const id = Handle.decode(raw) orelse unreachable;
    const slot = registry.get(id) orelse unreachable;
    expeditedBarrier();
    return @intFromBool(slot.hasAnyBorrowers(id.slot.index(), id.generation));
}

fn finishLoad(raw: u64, committed: c_int) callconv(.c) void {
    const id = Handle.decode(raw) orelse unreachable;
    const slot = registry.get(id) orelse unreachable;
    expeditedBarrier();
    std.debug.assert(slot.phase == .loading and !slot.hasAnyBorrowers(id.slot.index(), id.generation));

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
    const index = id.slot.index();
    if (current_thread_node) |node| {
        if (node.loadLease(index).holdsScope(id.generation)) return .held;
    }
    if (anyScopeHeld()) {
        expeditedBarrier();
        if (slot.hasAnyBorrowers(index, id.generation)) return .would_wait;
    }
    return .allowed;
}

fn startClose(raw: u64, deferred: c_int) callconv(.c) c_int {
    const id = Handle.decode(raw) orelse unreachable;
    const slot = registry.get(id) orelse unreachable;
    std.debug.assert(slot.phase == .live);
    const mode: CloseMode = if (deferred != 0) .queued else .synchronous;
    const can_wait = mode == .queued or !anyScopeHeld();
    _ = slot.lifetime.beginClose();
    expeditedBarrier();
    if (!can_wait and slot.hasAnyBorrowers(id.slot.index(), id.generation)) {
        slot.lifetime.reopen();
        return 0;
    }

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
    expeditedBarrier();
    std.debug.assert(slot.phase == .closing and !slot.hasAnyBorrowers(id.slot.index(), id.generation));

    if (closed != 0) {
        slot.lifetime.clearClosing();
        slot.phase = .free;
    } else {
        slot.phase = .live;
        slot.lifetime.publish();
    }
}

comptime {
    @export(&prepareScope, .{ .name = "gw_dlopen_prepare_scope" });
    @export(&scopeNotifyClose, .{ .name = "gw_dlopen_scope_notify_close" });
    @export(&scopeEnter, .{ .name = "gw_dlopen_scope_enter" });
    @export(&scopeLeave, .{ .name = "gw_dlopen_scope_leave" });
    @export(&scopeEnterCached, .{ .name = "gw_dlopen_scope_enter_cached" });
    @export(&scopeLeaveCached, .{ .name = "gw_dlopen_scope_leave_cached" });
    @export(&isQuarantined, .{ .name = "gw_dlopen_is_quarantined" });
    @export(&quarantinedPtr, .{ .name = "gw_dlopen_quarantined_ptr" });

    @export(&isQuarantined, .{ .name = "gw_module_is_quarantined", .visibility = .hidden });
    @export(&quarantine, .{ .name = "gw_module_quarantine", .visibility = .hidden });
    @export(&releaseThread, .{ .name = "gw_module_release_thread", .visibility = .hidden });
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
