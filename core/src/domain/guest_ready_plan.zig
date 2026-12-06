//! Layout and interpretation of one lease-backed poll or select request.
//! C owns the waiter, descriptor writer, native calls, and cancellation.
const std = @import("std");
const linux = std.os.linux;
const PollFd = linux.pollfd;
const Poll = linux.POLL;
const Lease = opaque {};
const Word = c_ulong;
const word_bits = @bitSizeOf(Word);
const set_count = 3;
const write_normal = 0x100;
const write_band = 0x200;
const no_memory = -@as(c_int, @intFromEnum(linux.E.NOMEM));

// Linux select uses different request and result masks. ERR/HUP can make
// an existing read interest ready, but do not request those events explicitly.
// https://github.com/torvalds/linux/blob/v6.12/fs/select.c
const interest = [_]c_short{ Poll.IN, Poll.OUT, Poll.PRI };
const request_mask = [_]c_short{ Poll.IN | Poll.RDNORM | Poll.RDBAND, Poll.OUT | write_normal | write_band, Poll.PRI };
const result_mask = [_]c_short{ request_mask[0] | Poll.HUP | Poll.ERR, request_mask[1] | Poll.ERR, request_mask[2] };

const Operations = extern struct {
    reserve: *const fn (*Lease, usize, *c_int) callconv(.c) ?*anyopaque,
    copy_in: *const fn (*anyopaque, *const anyopaque, usize) callconv(.c) c_int,
    copy_out: *const fn (*anyopaque, *const anyopaque, usize) callconv(.c) c_int,
    epoll_probes: *const fn (c_int, ?[*]PollFd, usize) callconv(.c) usize,
};

const Sets = extern struct {
    user: [set_count]?*anyopaque,
    result: [set_count]?[*]Word,
    words: usize,
    descriptors: usize,

    fn load(self: *Sets, ops: *const Operations) c_int {
        for (self.user, self.result) |user, result| {
            if (user) |input| {
                const error_code = ops.copy_in(result.?, input, self.words * @sizeOf(Word));
                if (error_code != 0) return -error_code;
            }
        }
        return 0;
    }

    fn store(self: *const Sets, ops: *const Operations) c_int {
        for (self.user, self.result) |user, result| {
            if (user) |output| {
                const error_code = ops.copy_out(output, result.?, self.words * @sizeOf(Word));
                if (error_code != 0) return -error_code;
            }
        }
        return 0;
    }

    fn convert(self: *const Sets, fd: []PollFd) usize {
        var count: usize = 0;
        for (0..self.words) |index| {
            var bits: [set_count]Word = undefined;
            for (self.result, &bits) |set, *value| value.* = if (set) |words| words[index] else 0;
            var present = bits[0] | bits[1] | bits[2];
            while (present != 0) : (present &= present - 1) {
                const bit_index = @ctz(present);
                const bit = @as(Word, 1) << @intCast(bit_index);
                const descriptor = index * word_bits + bit_index;
                if (descriptor >= self.descriptors) break;

                var events: c_short = 0;
                for (bits, request_mask) |set, flags| {
                    if (set & bit != 0) events |= flags;
                }
                fd[count] = .{ .fd = @intCast(descriptor), .events = events, .revents = 0 };
                count += 1;
            }
        }
        return count;
    }

    fn selectResult(self: *Sets, request: []const PollFd) c_int {
        for (self.result) |set| {
            if (set) |words| {
                // Keep the portable signal object independent of libc memset.
                const output: [*]volatile Word = words;
                for (0..self.words) |i| output[i] = 0;
            }
        }

        var ready: c_int = 0;
        for (request) |fd| {
            if (fd.revents & Poll.NVAL != 0) return -@as(c_int, @intFromEnum(linux.E.BADF));
            for (self.result, interest, result_mask) |set, requested, visible| {
                if (set == null or fd.events & requested == 0 or fd.revents & visible == 0) continue;
                const number: usize = @intCast(fd.fd);
                set.?[number / word_bits] |= @as(Word, 1) << @intCast(number % word_bits);
                ready += 1;
            }
        }
        return ready;
    }
};

const Layout = struct {
    capacity: usize,
    word_slots: usize,
    bytes: usize,

    fn create(capacity: usize, words: usize, extra: usize) !Layout {
        const word_slots = try std.math.mul(usize, words, set_count);
        const set_bytes = try std.math.mul(usize, word_slots, @sizeOf(Word));
        const regular = try std.math.mul(usize, capacity, 2);
        const kernel_extra = try std.math.add(usize, extra, 1); // Include the wake fd.
        const poll_slots = try std.math.add(usize, regular, kernel_extra);
        const poll_bytes = try std.math.mul(usize, poll_slots, @sizeOf(PollFd));
        return .{
            .capacity = capacity,
            .word_slots = word_slots,
            .bytes = try std.math.add(usize, poll_bytes, set_bytes),
        };
    }

    fn bind(self: Layout, table: *Table, storage: [*]Word) void {
        for (&table.sets.result, table.sets.user, 0..) |*result, user, i| {
            result.* = if (user != null) storage + i * table.sets.words else null;
        }
        const request: [*]PollFd = @ptrCast(storage + self.word_slots);
        table.requested = request;
        table.kernel = request + self.capacity;
    }
};

const Table = extern struct {
    requested: ?[*]PollFd,
    kernel: ?[*]PollFd,
    count: usize,
    sets: Sets,

    fn probe(self: *const Table, output: []PollFd, ops: *const Operations) usize {
        var count: usize = 0;
        for (self.requested.?[0..self.count]) |request| {
            if (request.events & (Poll.IN | Poll.RDNORM) == 0) continue;
            const available = if (count < output.len) output[count..] else output[0..0];
            const nested = ops.epoll_probes(request.fd, if (available.len == 0) null else available.ptr, available.len);
            count = std.math.add(usize, count, nested) catch return std.math.maxInt(usize);
        }
        return count;
    }
};

fn prepare(table: *Table, lease: *Lease, user: ?*const anyopaque, capacity: usize, extra: usize, ops: *const Operations) callconv(.c) c_int {
    const layout = Layout.create(capacity, table.sets.words, extra) catch return no_memory;
    const imported = table.requested != null;
    var error_code: c_int = @intFromEnum(linux.E.NOMEM);
    const allocated = ops.reserve(lease, layout.bytes, &error_code) orelse return -error_code;
    layout.bind(table, @ptrCast(@alignCast(allocated)));
    if (imported) return 0;

    table.count = 0;
    if (user) |input| {
        table.count = capacity;
        return -ops.copy_in(table.requested.?, input, capacity * @sizeOf(PollFd));
    }
    const imported_sets = table.sets.load(ops);
    if (imported_sets != 0) return imported_sets;
    table.count = table.sets.convert(table.requested.?[0..capacity]);
    return 0;
}

fn evaluate(table: *Table, select: c_int) callconv(.c) c_int {
    const requests = table.requested.?[0..table.count];
    var ready: c_int = 0;
    for (requests, table.kernel.?[0..table.count]) |*request, kernel| {
        request.revents |= kernel.revents;
        ready += @intFromBool(request.revents != 0);
    }
    return if (select != 0) table.sets.selectResult(requests) else ready;
}

fn copy(table: *const Table, user: ?*anyopaque, ops: *const Operations) callconv(.c) c_int {
    const output = user orelse return table.sets.store(ops);
    const base = @intFromPtr(output);
    for (table.requested.?[0..table.count], 0..) |*request, index| {
        // The input span was already checked by the native user-copy adapter.
        // Only revents is copied back, leaving descriptor and interest intact.
        const address = base + index * @sizeOf(PollFd) + @offsetOf(PollFd, "revents");
        const error_code = ops.copy_out(@ptrFromInt(address), &request.revents, @sizeOf(c_short));
        if (error_code != 0) return -error_code;
    }
    return 0;
}

fn probeCount(table: *const Table, ops: *const Operations) callconv(.c) usize {
    return table.probe(&.{}, ops);
}

fn waitSet(table: *Table, extra: usize, wake_fd: c_int, count: *usize, ops: *const Operations) callconv(.c) c_int {
    const kernel = table.kernel.?;
    var used: usize = 0;
    for (kernel[0..table.count]) |fd| {
        if (fd.fd < 0) continue;
        kernel[used] = fd;
        used += 1;
    }

    if (extra != 0) {
        const nested = table.probe(kernel[used..][0..extra], ops);
        if (nested > extra) return no_memory;
        used += nested;
    }
    kernel[used] = .{ .fd = wake_fd, .events = Poll.IN, .revents = 0 };
    count.* = used + 1;
    return 0;
}

comptime {
    if (@sizeOf(PollFd) != 8 or @offsetOf(PollFd, "revents") != 6 or @sizeOf(Sets) != 64 or
        @offsetOf(Table, "sets") != 24 or @sizeOf(Table) != 88) @compileError("C readiness planner layout mismatch");

    @export(&prepare, .{ .name = "gw_ready_table_prepare", .visibility = .hidden });
    @export(&evaluate, .{ .name = "gw_ready_table_result", .visibility = .hidden });
    @export(&copy, .{ .name = "gw_ready_table_copy", .visibility = .hidden });
    @export(&probeCount, .{ .name = "gw_ready_table_probe_count", .visibility = .hidden });
    @export(&waitSet, .{ .name = "gw_ready_table_wait_set", .visibility = .hidden });
}

test "select collapses request bits but counts each ready set" {
    var read = [_]Word{(@as(Word, 1) << 3) | (@as(Word, 1) << 63)};
    var write = [_]Word{1 << 3};
    var exceptional = [_]Word{1 << 9};
    var sets = Sets{
        .user = @splat(null),
        .result = .{ &read, &write, &exceptional },
        .words = 1,
        .descriptors = 10,
    };
    var requests: [10]PollFd = undefined;
    const count = sets.convert(&requests);
    try std.testing.expectEqual(@as(usize, 2), count);
    try std.testing.expectEqual(@as(c_int, 3), requests[0].fd);
    try std.testing.expectEqual(request_mask[0] | request_mask[1], requests[0].events);
    try std.testing.expectEqual(@as(c_int, 9), requests[1].fd);
    try std.testing.expectEqual(@as(c_short, Poll.PRI), requests[1].events);

    requests[0].revents = Poll.HUP | write_normal;
    requests[1].revents = Poll.PRI;
    try std.testing.expectEqual(@as(c_int, 3), sets.selectResult(requests[0..count]));
    try std.testing.expectEqual(@as(Word, 1 << 3), read[0]);
    try std.testing.expectEqual(@as(Word, 1 << 3), write[0]);
    try std.testing.expectEqual(@as(Word, 1 << 9), exceptional[0]);
    requests[1].revents = Poll.NVAL;
    try std.testing.expectEqual(-@as(c_int, @intFromEnum(linux.E.BADF)), sets.selectResult(requests[0..count]));
}

const TestLease = struct {
    storage: [2][128]u8 align(8) = @splat(@splat(0)),
    bank: usize = 0,
    size: usize = 0,

    fn reserve(lease: *Lease, size: usize, error_code: *c_int) callconv(.c) ?*anyopaque {
        const self: *TestLease = @ptrCast(@alignCast(lease));
        if (size > self.storage[0].len) {
            error_code.* = @intFromEnum(linux.E.NOMEM);
            return null;
        }
        if (self.size == 0) {
            self.size = size;
        } else if (size > self.size) {
            const previous = self.bank;
            self.bank = 1 - previous;
            @memcpy(self.storage[self.bank][0..self.size], self.storage[previous][0..self.size]);
            @memset(&self.storage[previous], 0xff);
            self.size = size;
        }
        return &self.storage[self.bank];
    }

    fn userCopy(to: *anyopaque, from: *const anyopaque, bytes: usize) callconv(.c) c_int {
        const destination: [*]u8 = @ptrCast(to);
        const source: [*]const u8 = @ptrCast(from);
        @memcpy(destination[0..bytes], source[0..bytes]);
        return 0;
    }

    fn probes(fd: c_int, output: ?[*]PollFd, capacity: usize) callconv(.c) usize {
        if (fd != 7) return 0;
        if (capacity > 0) output.?[0] = .{ .fd = 31, .events = Poll.IN, .revents = 0 };
        if (capacity > 1) output.?[1] = .{ .fd = 32, .events = Poll.IN, .revents = 0 };
        return 2;
    }

    const ops = Operations{ .reserve = reserve, .copy_in = userCopy, .copy_out = userCopy, .epoll_probes = probes };
};

test "lease relocation preserves requests and bounds wake probe assembly" {
    var backing: TestLease = .{};
    const lease: *Lease = @ptrCast(&backing);
    var table = std.mem.zeroes(Table);
    var caller = [_]PollFd{
        .{ .fd = 7, .events = Poll.IN, .revents = 0 },
        .{ .fd = 8, .events = Poll.OUT, .revents = 0 },
    };
    try std.testing.expectEqual(@as(c_int, 0), prepare(&table, lease, &caller, caller.len, 0, &TestLease.ops));
    const old_request = table.requested;
    const old_kernel = table.kernel;
    table.requested.?[0].revents = Poll.ERR;
    try std.testing.expectEqual(@as(usize, 2), probeCount(&table, &TestLease.ops));
    try std.testing.expectEqual(@as(c_int, 0), prepare(&table, lease, &caller, caller.len, 2, &TestLease.ops));
    try std.testing.expect(table.requested != old_request and table.kernel != old_kernel);
    try std.testing.expectEqual(@as(c_short, Poll.ERR), table.requested.?[0].revents);

    table.kernel.?[0] = .{ .fd = 7, .events = Poll.IN, .revents = Poll.IN };
    table.kernel.?[1] = .{ .fd = -1, .events = Poll.OUT, .revents = 0 };
    try std.testing.expectEqual(@as(c_int, 1), evaluate(&table, 0));
    try std.testing.expectEqual(@as(c_int, 0), copy(&table, &caller, &TestLease.ops));
    try std.testing.expectEqual(@as(c_short, Poll.ERR | Poll.IN), caller[0].revents);
    try std.testing.expectEqual(@as(c_int, 8), caller[1].fd);

    var count: usize = 0;
    try std.testing.expectEqual(no_memory, waitSet(&table, 1, 41, &count, &TestLease.ops));
    try std.testing.expectEqual(@as(usize, 0), count);
    table.kernel.?[1].fd = -1;
    try std.testing.expectEqual(@as(c_int, 0), waitSet(&table, 2, 41, &count, &TestLease.ops));
    try std.testing.expectEqual(@as(usize, 4), count);
    for (table.kernel.?[0..count], [_]c_int{ 7, 31, 32, 41 }) |fd, expected| {
        try std.testing.expectEqual(expected, fd.fd);
    }

    const maximum = std.math.maxInt(usize);
    try std.testing.expectError(error.Overflow, Layout.create(maximum, 0, 0));
    try std.testing.expectError(error.Overflow, Layout.create(0, maximum, 0));
    try std.testing.expectError(error.Overflow, Layout.create(0, 0, maximum));
}
