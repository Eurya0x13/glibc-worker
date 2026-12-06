//! Bridge image ownership. The GNU loader owns maps and dependency lifetimes.
const slot_count = 64;
const handle_tag = 0x474c;
const mapped_bit = @as(u64, 1) << 40;

const Handle = struct {
    raw: u64,
    index: usize,

    const Bits = packed struct(u64) {
        slot: u8,
        generation: u32,
        reserved: u8,
        tag: u16,
    };

    fn decode(raw: u64) ?Handle {
        const bits: Bits = @bitCast(raw);
        if (bits.tag != handle_tag or bits.slot == 0 or bits.slot > slot_count or
            bits.reserved != 0 or bits.generation == 0) return null;
        return .{ .raw = raw, .index = bits.slot - 1 };
    }
};

const Load = *const fn (*anyopaque, ?*anyopaque) callconv(.c) c_int;
const Unload = *const fn (*anyopaque, ?*anyopaque) callconv(.c) void;

const Mapping = extern struct {
    handle: *anyopaque,
    map: ?*anyopaque,
    serial: u64,
};

const Hooks = extern struct { load: ?Load = null, unload: ?Unload = null };
const Image = struct { mapping: Mapping, hooks: Hooks = .{} };
const UnloadAction = enum(c_int) { invalid, skip, invoke };

const Phase = union(enum) {
    vacant,
    opening,
    reserved,
    mapped: Mapping,
    provisional: Image,
    committed: Image,
    unload_prepared: Image,
    closing: ?Image,
    retained: ?Image,

    fn image(self: Phase) ?Image {
        return switch (self) {
            .vacant, .opening, .reserved => null,
            .mapped => |mapping| .{ .mapping = mapping },
            .provisional, .committed, .unload_prepared => |loaded| loaded,
            .closing, .retained => |loaded| loaded,
        };
    }

    fn canRun(self: Phase) bool {
        return switch (self) {
            .mapped, .provisional, .committed, .unload_prepared => true,
            else => false,
        };
    }
};

const Slot = struct {
    id: u64 = 0,
    phase: Phase = .vacant,

    fn assign(self: *Slot, handle: Handle, next: Phase) void {
        self.* = .{ .id = handle.raw, .phase = next };
        @atomicStore(u64, &views[handle.index], self.id | if (next.canRun()) mapped_bit else 0, .release);
    }

    fn clear(self: *Slot, handle: Handle) void {
        self.* = .{};
        @atomicStore(u64, &views[handle.index], 0, .release);
    }
};

// C serializes mutations and passes read-only snapshots to GNU libc and JNI.
var slots: [slot_count]Slot = @splat(.{});
var views: [slot_count]u64 = @splat(0);

fn lookup(id: Handle) ?*Slot {
    const slot = &slots[id.index];
    return if (slot.id == id.raw) slot else null;
}

fn reserve(raw: u64) callconv(.c) c_int {
    const id = Handle.decode(raw) orelse return 0;
    const slot = &slots[id.index];
    if (slot.phase != .vacant) return 0;

    slot.assign(id, .opening);
    return 1;
}

fn recordMapping(raw: u64, mapping: ?*const Mapping) callconv(.c) void {
    // No other transition is admitted while the caller runs dlopen.
    const id = Handle.decode(raw) orelse unreachable;
    const slot = lookup(id) orelse unreachable;
    if (slot.phase != .opening) unreachable;

    slot.assign(id, if (mapping) |found| .{ .mapped = found.* } else .reserved);
}

fn recordHooks(raw: u64, hooks: *const Hooks) callconv(.c) c_int {
    const id = Handle.decode(raw) orelse return 0;
    const slot = lookup(id) orelse return 0;
    const mapping = switch (slot.phase) {
        .mapped => |mapping| mapping,
        else => return 0,
    };
    slot.phase = .{ .provisional = .{ .mapping = mapping, .hooks = hooks.* } };
    return 1;
}

fn imageHandle(raw: u64, output: *?*anyopaque) callconv(.c) c_int {
    output.* = null;
    const id = Handle.decode(raw) orelse return 0;
    const slot = lookup(id) orelse return 0;
    switch (slot.phase) {
        .closing, .retained => return 0,
        else => if (slot.phase.image()) |image| {
            output.* = image.mapping.handle;
        },
    }
    return 1;
}

fn loadHook(raw: u64, output: *?Load) callconv(.c) c_int {
    output.* = null;
    const id = Handle.decode(raw) orelse return 0;
    const slot = lookup(id) orelse return 0;
    if (slot.phase != .provisional) return 0;

    output.* = slot.phase.provisional.hooks.load;
    return 1;
}

fn commit(raw: u64) callconv(.c) c_int {
    const id = Handle.decode(raw) orelse return 0;
    const slot = lookup(id) orelse return 0;
    if (slot.phase != .provisional) return 0;

    slot.phase = .{ .committed = slot.phase.provisional };
    return 1;
}

fn prepareUnload(raw: u64, legacy: c_int, output: *?Unload) callconv(.c) UnloadAction {
    output.* = null;
    const id = Handle.decode(raw) orelse return .invalid;
    const slot = lookup(id) orelse return .invalid;
    const image = switch (slot.phase) {
        .committed => |image| image,
        .provisional => |image| if (legacy != 0) image else return .invalid,
        .mapped => |mapping| if (legacy != 0) Image{ .mapping = mapping } else return .invalid,
        .reserved, .unload_prepared => return if (legacy != 0) .skip else .invalid,
        else => return .invalid,
    };
    slot.phase = .{ .unload_prepared = image };
    output.* = image.hooks.unload;
    return .invoke;
}

fn beginClose(raw: u64, output: *?*anyopaque) callconv(.c) c_int {
    output.* = null;
    const id = Handle.decode(raw) orelse return 0;
    const slot = lookup(id) orelse return 0;
    switch (slot.phase) {
        .opening, .closing, .retained => return 0,
        else => {},
    }
    const image = slot.phase.image();
    if (image) |loaded| output.* = loaded.mapping.handle;
    slot.assign(id, .{ .closing = image });
    return 1;
}

fn finishClose(raw: u64, closed: c_int) callconv(.c) void {
    const id = Handle.decode(raw) orelse unreachable;
    const slot = lookup(id) orelse unreachable;
    const image = slot.phase.closing;
    if (closed != 0) {
        slot.clear(id);
    } else {
        slot.phase = .{ .retained = image };
    }
}

fn provider(map: *const anyopaque, serial: u64) callconv(.c) u64 {
    // Match both loader identity fields. A reused link_map address alone
    // cannot authorize a call into a later generation of that image.
    for (&slots) |*slot| {
        const image = slot.phase.image() orelse continue;
        if (image.mapping.map == map and image.mapping.serial == serial) return slot.id;
    }
    return 0;
}

comptime {
    if (@sizeOf(Mapping) != 24 or @offsetOf(Mapping, "serial") != 16 or @sizeOf(Hooks) != 16)
        @compileError("Guest image snapshot C ABI");
    @export(&views, .{ .name = "gw_guest_image_views", .visibility = .hidden });
    @export(&reserve, .{ .name = "gw_guest_image_reserve", .visibility = .hidden });
    @export(&recordMapping, .{ .name = "gw_guest_image_record_mapping", .visibility = .hidden });
    @export(&recordHooks, .{ .name = "gw_guest_image_record_hooks", .visibility = .hidden });
    @export(&imageHandle, .{ .name = "gw_guest_image_handle", .visibility = .hidden });
    @export(&loadHook, .{ .name = "gw_guest_image_load_hook", .visibility = .hidden });
    @export(&commit, .{ .name = "gw_guest_image_commit", .visibility = .hidden });
    @export(&prepareUnload, .{ .name = "gw_guest_image_prepare_unload", .visibility = .hidden });
    @export(&beginClose, .{ .name = "gw_guest_image_begin_close", .visibility = .hidden });
    @export(&finishClose, .{ .name = "gw_guest_image_finish_close", .visibility = .hidden });
    @export(&provider, .{ .name = "gw_guest_image_provider", .visibility = .hidden });
}
