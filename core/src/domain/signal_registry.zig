//! Process-lifetime signal recipient pages. Lookup can begin with either
//! libc's TLS, so the registry uses no libc and never reclaims mapped pages.
const linux = @import("std").os.linux;

const per_page = 16;
var pages: ?*Page = null;

// The rest of the C signal slot contains libc-dependent stack and mask
// types. This registry only accesses its fixed assembly-facing prefix.
const Slot = extern struct {
    host_tp: usize,
    host_resume: ?*anyopaque,
    exchange: ?*anyopaque,
    tid: c_long,
};

const Domain = enum(c_int) { host, guest };
const State = extern struct { busy: c_int, domain: Domain };
const Page = extern struct { next: ?*Page };
const Record = struct {
    slot: *Slot,
    state: *State,

    fn retire(self: Record) void {
        @atomicStore(c_int, &self.state.busy, 0, .seq_cst);
    }
};

const Layout = struct {
    slot_size: usize,

    fn stride(self: Layout) usize {
        return self.slot_size + @sizeOf(State);
    }

    fn pageSize(self: Layout) usize {
        return @sizeOf(Page) + per_page * self.stride();
    }

    fn state(self: Layout, slot: *Slot) *State {
        return @ptrFromInt(@intFromPtr(slot) + self.slot_size);
    }

    fn record(self: Layout, page: *Page, index: usize) Record {
        const address = @intFromPtr(page) + @sizeOf(Page) + index * self.stride();
        const slot: *Slot = @ptrFromInt(address);
        return .{ .slot = slot, .state = self.state(slot) };
    }

    fn claim(self: Layout, domain: Domain) ?Record {
        var head = @atomicLoad(?*Page, &pages, .acquire);
        var current = head;
        while (current) |page| : (current = page.next) {
            for (0..per_page) |index| {
                const item = self.record(page, index);
                if (@cmpxchgStrong(c_int, &item.state.busy, 0, 1, .seq_cst, .seq_cst) == null) {
                    item.state.domain = domain;
                    return item;
                }
            }
        }

        const prot: linux.PROT = .{ .READ = true, .WRITE = true };
        const flags: linux.MAP = .{ .TYPE = .PRIVATE, .ANONYMOUS = true };
        const address = linux.syscall6(.mmap, 0, self.pageSize(), @as(u32, @bitCast(prot)), @as(u32, @bitCast(flags)), @bitCast(@as(isize, -1)), 0);
        if (linux.errno(address) != .SUCCESS) return null;

        const page: *Page = @ptrFromInt(address);
        const item = self.record(page, 0);
        @atomicStore(c_int, &item.state.busy, 1, .seq_cst);
        item.state.domain = domain;
        while (true) {
            page.next = head;
            head = @cmpxchgWeak(?*Page, &pages, head, page, .release, .acquire) orelse break;
        }
        return item;
    }
};

const Records = struct {
    layout: Layout,
    page: ?*Page,
    index: usize = 0,

    fn begin(layout: Layout) Records {
        return .{ .layout = layout, .page = @atomicLoad(?*Page, &pages, .acquire) };
    }

    fn next(self: *Records) ?Record {
        const page = self.page orelse return null;
        const item = self.layout.record(page, self.index);
        self.index += 1;
        if (self.index == per_page) {
            self.index = 0;
            self.page = page.next;
        }
        return item;
    }
};

fn claimHost(slot_size: usize) callconv(.c) ?*Slot {
    const layout = Layout{ .slot_size = slot_size };
    const item = layout.claim(.host) orelse return null;
    return item.slot;
}

fn releaseHost(slot: *Slot, slot_size: usize) callconv(.c) void {
    const layout = Layout{ .slot_size = slot_size };
    const item = Record{ .slot = slot, .state = layout.state(slot) };
    item.retire();
}

fn lookup(tid: c_long, tp: usize, slot_size: usize) callconv(.c) ?*anyopaque {
    var records = Records.begin(.{ .slot_size = slot_size });
    while (records.next()) |item| {
        if (@atomicLoad(c_long, &item.slot.tid, .acquire) != tid) continue;
        switch (item.state.domain) {
            .host => return item.slot,
            .guest => if (item.slot.host_tp == tp) return @ptrFromInt(~@as(usize, 0)),
        }
    }
    return null;
}

fn enterGuest(tid: c_long, tp: usize, slot_size: usize) callconv(.c) c_int {
    const layout = Layout{ .slot_size = slot_size };
    const item = layout.claim(.guest) orelse return 0;
    item.slot.host_tp = tp;
    @atomicStore(c_long, &item.slot.tid, tid, .release);
    return 1;
}

fn leaveGuest(tid: c_long, tp: usize, slot_size: usize) callconv(.c) c_int {
    var records = Records.begin(.{ .slot_size = slot_size });
    while (records.next()) |item| {
        if (@atomicLoad(c_long, &item.slot.tid, .acquire) == tid and
            item.state.domain == .guest and item.slot.host_tp == tp)
        {
            @atomicStore(c_long, &item.slot.tid, 0, .release);
            item.retire();
            return 1;
        }
    }
    return 0;
}

comptime {
    if (@sizeOf(Slot) != 32 or @offsetOf(Slot, "tid") != 24 or @sizeOf(State) != 8)
        @compileError("C signal slot prefix layout mismatch");
    @export(&claimHost, .{ .name = "gw_signal_registry_claim", .visibility = .hidden });
    @export(&releaseHost, .{ .name = "gw_signal_registry_release", .visibility = .hidden });
    @export(&lookup, .{ .name = "gw_signal_registry_lookup", .visibility = .hidden });
    @export(&enterGuest, .{ .name = "gw_signal_registry_guest_enter", .visibility = .hidden });
    @export(&leaveGuest, .{ .name = "gw_signal_registry_guest_leave", .visibility = .hidden });
}
