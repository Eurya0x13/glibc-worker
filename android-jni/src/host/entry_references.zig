//! Private JNI reference ownership for an admitted borrowed carrier.
//! C owns the actual VM references and the shared fallback table.
const std = @import("std");
const Allocator = std.mem.Allocator;

const max_inline_args = 33;
const max_inline_callbacks = 4;
const lease_size = 4096;
const epoch_limit = 1 << 37;

const Reference = *anyopaque;
const Value = extern union { reference: ?Reference, bits: u64 };
const Epoch = enum(u64) { _ };
const Token = packed struct(u64) {
    ordinal: u5,
    tag: u27 = std.math.maxInt(u27),
    generation: u32,

    fn encode(epoch: Epoch) Reference {
        const number = @intFromEnum(epoch);
        return @ptrFromInt(@as(u64, @bitCast(Token{
            .ordinal = @truncate(number),
            .generation = @intCast(number >> 5),
        })));
    }

    fn decode(reference: Reference) ?Epoch {
        const token: Token = @bitCast(@intFromPtr(reference));
        if (token.tag != std.math.maxInt(u27)) return null;
        return @enumFromInt((@as(u64, token.generation) << 5) | token.ordinal);
    }
};

var next_lease: u64 = 0;
threadlocal var epochs: Lease = .{};

const Lease = struct {
    next: u64 = 0,
    end: u64 = 0,

    fn reserve(self: *Lease, count: usize) ?u64 {
        if (count == 0) return 0;
        if (self.end - self.next < count) {
            var first = @atomicLoad(u64, &next_lease, .monotonic);
            // A lease survives Host context recycling. The last lease may
            // end at the limit, so checked reservation never reuses a token.
            while (first < epoch_limit) {
                first = @cmpxchgWeak(u64, &next_lease, first, first + lease_size, .monotonic, .monotonic) orelse break;
            } else return null;

            self.next = first;
            self.end = first + lease_size;
        }

        const start = self.next;
        self.next += count;
        return start;
    }
};

const CallbackBits = std.StaticBitSet(max_inline_callbacks);
const Local = struct { reference: Reference, level: c_int };
const Overflow = std.AutoArrayHashMapUnmanaged(Epoch, Local);

const Frame = extern struct {
    previous: ?*Frame,
    first_epoch: u64,
    argc: c_uint,
    live: c_uint,
    level: c_int,
    has_table_refs: c_int,
    callback_live: c_uint,
    overflow: ?*Overflow,
    references: [max_inline_args + max_inline_callbacks]?Reference,
    callback_epochs: [max_inline_callbacks]Epoch,
    callback_levels: [max_inline_callbacks]c_int,

    fn createOverflow(allocator: Allocator) !*Overflow {
        const overflow = try allocator.create(Overflow);
        overflow.* = .empty;
        return overflow;
    }

    fn destroyOverflow(overflow: *Overflow, allocator: Allocator) void {
        overflow.deinit(allocator);
        allocator.destroy(overflow);
    }

    fn push(self: *Frame, top: *?*Frame, level: c_int, args: [*]Value, slots: []const c_int, allocator: Allocator) !void {
        const inline_count = @min(slots.len, max_inline_args);
        const overflow = if (inline_count < slots.len) try createOverflow(allocator) else null;
        errdefer if (overflow) |storage| destroyOverflow(storage, allocator);

        if (overflow) |storage| {
            try storage.ensureTotalCapacity(allocator, @intCast(slots.len - inline_count));
        }
        const first = epochs.reserve(slots.len) orelse return error.TokenExhausted;

        self.previous = top.*;
        self.first_epoch = first;
        self.argc = @intCast(inline_count);
        self.live = @intCast(slots.len);
        self.level = level;
        self.has_table_refs = 0;
        self.callback_live = 0;
        self.overflow = overflow;

        // Publish after storage is secured. A failed reservation leaves the
        // arguments untouched for the existing shared-table fallback.
        for (slots, 0..) |index, i| {
            const arg = &args[@intCast(index)];
            const epoch: Epoch = @enumFromInt(first + i);
            if (i < inline_count) {
                self.references[i] = arg.reference;
            } else {
                overflow.?.putAssumeCapacityNoClobber(epoch, .{
                    .reference = arg.reference.?,
                    .level = level,
                });
            }
            arg.reference = Token.encode(epoch);
        }
        top.* = self;
    }

    fn callbackBits(self: *const Frame) CallbackBits {
        return .{ .mask = @truncate(self.callback_live) };
    }

    fn add(self: *Frame, level: c_int, reference: Reference, allocator: Allocator) !Reference {
        const epoch: Epoch = @enumFromInt(epochs.reserve(1) orelse return error.TokenExhausted);
        var live = self.callbackBits();
        const available = CallbackBits.initFull().differenceWith(live);
        if (available.findFirstSet()) |slot| {
            self.callback_epochs[slot] = epoch;
            self.callback_levels[slot] = level;
            self.references[max_inline_args + slot] = reference;
            live.set(slot);
            self.callback_live = live.mask;
        } else {
            const overflow = self.overflow orelse storage: {
                const storage = try createOverflow(allocator);
                self.overflow = storage;
                break :storage storage;
            };
            try overflow.putNoClobber(allocator, epoch, .{ .reference = reference, .level = level });
        }

        self.live += 1;
        return Token.encode(epoch);
    }

    fn expireLocals(self: *Frame, level: c_int) c_uint {
        var expired: c_uint = 0;
        var live = self.callbackBits();
        var slots = live.iterator(.{});
        while (slots.next()) |slot| {
            if (self.callback_levels[slot] >= level) {
                live.unset(slot);
                expired += 1;
            }
        }
        self.callback_live = live.mask;

        if (self.overflow) |overflow| {
            // When swapRemoveAt moves a value here from the end, that value
            // has already been visited and belongs to a surviving JNI frame.
            var i = overflow.count();
            while (i != 0) {
                i -= 1;
                if (overflow.values()[i].level >= level) {
                    overflow.swapRemoveAt(i);
                    expired += 1;
                }
            }
        }
        self.live -= expired;
        return expired;
    }
};

const Location = union(enum) {
    inline_slot: *?Reference,
    callback: struct { frame: *Frame, slot: usize },
    overflow: struct { storage: *Overflow, index: usize },

    fn get(self: Location) ?Reference {
        return switch (self) {
            .inline_slot => |slot| slot.*,
            .callback => |location| location.frame.references[max_inline_args + location.slot],
            .overflow => |location| location.storage.values()[location.index].reference,
        };
    }

    fn clear(self: Location) void {
        switch (self) {
            .inline_slot => |slot| slot.* = null,
            .callback => |location| {
                var live = location.frame.callbackBits();
                live.unset(location.slot);
                location.frame.callback_live = live.mask;
            },
            .overflow => |location| location.storage.swapRemoveAt(location.index),
        }
    }
};

const Match = struct { frame: *Frame, location: Location };

fn locate(top: ?*Frame, epoch: Epoch) ?Match {
    var current = top;
    while (current) |frame| : (current = frame.previous) {
        const offset = @intFromEnum(epoch) -% frame.first_epoch;
        if (offset < frame.argc) {
            return .{ .frame = frame, .location = .{ .inline_slot = &frame.references[offset] } };
        }

        var live = frame.callbackBits().iterator(.{});
        while (live.next()) |slot| {
            if (frame.callback_epochs[slot] == epoch) {
                return .{ .frame = frame, .location = .{ .callback = .{ .frame = frame, .slot = slot } } };
            }
        }

        if (frame.overflow) |storage| {
            if (storage.getIndex(epoch)) |index| {
                return .{ .frame = frame, .location = .{ .overflow = .{ .storage = storage, .index = index } } };
            }
        }
    }
    return null;
}

fn resolve(top: ?*Frame, epoch: Epoch) ?Reference {
    const found = locate(top, epoch) orelse return null;
    return found.location.get();
}

const Retirement = struct { count: c_uint = 0, needs_table: bool = true };

fn retire(top: *?*Frame, level: c_int, allocator: Allocator) Retirement {
    var result: Retirement = .{};
    var covered = false;
    var spilled = false;

    while (top.*) |frame| {
        if (frame.level < level) break;
        result.count +%= frame.live;
        covered = frame.level == level;
        spilled = spilled or frame.has_table_refs != 0;
        top.* = frame.previous;
        if (frame.overflow) |storage| Frame.destroyOverflow(storage, allocator);
    }

    // PopLocalFrame can retire part of the top entry without popping that
    // entry's own JNI frame. Leave its native arguments and outer results.
    if (!covered) {
        if (top.*) |frame| {
            result.count +%= frame.expireLocals(level);
            spilled = spilled or frame.has_table_refs != 0;
            covered = true;
        }
    }
    result.needs_table = spilled or !covered;
    return result;
}

fn begin(top: *?*Frame, frame: *Frame, level: c_int, args: [*]Value, slots: [*]const c_int, count: c_int) callconv(.c) c_int {
    // The C adapter constructs validated argument indices in JNI order.
    frame.push(top, level, args, slots[0..@intCast(count)], std.heap.c_allocator) catch return 0;
    return 1;
}

fn add(frame: *Frame, level: c_int, reference: Reference) callconv(.c) ?Reference {
    return frame.add(level, reference, std.heap.c_allocator) catch {
        markShared(frame);
        return null;
    };
}

fn markShared(frame: *Frame) callconv(.c) void {
    frame.has_table_refs = 1;
}

fn get(top: ?*Frame, token: Reference) callconv(.c) ?Reference {
    return resolve(top, Token.decode(token) orelse return null);
}

fn remove(top: ?*Frame, token: Reference) callconv(.c) c_int {
    const found = locate(top, Token.decode(token) orelse return 0) orelse return 0;
    if (found.location.get() == null) return 0;
    found.location.clear();
    found.frame.live -= 1;
    return 1;
}

fn drop(top: *?*Frame, level: c_int, retired: *c_uint) callconv(.c) c_int {
    const result = retire(top, level, std.heap.c_allocator);
    retired.* = result.count;
    return @intFromBool(result.needs_table);
}

fn resolveArgs(top: ?*Frame, args: [*]Value, types: [*]const u8, count: c_int, shared: [*]c_int, invalid: *c_int) callconv(.c) c_int {
    var shared_count: usize = 0;
    invalid.* = 0;
    const len: usize = @intCast(count);
    for (args[0..len], types[0..len], 0..) |*arg, kind, index| {
        if (kind != 'L') continue;
        const token = arg.reference orelse continue;
        if (Token.decode(token)) |epoch| {
            arg.reference = resolve(top, epoch);
            invalid.* += @intFromBool(arg.reference == null);
        } else {
            shared[shared_count] = @intCast(index);
            shared_count += 1;
        }
    }
    return @intCast(shared_count);
}

fn reserveLease(out_start: *u64, out_end: *u64) callconv(.c) c_int {
    var first = @atomicLoad(u64, &next_lease, .monotonic);
    while (first < epoch_limit) {
        first = @cmpxchgWeak(u64, &next_lease, first, first + lease_size, .monotonic, .monotonic) orelse {
            out_start.* = first;
            out_end.* = first + lease_size;
            return 1;
        };
    }
    return 0;
}

comptime {
    std.debug.assert(epoch_limit % lease_size == 0);
    std.debug.assert(@sizeOf(Value) == 8 and @alignOf(Value) == 8);
    std.debug.assert(@sizeOf(Frame) == 392 and @alignOf(Frame) == 8);
    std.debug.assert(@offsetOf(Frame, "previous") == 0 and
        @offsetOf(Frame, "first_epoch") == 8 and
        @offsetOf(Frame, "argc") == 16 and
        @offsetOf(Frame, "live") == 20 and
        @offsetOf(Frame, "level") == 24 and
        @offsetOf(Frame, "has_table_refs") == 28 and
        @offsetOf(Frame, "callback_live") == 32 and
        @offsetOf(Frame, "overflow") == 40 and
        @offsetOf(Frame, "references") == 48 and
        @offsetOf(Frame, "callback_epochs") == 344 and
        @offsetOf(Frame, "callback_levels") == 376);
    @export(&begin, .{ .name = "gw_entry_refs_begin", .visibility = .hidden });
    @export(&reserveLease, .{ .name = "gw_entry_refs_lease", .visibility = .hidden });
    @export(&add, .{ .name = "gw_entry_refs_add", .visibility = .hidden });
    @export(&markShared, .{ .name = "gw_entry_refs_mark_shared", .visibility = .hidden });
    @export(&get, .{ .name = "gw_entry_refs_get", .visibility = .hidden });
    @export(&remove, .{ .name = "gw_entry_refs_remove", .visibility = .hidden });
    @export(&drop, .{ .name = "gw_entry_refs_retire", .visibility = .hidden });
    @export(&resolveArgs, .{ .name = "gw_entry_refs_resolve_args", .visibility = .hidden });
}

test "wide entries and overflow results survive nested calls only for their lifetime" {
    const allocator = std.testing.allocator;
    var outer: Frame = undefined;
    var inner: Frame = undefined;
    var top: ?*Frame = null;
    defer _ = retire(&top, 0, allocator);

    var object: u8 = 0;
    const reference: Reference = &object;
    var args: [40]Value = @splat(.{ .reference = reference });
    var indices: [args.len]c_int = undefined;
    for (&indices, 0..) |*index, i| index.* = @intCast(i);
    try outer.push(&top, 1, &args, &indices, allocator);

    const persistent = try outer.add(1, reference, allocator);
    var callbacks: [12]Reference = undefined;
    for (&callbacks) |*token| token.* = try outer.add(2, reference, allocator);
    try std.testing.expect(get(top, args[0].reference.?) == reference);
    try std.testing.expect(get(top, args[39].reference.?) == reference);
    try std.testing.expect(get(top, callbacks[11]) == reference);
    try std.testing.expect(get(null, callbacks[11]) == null);

    try inner.push(&top, 3, &args, &.{}, allocator);
    const nested = try inner.add(3, reference, allocator);
    try std.testing.expect(get(top, callbacks[11]) == reference);
    try std.testing.expectEqual(Retirement{ .count = 1, .needs_table = false }, retire(&top, 3, allocator));
    try std.testing.expect(get(top, nested) == null);

    try std.testing.expect(remove(top, callbacks[11]) != 0);
    const replacement = try outer.add(2, reference, allocator);
    try std.testing.expect(replacement != callbacks[11]);
    try std.testing.expect(get(top, callbacks[11]) == null);
    try std.testing.expectEqual(Retirement{ .count = 12, .needs_table = false }, retire(&top, 2, allocator));
    try std.testing.expect(get(top, replacement) == null);
    try std.testing.expect(get(top, persistent) == reference);

    try std.testing.expectEqual(Retirement{ .count = 41, .needs_table = false }, retire(&top, 1, allocator));
    try std.testing.expect(get(top, args[39].reference.?) == null);
    try std.testing.expect(get(top, persistent) == null);
}

test "argument decoding reports only shared slots and detects stale private tokens" {
    const allocator = std.testing.allocator;
    var frame: Frame = undefined;
    var top: ?*Frame = null;
    defer _ = retire(&top, 0, allocator);

    var object: u8 = 0;
    const reference: Reference = &object;
    var args = [_]Value{.{ .reference = reference }};
    try frame.push(&top, 4, &args, &.{0}, allocator);
    const token = args[0].reference.?;
    const stale = try frame.add(4, reference, allocator);
    _ = remove(top, stale);

    var invalid: c_int = undefined;
    var shared: [5]c_int = undefined;
    const shared_token: Reference = @ptrFromInt(0x100000002);
    var values = [_]Value{
        .{ .reference = token },
        .{ .reference = null },
        .{ .reference = stale },
        .{ .reference = shared_token },
        .{ .bits = 123 },
    };
    try std.testing.expectEqual(@as(c_int, 1), resolveArgs(top, &values, "LLLLI", values.len, &shared, &invalid));
    try std.testing.expectEqual(@as(c_int, 1), invalid);
    try std.testing.expectEqual(@as(c_int, 3), shared[0]);
    try std.testing.expect(values[0].reference == reference);
    try std.testing.expect(values[2].reference == null);
    try std.testing.expect(values[3].reference == shared_token);
    try std.testing.expectEqual(@as(u64, 123), values[4].bits);

    values[0].reference = token;
    try std.testing.expectEqual(@as(c_int, 0), resolveArgs(top, &values, "LLL", 3, &shared, &invalid));
    try std.testing.expectEqual(@as(c_int, 0), invalid);
    markShared(&frame);
    try std.testing.expectEqual(Retirement{ .count = 1, .needs_table = true }, retire(&top, 4, allocator));
}

test "wide arguments stay untouched after allocation or epoch exhaustion" {
    const allocator = std.testing.allocator;
    var frame: Frame = undefined;
    var top: ?*Frame = null;
    defer _ = retire(&top, 0, allocator);

    var object: u8 = 0;
    const reference: Reference = &object;
    var args: [40]Value = @splat(.{ .reference = reference });
    var indices: [args.len]c_int = undefined;
    for (&indices, 0..) |*index, i| index.* = @intCast(i);

    for (0..2) |fail_index| {
        var failing = std.testing.FailingAllocator.init(allocator, .{ .fail_index = fail_index });
        try std.testing.expectError(error.OutOfMemory, frame.push(&top, 1, &args, &indices, failing.allocator()));
        try std.testing.expect(top == null);
        for (args) |arg| try std.testing.expect(arg.reference == reference);
        try std.testing.expectEqual(failing.allocated_bytes, failing.freed_bytes);
    }

    const saved_limit = @atomicLoad(u64, &next_lease, .monotonic);
    const saved_local = epochs;
    @atomicStore(u64, &next_lease, epoch_limit, .monotonic);
    epochs = .{};
    defer {
        @atomicStore(u64, &next_lease, saved_limit, .monotonic);
        epochs = saved_local;
    }

    try std.testing.expectError(error.TokenExhausted, frame.push(&top, 1, &args, &indices, allocator));
    try std.testing.expect(top == null);
    for (args) |arg| try std.testing.expect(arg.reference == reference);
}
