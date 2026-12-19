//! Epoll watch and file ownership. The caller holds the descriptor writer
//! lock and masks signals throughout mutations and native callbacks.
const std = @import("std");
const linux = std.os.linux;
const Event = linux.epoll_event;
const epoll = linux.EPOLL;

const Watch = extern struct {
    child: ?*File,
    cookie: u64,
    generation: u64,
    observed: u64,
    revision: u64,
    event: Event,
    number: c_int,
    probe: c_int,
    seen: c_int,
    disabled: c_int,

    fn sameSource(self: *const Watch, other: *const Watch) bool {
        return self.number == other.number and self.cookie == other.cookie and self.child == other.child;
    }
};

const File = extern struct {
    next: ?*File,
    watches: ?[*]Watch,
    label: i64,
    count: usize,
    capacity: usize,
    cursor: usize,
    normal_first: c_int,

    fn live(self: *File) []Watch {
        const memory = self.watches orelse return &.{};
        return memory[0..self.count];
    }

    fn reserve(self: *File, ops: *const Ops) c_int {
        if (self.count < self.capacity) return 0;
        if (self.capacity > std.math.maxInt(usize) / 2 / @sizeOf(Watch))
            return failure(.OVERFLOW);

        const capacity = if (self.capacity == 0) 8 else self.capacity * 2;
        var memory: [*]u8 = undefined;
        const status = ops.allocate(capacity * @sizeOf(Watch), &memory);
        if (status != 0) return status;

        const watches: [*]Watch = @ptrCast(@alignCast(memory));
        @memcpy(watches[0..self.count], self.live());
        if (self.watches) |old| ops.unmap(@ptrCast(old), self.capacity * @sizeOf(Watch));
        self.watches = watches;
        self.capacity = capacity;
        return 0;
    }

    fn erase(self: *File, index: usize, ops: *const Ops) void {
        const watches = self.live();
        retire(watches[index], ops);
        @memmove(watches[index .. watches.len - 1], watches[index + 1 ..]);
        self.count -= 1;

        if (self.cursor > index) self.cursor -= 1;
        if (self.cursor >= self.count) self.cursor = 0;
    }

    // Retire in reverse order, then compact once from the first gap. Every
    // live source has either a signal cookie or a child epoll. Clearing
    // both marks a retired source without allocating under the writer.
    fn prune(self: *File, child: ?*const File, ops: *const Ops) void {
        const watches = self.live();
        var first = watches.len;
        var cursor = self.cursor;
        var i = watches.len;
        while (i != 0) {
            i -= 1;
            const watch = &watches[i];
            const remove = if (child) |dead|
                watch.child == dead
            else
                watch.cookie != 0 and ops.signal_exists(watch.cookie) == 0;
            if (!remove) continue;

            retire(watch.*, ops);
            watch.child = null;
            watch.cookie = 0;
            first = i;
            if (i < self.cursor) cursor -= 1;
        }
        if (first == watches.len) return;

        var kept = first;
        for (watches[first + 1 ..]) |*watch| {
            if (watch.child == null and watch.cookie == 0) continue;
            watches[kept] = watch.*;
            kept += 1;
        }
        self.count = kept;
        self.cursor = if (cursor < kept) cursor else 0;
    }

    fn destroy(self: *File, ops: *const Ops) void {
        for (self.live()) |watch| retire(watch, ops);
        if (self.watches) |memory| ops.unmap(@ptrCast(memory), self.capacity * @sizeOf(Watch));
        ops.unmap(@ptrCast(self), @sizeOf(File));
    }
};

const Ops = extern struct {
    allocate: *const fn (usize, *[*]u8) callconv(.c) c_int,
    unmap: *const fn ([*]u8, usize) callconv(.c) void,
    close_probe: *const fn (c_int) callconv(.c) void,
    claim_label: *const fn (c_int, *i64) callconv(.c) c_int,
    present: *const fn (*const File) callconv(.c) c_int,
    signal_exists: *const fn (u64) callconv(.c) c_int,
    copy_event: *const fn (*Event, ?*const anyopaque) callconv(.c) c_int,
    update_probe: *const fn (c_int, c_int, *Watch) callconv(.c) c_int,
};

fn failure(err: linux.E) c_int {
    return -@as(c_int, @intFromEnum(err));
}

fn retire(watch: Watch, ops: *const Ops) void {
    if (watch.probe >= 0) ops.close_probe(watch.probe);
}

fn attach(head: *?*File, count: *usize, fd: c_int, out: *?*File, ops: *const Ops) callconv(.c) c_int {
    var memory: [*]u8 = undefined;
    const status = ops.allocate(@sizeOf(File), &memory);
    if (status != 0) return status;

    var label: i64 = undefined;
    const claimed = ops.claim_label(fd, &label);
    if (claimed != 0) {
        ops.unmap(memory, @sizeOf(File));
        return claimed;
    }

    const file: *File = @ptrCast(@alignCast(memory));
    file.* = std.mem.zeroes(File);
    file.label = label;
    file.next = head.*;
    head.* = file;
    _ = @atomicRmw(usize, count, .Add, 1, .release);
    out.* = file;
    return 0;
}

const Action = enum(c_int) { add = epoll.CTL_ADD, delete = epoll.CTL_DEL, modify = epoll.CTL_MOD, _ };

fn change(file: *File, revision: *u64, epfd: c_int, action: Action, input: *const Watch, user: ?*const anyopaque, ops: *const Ops) callconv(.c) c_int {
    file.prune(null, ops);
    var index: usize = 0;
    for (file.live()) |*watch| {
        if (watch.sameSource(input)) break;
        index += 1;
    }

    const exists = index < file.count;
    switch (action) {
        .add, .delete, .modify => {},
        else => return failure(.INVAL),
    }

    var source = input.*;
    if (action != .delete) {
        const status = ops.copy_event(&source.event, user);
        if (status != 0) return -status;

        const allowed = epoll.IN | epoll.OUT | epoll.ERR | epoll.HUP |
            epoll.WAKEUP | epoll.ET | epoll.EXCLUSIVE;
        const events = source.event.events;
        if (events & epoll.EXCLUSIVE != 0 and
            (action != .add or source.child != null or events & ~allowed != 0))
            return failure(.INVAL);
    }
    if (action == .add and exists) return failure(.EXIST);
    if (action != .add and !exists) return failure(.NOENT);
    if (action == .modify and file.watches.?[index].event.events & epoll.EXCLUSIVE != 0)
        return failure(.INVAL);

    if (action == .add) {
        const status = file.reserve(ops);
        if (status != 0) return status;
    } else {
        source.probe = file.watches.?[index].probe;
    }
    const status = ops.update_probe(epfd, @intFromEnum(action), &source);
    if (status != 0) return status;

    if (action == .delete) {
        file.erase(index, ops);
    } else {
        revision.* +%= 1;
        source.revision = revision.*;
        file.watches.?[index] = source;
        if (!exists) file.count += 1;
    }
    return 0;
}

fn reap(head: *?*File, count: *usize, ops: *const Ops) callconv(.c) c_int {
    var removed = false;
    var link = head;
    while (link.*) |file| {
        if (ops.present(file) != 0) {
            link = &file.next;
            continue;
        }

        link.* = file.next;
        _ = @atomicRmw(usize, count, .Sub, 1, .release);
        removed = true;
        var parent = head.*;
        while (parent) |item| : (parent = item.next) item.prune(file, ops);
        file.destroy(ops);
    }
    return @intFromBool(removed);
}

fn stop(head: *?*File, count: *usize, ops: *const Ops) callconv(.c) c_int {
    _ = reap(head, count, ops);
    var next = head.*;
    while (next) |file| : (next = file.next) {
        file.prune(null, ops);
        if (file.count != 0) return @intFromEnum(linux.E.BUSY);
    }
    while (head.*) |file| {
        head.* = file.next;
        file.destroy(ops);
    }
    @atomicStore(usize, count, 0, .release);
    return 0;
}

comptime {
    if (@sizeOf(Watch) != 72 or @offsetOf(Watch, "event") != 40 or
        @offsetOf(Watch, "number") != 40 + @sizeOf(Event) or
        @sizeOf(File) != 56 or @offsetOf(File, "cursor") != 40)
        @compileError("epoll registry C ABI");

    @export(&attach, .{ .name = "gw_epoll_registry_attach", .visibility = .hidden });
    @export(&change, .{ .name = "gw_epoll_watch_change", .visibility = .hidden });
    @export(&reap, .{ .name = "gw_epoll_registry_reap", .visibility = .hidden });
    @export(&stop, .{ .name = "gw_epoll_registry_stop", .visibility = .hidden });
}

test "batch pruning preserves reverse retirement, order and next delivery" {
    const Hooks = struct {
        var closed: u32 = 0;

        fn close(fd: c_int) callconv(.c) void {
            closed = (closed << 4) | @as(u32, @intCast(fd));
        }

        fn exists(cookie: u64) callconv(.c) c_int {
            return @intFromBool(cookie != 1);
        }
    };
    var ops: Ops = undefined;
    ops.close_probe = Hooks.close;
    ops.signal_exists = Hooks.exists;
    var child = std.mem.zeroes(File);
    inline for (.{ false, true }) |remove_child| {
        for (0..256) |bits| {
            for (0..8) |cursor| {
                var one = std.mem.zeroes([8]Watch);
                for (&one, 0..) |*watch, i| {
                    const remove = bits & (@as(usize, 1) << @intCast(i)) != 0;
                    watch.probe = @intCast(i + 1);
                    if (remove == remove_child) {
                        watch.child = &child;
                    } else {
                        watch.cookie = if (remove) 1 else 2;
                    }
                }
                var batch = one;
                var expected = std.mem.zeroes(File);
                expected.watches = &one;
                expected.count = one.len;
                expected.cursor = cursor;
                var actual = expected;
                actual.watches = &batch;
                Hooks.closed = 0;
                var index: usize = one.len;
                while (index > 0) {
                    index -= 1;
                    if (bits & (@as(usize, 1) << @intCast(index)) != 0) expected.erase(index, &ops);
                }
                const closed = Hooks.closed;
                Hooks.closed = 0;
                actual.prune(if (remove_child) &child else null, &ops);
                try std.testing.expectEqual(closed, Hooks.closed);
                try std.testing.expectEqual(expected.count, actual.count);
                try std.testing.expectEqual(expected.cursor, actual.cursor);
                for (expected.live(), actual.live()) |a, b| try std.testing.expectEqual(a.probe, b.probe);
            }
        }
    }
}
