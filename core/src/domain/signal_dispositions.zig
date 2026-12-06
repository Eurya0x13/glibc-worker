//! Owns mapped disposition generations under the signal router's writer.
//! The libc adapter owns kernel actions, execution and the quiescence proof.
const Record = extern struct {
    next: ?*Record,
    entry: ?*anyopaque,
    entry_size: usize,
    prefix_mask: u64,
    guarded: c_int,
    ordinary: c_int,
    exposed_context: c_int,

    fn mayRetire(record: *const Record, online: bool, native_mask: u64) bool {
        if (!online or record.entry == null or record.guarded != 0) return true;
        return record.ordinary != 0 and record.exposed_context == 0 and
            record.prefix_mask & native_mask == native_mask;
    }
};

const Generations = extern struct {
    live: ?*Record,
    frozen: ?*Record,
    retained: c_uint,

    fn prepend(self: *Generations, record: *Record) void {
        record.next = self.live;
        self.live = record;
    }
};

fn keep(self: *Generations, record: *Record) callconv(.c) void {
    self.prepend(record);
    _ = @atomicRmw(c_uint, &self.retained, .Add, 1, .monotonic);
}

fn published(record: *const Record, slots: []?*Record) bool {
    for (slots) |*slot| {
        if (@atomicLoad(?*Record, slot, .acquire) == record) return true;
    }
    return false;
}

fn detach(self: *Generations, slots_base: [*]?*Record, count: usize, enabled: c_int, online: c_int, native_mask: u64) callconv(.c) ?*Record {
    const slots = slots_base[0..count];
    var batch: ?*Record = null;
    var link = &self.live;
    while (link.*) |record| {
        if ((enabled != 0 and published(record, slots)) or
            !record.mayRetire(online != 0, native_mask))
        {
            link = &record.next;
            continue;
        }

        link.* = record.next;
        record.next = batch;
        batch = record;
    }

    if (enabled == 0 and online == 0) {
        for (slots) |*slot| @atomicStore(?*Record, slot, null, .monotonic);
    }
    return batch;
}

fn thaw(self: *Generations, error_code: c_int) callconv(.c) ?*Record {
    var batch = self.frozen;
    self.frozen = null;
    var link = &batch;
    while (link.*) |record| {
        if (error_code == 0 and record.exposed_context == 0) {
            link = &record.next;
            continue;
        }
        link.* = record.next;
        self.prepend(record);
    }
    return batch;
}

fn reclaim(self: *Generations, batch: ?*Record, record_size: usize, unmap: *const fn (*anyopaque, usize) callconv(.c) c_long) callconv(.c) c_uint {
    var count: c_uint = 0;
    var retired = batch;
    while (retired) |record| {
        retired = record.next;
        if (record.entry) |entry| {
            if (unmap(entry, record.entry_size) != 0) {
                self.prepend(record);
                continue;
            }
            record.entry = null;
        }

        if (unmap(record, record_size) != 0) {
            self.prepend(record);
            continue;
        }
        count += 1;
    }

    _ = @atomicRmw(c_uint, &self.retained, .Sub, count, .monotonic);
    return count;
}

comptime {
    @export(&keep, .{ .name = "gw_signal_dispositions_keep", .visibility = .hidden });
    @export(&detach, .{ .name = "gw_signal_dispositions_detach", .visibility = .hidden });
    @export(&thaw, .{ .name = "gw_signal_dispositions_thaw", .visibility = .hidden });
    @export(&reclaim, .{ .name = "gw_signal_dispositions_reclaim", .visibility = .hidden });
}
