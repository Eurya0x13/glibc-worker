//! Recipient identity and dense active membership. The caller owns recipient
//! lifetimes and serializes index changes with its existing registry writer.
const std = @import("std");
const LinuxError = std.os.linux.E;
const Target = opaque {};

const Entry = extern struct {
    // A deleted entry keeps its key to distinguish it from virgin capacity.
    key: usize,
    target: ?*Target,
};

const Mapping = extern struct {
    map: *const fn (usize, *c_int) callconv(.c) ?*anyopaque,
    unmap: *const fn (*anyopaque, usize) callconv(.c) void,

    fn allocate(self: *const Mapping, comptime T: type, count: usize, status: *c_int) ?[*]T {
        const size = std.math.mul(usize, count, @sizeOf(T)) catch {
            status.* = @intFromEnum(LinuxError.OVERFLOW);
            return null;
        };
        const memory = self.map(size, status) orelse return null;
        return @ptrCast(@alignCast(memory));
    }

    fn free(self: *const Mapping, comptime T: type, memory: ?[*]T, count: usize) void {
        if (memory) |base| self.unmap(@ptrCast(base), count * @sizeOf(T));
    }
};

const Index = extern struct {
    slots: ?[*]Entry = null,
    active: ?[*]*Target = null,
    capacity: usize = 0,
    occupied: usize = 0,
    count: usize = 0,
    active_capacity: usize = 0,

    fn hash(key: usize) usize {
        const mixed = (key ^ (key >> 30)) *% 0xbf58476d1ce4e5b9;
        const spread = (mixed ^ (mixed >> 27)) *% 0x94d049bb133111eb;
        return spread ^ (spread >> 31);
    }

    fn locate(self: *Index, key: usize) *Entry {
        const mask = self.capacity - 1;
        var index = hash(key) & mask;
        var disposable: ?*Entry = null;
        while (true) : (index = (index + 1) & mask) {
            const entry = &self.slots.?[index];
            if (entry.target == null) {
                if (entry.key == 0) return disposable orelse entry;
                if (disposable == null) disposable = entry;
            } else if (entry.key == key) {
                return entry;
            }
        }
    }

    fn reserveSlots(self: *Index, mapping: *const Mapping) c_int {
        if (self.capacity != 0 and self.occupied < self.capacity - self.capacity / 4) return 0;
        var capacity = if (self.capacity == 0) @as(usize, 16) else self.capacity;
        if (self.count >= capacity / 2) {
            capacity = std.math.mul(usize, capacity, 2) catch return @intFromEnum(LinuxError.OVERFLOW);
        }
        var status: c_int = @intFromEnum(LinuxError.NOMEM);
        const slots = mapping.allocate(Entry, capacity, &status) orelse return status;

        const previous = self.slots;
        const old_capacity = self.capacity;
        self.slots = slots;
        self.capacity = capacity;
        self.occupied = self.count;
        if (previous) |entries| {
            for (entries[0..old_capacity]) |entry| {
                if (entry.target != null) self.locate(entry.key).* = entry;
            }
        }
        mapping.free(Entry, previous, old_capacity);
        return 0;
    }

    fn reserveActive(self: *Index, mapping: *const Mapping) c_int {
        if (self.count < self.active_capacity) return 0;
        const capacity = if (self.active_capacity == 0) 16 else std.math.mul(usize, self.active_capacity, 2) catch return @intFromEnum(LinuxError.OVERFLOW);
        var status: c_int = @intFromEnum(LinuxError.NOMEM);
        const active = mapping.allocate(*Target, capacity, &status) orelse return status;

        if (self.active) |previous| {
            // Growth is serialized by the registry writer. Copy the existing
            // active order, using word accesses to avoid importing libc here.
            const old: [*]const volatile *Target = previous;
            const next: [*]volatile *Target = active;
            for (0..self.count) |i| next[i] = old[i];
        }
        mapping.free(*Target, self.active, self.active_capacity);
        self.active = active;
        self.active_capacity = capacity;
        return 0;
    }
};

fn reserve(self: *Index, mapping: *const Mapping) callconv(.c) c_int {
    const error_code = self.reserveSlots(mapping);
    return if (error_code == 0) self.reserveActive(mapping) else error_code;
}

fn find(self: *Index, key: usize) callconv(.c) ?*Target {
    return if (self.capacity == 0) null else self.locate(key).target;
}

fn insert(self: *Index, key: usize, target: *Target) callconv(.c) usize {
    const entry = self.locate(key);
    self.occupied += @intFromBool(entry.key == 0);
    entry.* = .{ .key = key, .target = target };

    const position = self.count;
    self.active.?[position] = target;
    self.count += 1;
    return position;
}

fn remove(self: *Index, key: usize, position: usize) callconv(.c) *Target {
    self.locate(key).target = null;
    self.count -= 1;
    const active = self.active.?;
    const last = active[self.count];
    active[position] = last;
    return last;
}

fn destroy(self: *Index, mapping: *const Mapping) callconv(.c) void {
    mapping.free(Entry, self.slots, self.capacity);
    mapping.free(*Target, self.active, self.active_capacity);
    self.* = .{};
}

comptime {
    if (@sizeOf(Index) != 48 or @offsetOf(Index, "count") != 32) @compileError("C target membership layout mismatch");
    @export(&reserve, .{ .name = "gw_signal_index_reserve", .visibility = .hidden });
    @export(&find, .{ .name = "gw_signal_index_find", .visibility = .hidden });
    @export(&insert, .{ .name = "gw_signal_index_insert", .visibility = .hidden });
    @export(&remove, .{ .name = "gw_signal_index_remove", .visibility = .hidden });
    @export(&destroy, .{ .name = "gw_signal_index_destroy", .visibility = .hidden });
}
