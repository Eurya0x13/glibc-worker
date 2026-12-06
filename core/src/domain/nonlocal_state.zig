//! Owns captures and pending transfers on a single masked Host thread.
const linux = @import("std").os.linux;
const Scope = opaque {};

// The C adapter supplies the offset past the platform's opaque signal buffer.
const ScopeState = extern struct {
    previous: ?*Scope,
    captures: ?*Checkpoint,
    generation: u64,
    guarded: c_int,
};

const Checkpoint = extern struct {
    buffer: ?*const anyopaque = null,
    scope: ?*Scope = null,
    next: ?*Checkpoint = null,
    owner_link: ?*volatile ?*Checkpoint = null,
    generation: u64 = 0,
    sp: usize = 0,
    pc: usize = 0,
    kind: c_uint = 0,
    guarded: c_int = 0,

    fn unlink(record: *Checkpoint) void {
        const owner = record.owner_link orelse return;
        owner.* = record.next;
        if (record.next) |next| next.owner_link = owner;
    }
};

const Transfer = extern struct {
    kind: c_uint = 0,
    buffer: ?*anyopaque = null,
    value: c_int = 0,
    restore: ?*const fn (?*anyopaque, c_int) callconv(.c) void = null,
    resume_fn: ?*const fn (?*anyopaque) callconv(.c) void = null,
    target: ?*Scope = null,
    target_generation: u64 = 0,
    mask: u64 = 0,
    jump_sp: usize = 0,
};

const Page = extern struct {
    previous: ?*Page,
    records: [64]Checkpoint,
};

const context_capture = 3;

const State = struct {
    current: ?*Scope = null,
    generation: u64 = 0,
    pages: ?*Page = null,
    finished: bool = false,
    transfer: Transfer = .{},

    fn find(self: *const State, buffer: *const anyopaque, free: *?*Checkpoint) ?*Checkpoint {
        var page = self.pages;
        while (page) |p| : (page = p.previous) {
            for (&p.records) |*record| {
                if (record.buffer == buffer) return record;
                if (record.buffer == null and free.* == null) free.* = record;
            }
        }
        return null;
    }

    fn vacant(self: *State, buffer: *const anyopaque) *Checkpoint {
        var free: ?*Checkpoint = null;
        if (self.find(buffer, &free)) |record| return record;
        if (free) |record| return record;

        // Kernel allocation also works when a signal interrupted an allocator.
        const address = linux.mmap(null, @sizeOf(Page), .{ .READ = true, .WRITE = true }, .{
            .TYPE = .PRIVATE,
            .ANONYMOUS = true,
        }, -1, 0);
        if (linux.errno(address) != .SUCCESS) abort();
        const new: *Page = @ptrFromInt(address);
        new.previous = self.pages;
        self.pages = new;
        return &new.records[0];
    }

    fn reachable(self: *const State, target: ?*const Scope, offset: usize) bool {
        var scope = self.current;
        while (scope != target) {
            const fields = scopeState(scope orelse return false, offset);
            if (fields.guarded != 0) return false;
            scope = fields.previous;
        }
        return true;
    }

    fn live(self: *const State, record: *const Checkpoint, offset: usize) bool {
        if (!self.reachable(record.scope, offset)) return false;
        const scope = record.scope orelse return true;
        const fields = scopeState(scope, offset);
        return fields.generation == record.generation and fields.guarded == record.guarded;
    }
};

threadlocal var state: State = .{};

fn scopeState(scope: *const Scope, offset: usize) *volatile ScopeState {
    return @ptrFromInt(@intFromPtr(scope) + offset);
}

fn abort() noreturn {
    linux.exit_group(125);
}

fn enter(scope: *Scope, offset: usize) callconv(.c) void {
    state.generation +%= 1;
    if (state.generation == 0) abort();

    const fields = scopeState(scope, offset);
    fields.previous = state.current;
    fields.captures = null;
    fields.generation = state.generation;
    fields.guarded = 0;
    state.current = scope;
}

fn leave(scope: *Scope, offset: usize) callconv(.c) void {
    if (state.current != scope) abort();
    const fields = scopeState(scope, offset);
    while (fields.captures) |record| {
        record.unlink();
        record.* = .{};
    }
    state.current = fields.previous;
    fields.generation = 0;
}

fn current() callconv(.c) ?*Scope {
    return state.current;
}

fn select(from: ?*Scope, to: ?*Scope, offset: usize) callconv(.c) c_int {
    const destination = to orelse return @intFromEnum(linux.E.BUSY);
    if (state.current != from or scopeState(destination, offset).generation == 0 or
        state.transfer.kind != 0)
        return @intFromEnum(linux.E.BUSY);
    state.current = destination;
    return 0;
}

fn finish() callconv(.c) c_int {
    if (state.current != null or state.transfer.kind != 0) return @intFromEnum(linux.E.BUSY);
    while (state.pages) |page| {
        const previous = page.previous;
        const err = linux.errno(linux.munmap(@ptrCast(page), @sizeOf(Page)));
        if (err != .SUCCESS) return @intFromEnum(err);
        state.pages = previous;
    }
    state.finished = true;
    return 0;
}

fn capture(buffer: *anyopaque, kind: c_uint, sp: usize, pc: usize, offset: usize) callconv(.c) void {
    if (state.finished and state.current == null) return;
    if (kind == 0 and @intFromPtr(buffer) == @intFromPtr(state.current)) return;

    const record = state.vacant(buffer);
    record.unlink();
    record.* = .{
        .buffer = buffer,
        .scope = state.current,
        .kind = @min(kind, context_capture),
        .sp = sp,
        .pc = pc,
    };
    if (state.current) |scope| {
        const fields = scopeState(scope, offset);
        record.generation = fields.generation;
        record.guarded = fields.guarded;
        record.next = fields.captures;
        if (record.next) |next| next.owner_link = &record.next;
        record.owner_link = &fields.captures;
        fields.captures = record;
    }
}

fn lookup(buffer: *const anyopaque) callconv(.c) ?*const Checkpoint {
    var unused_free: ?*Checkpoint = null;
    return state.find(buffer, &unused_free);
}

fn context(buffer: *const anyopaque, sp: usize, pc: usize, offset: usize) callconv(.c) ?*const Checkpoint {
    if (lookup(buffer)) |record| {
        if (record.kind == context_capture) return record;
    }

    var match: ?*const Checkpoint = null;
    var page = state.pages;
    while (page) |p| : (page = p.previous) {
        for (&p.records) |*record| {
            if (record.kind != context_capture or record.sp != sp or record.pc != pc or
                !state.live(record, offset)) continue;
            if (match) |old| {
                if (old.scope != record.scope or old.generation != record.generation) return null;
            }
            match = record;
        }
    }
    return match;
}

fn reachable(scope: ?*const Scope, offset: usize) callconv(.c) c_int {
    return @intFromBool(state.reachable(scope, offset));
}

fn live(record: *const Checkpoint, offset: usize) callconv(.c) c_int {
    return @intFromBool(state.live(record, offset));
}

fn pending() callconv(.c) c_int {
    return @intFromBool(state.transfer.kind != 0);
}

fn suspendTransfer(saved: *Transfer) callconv(.c) void {
    saved.* = state.transfer;
    state.transfer = .{};
}

fn restore(saved: *const Transfer) callconv(.c) void {
    if (state.transfer.kind != 0) abort();
    state.transfer = saved.*;
}

fn take(saved: *Transfer, offset: usize) callconv(.c) c_int {
    if (state.current != state.transfer.target) return 0;
    if (state.current) |scope| {
        if (scopeState(scope, offset).generation != state.transfer.target_generation) return 0;
    }
    suspendTransfer(saved);
    return 1;
}

comptime {
    @export(&enter, .{ .name = "gw_nonlocal_state_enter", .visibility = .hidden });
    @export(&leave, .{ .name = "gw_nonlocal_state_leave", .visibility = .hidden });
    @export(&current, .{ .name = "gw_nonlocal_state_current", .visibility = .hidden });
    @export(&select, .{ .name = "gw_nonlocal_state_select", .visibility = .hidden });
    @export(&finish, .{ .name = "gw_nonlocal_state_finish", .visibility = .hidden });
    @export(&capture, .{ .name = "gw_nonlocal_state_capture", .visibility = .hidden });
    @export(&lookup, .{ .name = "gw_nonlocal_state_lookup", .visibility = .hidden });
    @export(&context, .{ .name = "gw_nonlocal_state_context", .visibility = .hidden });
    @export(&reachable, .{ .name = "gw_nonlocal_state_reachable", .visibility = .hidden });
    @export(&live, .{ .name = "gw_nonlocal_state_live", .visibility = .hidden });
    @export(&pending, .{ .name = "gw_nonlocal_state_pending", .visibility = .hidden });
    @export(&suspendTransfer, .{ .name = "gw_nonlocal_state_suspend", .visibility = .hidden });
    @export(&restore, .{ .name = "gw_nonlocal_state_restore", .visibility = .hidden });
    @export(&take, .{ .name = "gw_nonlocal_state_take", .visibility = .hidden });
}
