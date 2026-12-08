//! Linux pending signal selection and allocation owned by one libc domain.
//! Callers block catchable signals before entering the existing writer lock.
const std = @import("std");
const linux = std.os.linux;

pub const Info = linux.siginfo_t;

pub fn clearStorage(comptime T: type, value: *T) void {
    // This object is also linked into Guest service programs. Keep resets
    // from generating a libc memset reference on either architecture.
    comptime {
        if (@sizeOf(T) % @sizeOf(u64) != 0 or @alignOf(T) < @alignOf(u64))
            @compileError("signal state must be aligned to machine words");
    }
    const words: *volatile [@sizeOf(T) / @sizeOf(u64)]u64 = @ptrCast(value);
    for (0..words.len) |i| words[i] = 0;
}

pub const Status = enum(c_int) {
    accepted = 0,
    closed = @intFromEnum(linux.E.SRCH),
    budget = @intFromEnum(linux.E.AGAIN),
    invalid = @intFromEnum(linux.E.INVAL),
};

pub const Number = enum(u7) {
    _,

    pub fn parse(value: c_int) ?Number {
        if (value <= 0 or value > 64 or value == 32 or value == 33 or
            value == @intFromEnum(linux.SIG.KILL) or value == @intFromEnum(linux.SIG.STOP)) return null;
        return @enumFromInt(value);
    }

    pub fn index(self: Number) usize {
        return @intFromEnum(self);
    }

    pub fn realtime(self: Number) bool {
        return self.index() >= 34;
    }

    pub fn bit(self: Number) u64 {
        return @as(u64, 1) << @intCast(@intFromEnum(self) - 1);
    }
};

fn choose(available: u64) ?Number {
    // Linux prioritizes these numbers even when sent by sigqueue or tgkill.
    // https://github.com/torvalds/linux/blob/v6.12/kernel/signal.c
    if (available == 0) return null;
    const priority = comptime priority: {
        var mask: u64 = 0;
        for ([_]linux.SIG{ .SEGV, .BUS, .ILL, .FPE, .TRAP, .SYS }) |signal| {
            const number: Number = @enumFromInt(@intFromEnum(signal));
            mask |= number.bit();
        }
        break :priority mask;
    };
    const faults = available & priority;
    return @enumFromInt(@ctz(if (faults != 0) faults else available) + 1);
}

pub const Writer = extern struct {
    flag: u8 = 0,

    pub fn acquire(self: *Writer) void {
        var spins: u32 = 0;
        while (true) {
            if (@atomicLoad(u8, &self.flag, .monotonic) == 0 and
                @atomicRmw(u8, &self.flag, .Xchg, 1, .acquire) == 0)
            {
                return;
            }
            spins += 1;
            if (spins < 64) {
                std.atomic.spinLoopHint();
            } else {
                spins = 0;
                _ = linux.syscall0(.sched_yield);
            }
        }
    }

    pub fn release(self: *Writer) void {
        @atomicStore(u8, &self.flag, 0, .release);
    }
};

const Node = struct { next: ?*Node, info: Info };
const Chunk = struct {
    next: ?*Chunk,
    nodes: [64]Node,

    fn allocate() ?*Chunk {
        // Kernel allocation stays async-signal-safe and never touches the
        // borrowing and borrowed libcs' errno or TLS.
        const prot: linux.PROT = .{ .READ = true, .WRITE = true };
        const map: linux.MAP = .{ .TYPE = .PRIVATE, .ANONYMOUS = true };
        const address = linux.syscall6(.mmap, 0, @sizeOf(Chunk), @as(u32, @bitCast(prot)), @as(u32, @bitCast(map)), @bitCast(@as(isize, -1)), 0);
        if (linux.errno(address) != .SUCCESS) return null;
        return @ptrFromInt(address);
    }

    fn destroy(self: *Chunk) void {
        _ = linux.syscall2(.munmap, @intFromPtr(self), @sizeOf(Chunk));
    }
};

const Publication = enum { accepted, closed, budget, needs_storage };

pub const Pending = extern struct {
    writer: Writer = .{},
    present: u64 = 0,
    standard: [32]Info = undefined,
    first: [65]?*Node = @splat(null),
    last: [65]?*Node = @splat(null),
    free: ?*Node = null,
    chunks: ?*Chunk = null,
    queued: u64 = 0,
    closed: c_int = 0,

    fn attach(self: *Pending, chunk: *Chunk) void {
        chunk.next = self.chunks;
        self.chunks = chunk;
        for (&chunk.nodes) |*node| {
            node.next = self.free;
            self.free = node;
        }
    }

    fn publish(self: *Pending, number: Number, info: *const Info, limit: u64, chunk: ?*Chunk) Publication {
        self.writer.acquire();
        defer self.writer.release();
        if (chunk) |allocated| self.attach(allocated);
        if (self.closed != 0) return .closed;

        const index = number.index();
        if (!number.realtime()) {
            // Coalescing retains the first sender and value.
            if (@atomicLoad(u64, &self.present, .monotonic) & number.bit() != 0) return .accepted;
            self.standard[index] = info.*;
        } else {
            if (self.queued >= limit) return .budget;
            const node = self.free orelse return .needs_storage;
            self.free = node.next;
            node.* = .{ .next = null, .info = info.* };
            if (self.last[index]) |tail| {
                tail.next = node;
            } else {
                self.first[index] = node;
            }
            self.last[index] = node;
            self.queued += 1;
        }
        _ = @atomicRmw(u64, &self.present, .Or, number.bit(), .release);
        return .accepted;
    }

    pub fn put(self: *Pending, number: Number, info: *const Info, limit: u64) Status {
        var chunk: ?*Chunk = null;
        while (true) {
            switch (self.publish(number, info, limit, chunk)) {
                .accepted => return .accepted,
                .closed => return .closed,
                .budget => return .budget,
                .needs_storage => {
                    // Outside the writer. If another writer supplied space
                    // first, we still retain this chunk as reusable capacity.
                    chunk = Chunk.allocate() orelse return .budget;
                },
            }
        }
    }

    fn clear(self: *Pending, number: Number) void {
        _ = @atomicRmw(u64, &self.present, .And, ~number.bit(), .release);
    }

    fn select(self: *Pending, eligible: u64, info: *Info, comptime consume: bool) ?Number {
        self.writer.acquire();
        defer self.writer.release();
        if (self.closed != 0) return null;
        const number = choose(@atomicLoad(u64, &self.present, .monotonic) & eligible) orelse return null;

        const index = number.index();
        if (!number.realtime()) {
            info.* = self.standard[index];
            if (consume) self.clear(number);
        } else {
            const node = self.first[index].?;
            info.* = node.info;
            if (consume) {
                self.first[index] = node.next;
                if (node.next == null) {
                    self.last[index] = null;
                    self.clear(number);
                }
                node.next = self.free;
                self.free = node;
                self.queued -= 1;
            }
        }
        return number;
    }

    pub fn take(self: *Pending, eligible: u64, info: *Info) ?Number {
        return self.select(eligible, info, true);
    }

    pub fn peek(self: *Pending, eligible: u64, info: *Info) ?Number {
        return self.select(eligible, info, false);
    }

    pub fn bits(self: *const Pending) u64 {
        return @atomicLoad(u64, &self.present, .acquire);
    }

    fn discardUnderWriter(self: *Pending, number: Number) void {
        const index = number.index();
        if (number.realtime()) {
            if (self.first[index]) |head| {
                var node: ?*Node = head;
                while (node) |item| : (node = item.next) self.queued -= 1;
                self.last[index].?.next = self.free;
                self.free = head;
                self.first[index] = null;
                self.last[index] = null;
            }
        }
        self.clear(number);
    }

    pub fn discard(self: *Pending, number: Number) void {
        self.writer.acquire();
        defer self.writer.release();
        self.discardUnderWriter(number);
    }

    pub fn close(self: *Pending) void {
        self.writer.acquire();
        defer self.writer.release();
        self.closed = 1;
        for (1..65) |number| self.discardUnderWriter(@enumFromInt(number));
    }

    pub fn destroy(self: *Pending) void {
        var chunk = self.chunks;
        while (chunk) |storage| {
            chunk = storage.next;
            storage.destroy();
        }
        clearStorage(Pending, self);
    }
};

fn numberOrZero(number: ?Number) c_int {
    return if (number) |active| @intFromEnum(active) else 0;
}

fn put(self: *Pending, info: *const Info, limit: u64) callconv(.c) Status {
    const number = Number.parse(@bitCast(@intFromEnum(info.signo))) orelse return .invalid;
    return self.put(number, info, limit);
}

fn take(self: *Pending, eligible: u64, info: *Info) callconv(.c) c_int {
    return numberOrZero(self.take(eligible, info));
}

fn peek(self: *Pending, eligible: u64, info: *Info) callconv(.c) c_int {
    return numberOrZero(self.peek(eligible, info));
}

fn bits(self: *const Pending) callconv(.c) u64 {
    return self.bits();
}

fn next(available: u64) callconv(.c) c_int {
    return numberOrZero(choose(available));
}

fn discard(self: *Pending, number: c_int) callconv(.c) void {
    self.discard(Number.parse(number) orelse return);
}

fn close(self: *Pending) callconv(.c) void {
    self.close();
}

fn destroy(self: *Pending) callconv(.c) void {
    self.destroy();
}

comptime {
    if (@sizeOf(Info) != 128 or @alignOf(Info) != 8 or @sizeOf(Pending) != 5184 or
        @offsetOf(Pending, "present") != 8 or @offsetOf(Pending, "queued") != 5168) @compileError("C signal queue layout mismatch");

    @export(&put, .{ .name = "gw_signal_pending_put" });
    @export(&take, .{ .name = "gw_signal_pending_take" });
    @export(&peek, .{ .name = "gw_signal_pending_peek" });
    @export(&bits, .{ .name = "gw_signal_pending_bits" });
    @export(&next, .{ .name = "gw_signal_pending_next" });
    @export(&discard, .{ .name = "gw_signal_pending_discard" });
    @export(&close, .{ .name = "gw_signal_pending_close" });
    @export(&destroy, .{ .name = "gw_signal_pending_destroy" });
}
