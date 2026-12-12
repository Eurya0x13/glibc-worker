//! Host-owned JNI array copies. VM calls never run while the pool is locked.
const std = @import("std");
const c = std.c;

const slot_count = 8;
const mib = 1024 * 1024;
const minimum = mib;
const maximum = 8 * mib;
const budget = 32 * mib;
const buffer_alignment = @alignOf(u64);
const Buffer = []align(buffer_alignment) u8;

const Primitive = enum {
    boolean,
    byte,
    char,
    short,
    int,
    long,
    float,
    double,

    fn element(comptime self: Primitive) type {
        return switch (self) {
            .boolean => u8,
            .byte => i8,
            .char => u16,
            .short => i16,
            .int => i32,
            .long => i64,
            .float => f32,
            .double => f64,
        };
    }
};

const Request = struct { kind: Primitive, length: i32 };
const Lease = struct { bytes: Buffer, request: Request };
const Owned = struct { index: usize, lease: Lease };
const Slot = union(enum) {
    empty,
    idle: Buffer,
    reserving: usize,
    leased: Lease,
};
const Reservation = struct { index: usize, previous: ?Buffer };
const Selection = union(enum) { reuse: Owned, allocate: Reservation, fallback };

const Snapshot = extern struct {
    hits: c_ulong = 0,
    misses: c_ulong = 0,
    fallback: c_ulong = 0,
    retained_bytes: usize = 0,
    active: c_uint = 0,
};

const Pool = struct {
    mutex: c.pthread_mutex_t = .{},
    enabled: std.atomic.Value(bool) = .init(false),
    // Published under mutex before returning a cached pointer. A caller
    // handing the pointer to another thread must also synchronize that handoff.
    leased_count: std.atomic.Value(u8) = .init(0),
    slots: [slot_count]Slot = @splat(.empty),
    stats: Snapshot = .{},

    fn lock(self: *Pool) void {
        _ = c.pthread_mutex_lock(&self.mutex);
    }

    fn unlock(self: *Pool) void {
        _ = c.pthread_mutex_unlock(&self.mutex);
    }

    fn publishLocked(self: *Pool, index: usize, lease: Lease) Owned {
        self.slots[index] = .{ .leased = lease };
        self.leased_count.store(self.leased_count.load(.monotonic) + 1, .release);
        return .{ .index = index, .lease = lease };
    }

    fn reserve(self: *Pool, request: Request, size: usize) Selection {
        self.lock();
        defer self.unlock();

        var best: ?struct { index: usize, bytes: Buffer } = null;
        var replace: ?Reservation = null;
        const available = budget - self.stats.retained_bytes;
        for (&self.slots, 0..) |*slot, index| {
            switch (slot.*) {
                .empty => {
                    if (replace == null and size <= available)
                        replace = .{ .index = index, .previous = null };
                },
                .idle => |bytes| {
                    if (bytes.len >= size and (best == null or bytes.len < best.?.bytes.len))
                        best = .{ .index = index, .bytes = bytes };
                    if (replace == null and size <= available + bytes.len)
                        replace = .{ .index = index, .previous = bytes };
                },
                .reserving, .leased => {},
            }
        }

        if (best) |entry| {
            const lease = Lease{ .bytes = entry.bytes, .request = request };
            self.stats.hits +%= 1;
            return .{ .reuse = self.publishLocked(entry.index, lease) };
        }
        if (replace) |reservation| {
            const old_size = if (reservation.previous) |bytes| bytes.len else 0;
            self.stats.retained_bytes = self.stats.retained_bytes - old_size + size;
            self.stats.misses +%= 1;
            self.slots[reservation.index] = .{ .reserving = size };
            return .{ .allocate = reservation };
        }

        self.stats.fallback +%= 1;
        return .fallback;
    }

    fn allocate(self: *Pool, request: Request, size: usize, reservation: Reservation) ?Owned {
        if (reservation.previous) |bytes| c.free(bytes.ptr);
        const memory = c.malloc(size);

        self.lock();
        defer self.unlock();
        const slot = &self.slots[reservation.index];
        std.debug.assert(slot.* == .reserving and slot.reserving == size);
        if (memory) |pointer| {
            const bytes: [*]align(buffer_alignment) u8 = @ptrCast(@alignCast(pointer));
            const lease = Lease{ .bytes = bytes[0..size], .request = request };
            return self.publishLocked(reservation.index, lease);
        }

        self.stats.retained_bytes -= size;
        self.stats.fallback +%= 1;
        slot.* = .empty;
        return null;
    }

    fn checkout(self: *Pool, request: Request, width: usize) ?Owned {
        if (request.length <= 0) return null;
        const size = @as(usize, @intCast(request.length)) * width;
        if (size < minimum or size > maximum) return null;

        return switch (self.reserve(request, size)) {
            .reuse => |owned| owned,
            .allocate => |reservation| self.allocate(request, size, reservation),
            .fallback => null,
        };
    }

    fn find(self: *Pool, pointer: ?*const anyopaque, kind: Primitive) ?Owned {
        if (self.leased_count.load(.acquire) == 0) return null;
        self.lock();
        defer self.unlock();

        for (&self.slots, 0..) |*slot, index| {
            if (slot.* != .leased) continue;
            const lease = slot.leased;
            if (lease.request.kind == kind and @as(*const anyopaque, lease.bytes.ptr) == pointer)
                return .{ .index = index, .lease = lease };
        }
        return null;
    }

    fn recycle(self: *Pool, owned: Owned) void {
        self.lock();
        defer self.unlock();

        const slot = &self.slots[owned.index];
        std.debug.assert(slot.* == .leased and slot.leased.bytes.ptr == owned.lease.bytes.ptr);
        slot.* = .{ .idle = owned.lease.bytes };
        self.leased_count.store(self.leased_count.load(.monotonic) - 1, .release);
    }

    fn snapshotLocked(self: *const Pool) Snapshot {
        var result = self.stats;
        for (&self.slots) |*slot| {
            if (slot.* == .leased or slot.* == .reserving) result.active += 1;
        }
        for (&small_slots) |*slot| {
            result.active += @intFromBool(slot.length.load(.acquire) != 0);
        }
        return result;
    }

    fn finish(self: *Pool) Snapshot {
        self.lock();
        defer self.unlock();

        for (&self.slots) |*slot| {
            if (slot.* != .idle) continue;
            const bytes = slot.idle;
            c.free(bytes.ptr);
            self.stats.retained_bytes -= bytes.len;
            slot.* = .empty;
        }
        return self.snapshotLocked();
    }
};

var pool: Pool = .{};

// Separate storage so a burst of tiny copies cannot evict a large lease.
// A positive length reserves the slot through the final Release, including
// across JNI_COMMIT or a synchronized handoff to another thread.
const small_limit = 1024;
const SmallSlot = struct {
    length: std.atomic.Value(i32) = .init(0),
    bytes: [small_limit]u8 align(64) = undefined,

    fn acquire(env: Env, length: i32) ?*SmallSlot {
        const hash = @intFromPtr(env) >> 6;
        for (0..small_slots.len) |step| {
            const slot = &small_slots[(hash + step) % small_slots.len];
            if (slot.length.load(.monotonic) == 0 and
                slot.length.cmpxchgStrong(0, length, .acquire, .monotonic) == null) return slot;
        }
        return null;
    }

    fn fromPointer(pointer: ?*const anyopaque) ?*SmallSlot {
        const offset = @intFromPtr(pointer) -% @intFromPtr(&small_slots[0].bytes);
        if (offset >= @sizeOf(@TypeOf(small_slots)) or offset % @sizeOf(SmallSlot) != 0) return null;
        return &small_slots[offset / @sizeOf(SmallSlot)];
    }
};

var small_slots: [16]SmallSlot = @splat(.{});
var small_enabled: std.atomic.Value(bool) = .init(false);

// These JNI indices are checked against both Host JNI headers by array_copy_abi.h.
const Env = *const [*]const *align(1) const anyopaque;
const Object = ?*anyopaque;
const array_length = 171;
const get_elements = 183;
const release_elements = 191;
const get_region = 199;
const set_region = 207;
const check_exception = 228;
const throw_exception = 13;
const occurred = 15;
const clear_exception = 17;
const delete_local = 23;

fn method(env: Env, index: usize, comptime Signature: type) *align(1) const Signature {
    // The VM supplies callable addresses. Impose no stronger alignment.
    return @ptrCast(env.*[index]);
}

fn hasException(env: Env) bool {
    return method(env, check_exception, fn (Env) callconv(.c) u8)(env) != 0;
}

fn Elements(comptime kind: Primitive) type {
    const T = kind.element();
    const index: usize = @intFromEnum(kind);
    return struct {
        inline fn fill(env: Env, array: Object, length: i32, pointer: [*]T, copy: ?*u8) bool {
            method(env, get_region + index, fn (Env, Object, i32, i32, [*]T) callconv(.c) void)(env, array, 0, length, pointer);
            if (hasException(env)) return false;
            if (copy) |result| result.* = 1;
            return true;
        }

        fn get(env: Env, array: Object, copy: ?*u8) callconv(.c) ?[*]T {
            if (pool.enabled.load(.acquire)) {
                const length = method(env, array_length, fn (Env, Object) callconv(.c) i32)(env, array);
                // A positive length for a valid array is unambiguous. Keep
                // the check for zero and before large-buffer allocation.
                const small = length > 0 and length < minimum / @sizeOf(T);
                if (!small and hasException(env)) return null;
                if (kind == .byte and small and length <= small_limit and small_enabled.load(.monotonic)) {
                    if (SmallSlot.acquire(env, length)) |slot| {
                        const pointer: [*]T = @ptrCast(&slot.bytes);
                        if (fill(env, array, length, pointer, copy)) return pointer;
                        slot.length.store(0, .release);
                        return null;
                    }
                }
                if (pool.checkout(.{ .kind = kind, .length = length }, @sizeOf(T))) |owned| {
                    const pointer: [*]T = @ptrCast(owned.lease.bytes.ptr);
                    if (fill(env, array, length, pointer, copy)) return pointer;
                    pool.recycle(owned);
                    return null;
                }
            }

            return method(env, get_elements + index, fn (Env, Object, ?*u8) callconv(.c) ?[*]T)(env, array, copy);
        }

        fn copyBack(env: Env, array: Object, length: i32, pointer: [*]const T) void {
            // JNI Release accepts a pending exception. ArrayRegion does not.
            const pending = method(env, occurred, fn (Env) callconv(.c) Object)(env);
            const clear = method(env, clear_exception, fn (Env) callconv(.c) void);
            if (pending != null) clear(env);
            defer if (pending) |saved| {
                if (hasException(env)) clear(env);
                _ = method(env, throw_exception, fn (Env, Object) callconv(.c) i32)(env, saved);
                method(env, delete_local, fn (Env, Object) callconv(.c) void)(env, saved);
            };

            method(env, set_region + index, fn (Env, Object, i32, i32, [*]const T) callconv(.c) void)(env, array, 0, length, pointer);
        }

        fn release(env: Env, array: Object, pointer: ?[*]T, mode: i32) callconv(.c) void {
            if (kind == .byte) {
                if (SmallSlot.fromPointer(pointer)) |slot| {
                    const length = slot.length.load(.acquire);
                    if (length != 0 and mode != 2) copyBack(env, array, length, pointer.?);
                    if (mode != 1) slot.length.store(0, .release);
                    return;
                }
            }
            if (pool.find(pointer, kind)) |entry| {
                // COMMIT keeps the lease; ABORT discards the modified copy.
                if (mode != 2) copyBack(env, array, entry.lease.request.length, pointer.?);
                if (mode != 1) pool.recycle(entry);
            } else {
                method(env, release_elements + index, fn (Env, Object, ?[*]T, i32) callconv(.c) void)(env, array, pointer, mode);
            }
        }
    };
}

fn start(use_cache: c_int, use_small: c_int) callconv(.c) void {
    small_enabled.store(use_small != 0, .monotonic);
    pool.enabled.store(use_cache != 0, .release);
    _ = c.printf("ARRAY_COPY_CACHE enabled=%d min_bytes=%u max_bytes=%u budget_bytes=%u slots=%d small_bytes=%d\n", use_cache, @as(c_uint, minimum), @as(c_uint, maximum), @as(c_uint, budget), @as(c_int, slot_count), use_small);
}

fn finish() callconv(.c) void {
    const stats = pool.finish();
    _ = c.printf("ARRAY_COPY_CACHE_FINISH hits=%lu misses=%lu fallback=%lu active=%u retained_bytes=%zu\n", stats.hits, stats.misses, stats.fallback, stats.active, stats.retained_bytes);
}

fn snapshot(output: *Snapshot) callconv(.c) void {
    pool.lock();
    defer pool.unlock();
    output.* = pool.snapshotLocked();
}

comptime {
    @export(&start, .{ .name = "fh_array_copy_start", .visibility = .hidden });
    @export(&finish, .{ .name = "fh_array_copy_finish", .visibility = .hidden });
    @export(&snapshot, .{ .name = "fh_array_copy_snapshot", .visibility = .hidden });
    for (std.enums.values(Primitive)) |kind| {
        const implementation = Elements(kind);
        @export(&implementation.get, .{ .name = "fh_get_" ++ @tagName(kind) ++ "_elements", .visibility = .hidden });
        @export(&implementation.release, .{ .name = "fh_release_" ++ @tagName(kind) ++ "_elements", .visibility = .hidden });
    }
}
