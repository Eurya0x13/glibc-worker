//! Stable continuation records on one Guest carrier while signals are blocked.
const std = @import("std");
const linux = std.os.linux;

const Kind = enum(c_int) { jump, captured, prepared };
const Stack = extern struct {
    low: usize = 0,
    size: usize = 0,

    fn contains(self: Stack, address: usize) bool {
        return address -% self.low < self.size;
    }
};

const Record = extern struct {
    buffer: ?*const anyopaque = null,
    link: ?*const anyopaque = null,
    owner: ?*anyopaque = null,
    signal: ?*anyopaque = null,
    host_guard: ?*const anyopaque = null,
    generation: u64 = 0,
    module: u64 = 0,
    sp: usize = 0,
    pc: usize = 0,
    stack: Stack = .{},
    kind: Kind = .jump,
    depth: c_int = 0,
    rpc_top: c_int = 0,

    fn sameScope(self: *const Record, other: *const Record) bool {
        return self.generation == other.generation and self.signal == other.signal and
            self.host_guard == other.host_guard and self.kind == other.kind and
            self.link == other.link and self.depth == other.depth and
            self.module == other.module and self.rpc_top == other.rpc_top;
    }
};

const Position = extern struct { sp: usize, pc: usize };
const ReadPosition = *const fn (*const anyopaque, *Position) callconv(.c) void;
const Page = struct { previous: ?*Page, records: [64]Record };
const Scope = union(enum) { frame: *anyopaque, signal: *anyopaque };

const Ledger = extern struct {
    pages: ?*Page = null,
    generation: u64 = 0,

    const Search = struct { match: ?*Record = null, empty: ?*Record = null };

    fn iterator(self: *const Ledger) Iterator {
        return .{ .page = self.pages };
    }

    fn search(self: *const Ledger, buffer: *const anyopaque) Search {
        var entries = self.iterator();
        var result: Search = .{};
        while (entries.next()) |record| {
            if (record.buffer == buffer) {
                result.match = record;
                break;
            }
            if (record.buffer == null and result.empty == null) result.empty = record;
        }
        return result;
    }

    fn appendPage(self: *Ledger) *Page {
        // Capturing from a signal handler cannot go through the GNU allocator.
        // https://man7.org/linux/man-pages/man7/signal-safety.7.html
        const address = linux.mmap(null, @sizeOf(Page), .{ .READ = true, .WRITE = true }, .{
            .TYPE = .PRIVATE,
            .ANONYMOUS = true,
        }, -1, 0);
        if (linux.errno(address) != .SUCCESS) abort();

        const page: *Page = @ptrFromInt(address);
        page.previous = self.pages;
        self.pages = page;
        return page;
    }

    fn store(self: *Ledger, record: *const Record) void {
        const result = self.search(record.buffer orelse abort());
        const slot = result.match orelse result.empty orelse &self.appendPage().records[0];
        slot.* = record.*;
    }

    fn copyMatch(self: *const Ledger, position: Position) ?*Record {
        var entries = self.iterator();
        var match: ?*Record = null;
        while (entries.next()) |record| {
            if (record.kind == .jump or record.sp != position.sp or record.pc != position.pc) continue;
            if (match) |earlier| {
                if (!earlier.sameScope(record)) return null;
            }
            match = record;
        }
        return match;
    }

    fn forget(self: *Ledger, scope: Scope, active: ?*const anyopaque) error{Active}!void {
        var entries = self.iterator();
        while (entries.next()) |record| {
            const matches = switch (scope) {
                .frame => |frame| record.owner == frame,
                .signal => |signal| record.signal == signal,
            };
            if (!matches) continue;
            if (@as(*const anyopaque, record) == active) return error.Active;
            record.* = .{};
        }
    }
};

const Iterator = struct {
    page: ?*Page,
    next_index: usize = 0,

    fn next(self: *Iterator) ?*Record {
        const page = self.page orelse return null;
        const record = &page.records[self.next_index];
        self.next_index += 1;
        if (self.next_index == page.records.len) {
            self.page = page.previous;
            self.next_index = 0;
        }
        return record;
    }
};

fn abort() noreturn {
    linux.exit_group(125);
}

fn generation(ledger: *Ledger) callconv(.c) u64 {
    ledger.generation = std.math.add(u64, ledger.generation, 1) catch abort();
    return ledger.generation;
}

fn find(ledger: *Ledger, buffer: *const anyopaque) callconv(.c) ?*Record {
    return ledger.search(buffer).match;
}

fn findContext(ledger: *Ledger, buffer: *const anyopaque, read: ReadPosition) callconv(.c) ?*Record {
    if (find(ledger, buffer)) |record| {
        if (record.kind != .jump) return record;
    }

    // A copied ucontext is equivalent only if every live matching record
    // agrees on the saved scope. The C adapter reads its actual registers.
    var position: Position = undefined;
    read(buffer, &position);
    return ledger.copyMatch(position);
}

fn publish(ledger: *Ledger, record: *const Record) callconv(.c) void {
    ledger.store(record);
}

fn forgetFrame(ledger: *Ledger, frame: *anyopaque) callconv(.c) void {
    ledger.forget(.{ .frame = frame }, null) catch unreachable;
}

fn forgetSignal(ledger: *Ledger, signal: *anyopaque, active: ?*const anyopaque) callconv(.c) void {
    ledger.forget(.{ .signal = signal }, active) catch abort();
}

fn findStack(ledger: *Ledger, pointer: usize, replacing: ?*const anyopaque) callconv(.c) Stack {
    var entries = ledger.iterator();
    while (entries.next()) |record| {
        if (record.kind == .prepared and record.buffer != replacing and record.stack.contains(pointer))
            return record.stack;
    }
    return .{};
}

fn release(ledger: *Ledger) callconv(.c) void {
    while (ledger.pages) |page| {
        ledger.pages = page.previous;
        if (linux.errno(linux.munmap(@ptrCast(page), @sizeOf(Page))) != .SUCCESS) abort();
    }
}

comptime {
    if (@sizeOf(Record) != 104 or @offsetOf(Record, "stack") != 72 or
        @offsetOf(Record, "kind") != 88 or @offsetOf(Record, "rpc_top") != 96 or
        @sizeOf(Stack) != 16 or @sizeOf(Position) != 16 or
        @sizeOf(Ledger) != 16 or @alignOf(Ledger) != 8)
        @compileError("Guest jump records C ABI");

    @export(&generation, .{ .name = "gw_guest_jump_generation", .visibility = .hidden });
    @export(&find, .{ .name = "gw_guest_jump_find", .visibility = .hidden });
    @export(&findContext, .{ .name = "gw_guest_jump_find_context", .visibility = .hidden });
    @export(&publish, .{ .name = "gw_guest_jump_publish", .visibility = .hidden });
    @export(&forgetFrame, .{ .name = "gw_guest_jump_forget_frame", .visibility = .hidden });
    @export(&forgetSignal, .{ .name = "gw_guest_jump_forget_signal", .visibility = .hidden });
    @export(&findStack, .{ .name = "gw_guest_jump_find_stack", .visibility = .hidden });
    @export(&release, .{ .name = "gw_guest_jump_release", .visibility = .hidden });
}

fn readTestPosition(buffer: *const anyopaque, output: *Position) callconv(.c) void {
    const position: *const Position = @ptrCast(@alignCast(buffer));
    output.* = position.*;
}

fn unexpectedPosition(_: *const anyopaque, _: *Position) callconv(.c) void {
    unreachable;
}

test "stable pages and generation survive frame retirement" {
    var ledger: Ledger = .{};
    defer release(&ledger);

    var first_owner: u8 = 0;
    var second_owner: u8 = 0;
    var addresses: [95]u8 = @splat(0);
    const first_generation = generation(&ledger);
    const second_generation = generation(&ledger);
    for (&addresses, 0..) |*buffer, index| {
        const record = Record{
            .buffer = buffer,
            .owner = if (index == 0) &first_owner else &second_owner,
            .generation = if (index == 0) first_generation else second_generation,
        };
        publish(&ledger, &record);
    }

    const old = find(&ledger, &addresses[0]).?;
    try std.testing.expectEqual(first_generation, old.generation);
    try std.testing.expectEqual(second_generation, find(&ledger, &addresses[94]).?.generation);
    forgetFrame(&ledger, &second_owner);
    try std.testing.expect(find(&ledger, &addresses[94]) == null);
    try std.testing.expect(find(&ledger, &addresses[0]) == old);

    release(&ledger);
    try std.testing.expect(ledger.pages == null);
    try std.testing.expectEqual(second_generation + 1, generation(&ledger));
}

test "copied context resolves only unambiguous live scopes" {
    var ledger: Ledger = .{};
    defer release(&ledger);

    var frame: u8 = 0;
    var signal: u8 = 0;
    var first = Position{ .sp = 42, .pc = 73 };
    var second = first;
    var copy = first;
    var capture = Record{
        .buffer = &first,
        .kind = .captured,
        .owner = &frame,
        .signal = &signal,
        .sp = first.sp,
        .pc = first.pc,
        .generation = generation(&ledger),
    };
    publish(&ledger, &capture);
    const original = findContext(&ledger, &first, unexpectedPosition).?;
    try std.testing.expect(findContext(&ledger, &copy, readTestPosition) == original);

    capture.buffer = &second;
    publish(&ledger, &capture);
    try std.testing.expect(findContext(&ledger, &copy, readTestPosition) != null);
    capture.generation = generation(&ledger);
    publish(&ledger, &capture);
    try std.testing.expect(findContext(&ledger, &copy, readTestPosition) == null);
    try std.testing.expect(findContext(&ledger, &first, unexpectedPosition) == original);
    try std.testing.expectError(error.Active, ledger.forget(.{ .signal = &signal }, original));
    forgetSignal(&ledger, &signal, null);
    try std.testing.expect(findContext(&ledger, &copy, readTestPosition) == null);
}

test "replacing a prepared context excludes its old stack" {
    var ledger: Ledger = .{};
    defer release(&ledger);

    var buffer: u8 = 0;
    const prepared = Record{ .buffer = &buffer, .kind = .prepared, .stack = .{ .low = 100, .size = 10 } };
    publish(&ledger, &prepared);
    try std.testing.expectEqual(prepared.stack, findStack(&ledger, 109, null));
    try std.testing.expectEqual(Stack{}, findStack(&ledger, 110, null));
    try std.testing.expectEqual(Stack{}, findStack(&ledger, 109, &buffer));
}
