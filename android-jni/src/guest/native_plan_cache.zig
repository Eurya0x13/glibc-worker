//! Cache normalized JNI calling conventions in stable, Guest-owned slots.
const std = @import("std");
const Layout = @import("jni_layout").Plan;
const max_arguments = @typeInfo(@FieldType(Layout, "types")).array.len;
const bucket_count = 32;
const ways = 2;
const probe_count = 4;

const NativePlan = opaque {};
const Status = enum(c_int) { ready = 0, invalid = 4, ffi_failure = 5 };
const State = enum(u32) { empty, preparing, ready };

// C provides the libffi layout, including storage for the argument types
// retained by each CIF. The backing array is private to this Guest and never
// moves. Zig owns every decision about which slot the caller may use.
const Pool = extern struct {
    storage: [*]u8,
    stride: usize,
    prepare: *const fn (*NativePlan, *const Layout) callconv(.c) Status,

    fn at(self: *const Pool, index: usize) *NativePlan {
        return @ptrCast(self.storage + index * self.stride);
    }
};

const Key = struct {
    arguments: [max_arguments]u8 = undefined,
    count: u16 = undefined,
    result: u8 = undefined,

    fn matches(self: *const Key, layout: *const Layout) bool {
        return self.result == layout.result and self.count == layout.count and
            std.mem.eql(u8, self.arguments[0..self.count], layout.types[0..layout.count]);
    }

    fn copy(self: *Key, layout: *const Layout) void {
        self.count = layout.count;
        self.result = layout.result;
        @memcpy(self.arguments[0..self.count], layout.types[0..layout.count]);
    }
};

const Entry = struct {
    state: std.atomic.Value(State) = .init(.empty),
    key: Key = .{},
};

const Cache = struct {
    buckets: [bucket_count][ways]Entry = @splat(@splat(.{})),

    const Selection = union(enum) {
        cached: usize,
        reserved: struct { index: usize, entry: *Entry },
        private,
    };

    fn select(self: *Cache, layout: *const Layout) Selection {
        // The descriptor already includes a hash over the normalized types.
        // Use upper bits for an odd stride through the power-of-two table.
        var bucket = layout.hash % bucket_count;
        const stride = (layout.hash / bucket_count) | 1;
        for (0..probe_count) |_| {
            for (&self.buckets[bucket], 0..) |*entry, way| {
                const index = bucket * ways + way;
                switch (entry.state.load(.acquire)) {
                    .ready => if (entry.key.matches(layout)) return .{ .cached = index },
                    .preparing => return .private,
                    .empty => {
                        if (entry.state.cmpxchgStrong(.empty, .preparing, .seq_cst, .seq_cst) != null)
                            return .private;
                        return .{ .reserved = .{ .index = index, .entry = entry } };
                    },
                }
            }
            bucket = (bucket + stride) % bucket_count;
        }

        return .private;
    }

    fn lookup(self: *Cache, layout: *const Layout, scratch: *NativePlan, output: *?*NativePlan, pool: *const Pool) Status {
        if (layout.count > max_arguments) return .invalid;
        switch (self.select(layout)) {
            .cached => |index| output.* = pool.at(index),
            .reserved => |reservation| {
                const plan = pool.at(reservation.index);
                const status = pool.prepare(plan, layout);
                if (status != .ready) {
                    reservation.entry.state.store(.empty, .seq_cst);
                    return status;
                }

                reservation.entry.key.copy(layout);
                reservation.entry.state.store(.ready, .release);
                output.* = plan;
            },
            .private => {
                // Never wait for an interrupted builder. Reentry and full
                // buckets can both use a private CIF on the caller's stack.
                output.* = scratch;
                return pool.prepare(scratch, layout);
            },
        }

        return .ready;
    }
};

var cache: Cache = .{};

fn lookup(layout: *const Layout, scratch: *NativePlan, output: *?*NativePlan, pool: *const Pool) callconv(.c) Status {
    return cache.lookup(layout, scratch, output, pool);
}

comptime {
    if (bucket_count * ways != 64 or !std.math.isPowerOfTwo(bucket_count) or
        @sizeOf(Pool) != 24 or @offsetOf(Pool, "prepare") != 16)
        @compileError("Guest libffi plan pool C ABI");
    @export(&lookup, .{ .name = "gw_guest_native_plan_lookup", .visibility = .hidden });
}
