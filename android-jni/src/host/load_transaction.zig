//! Own the Host frame and the first pending Java exception during a
//! provisional Guest load. JNI and image calls remain C ABI adapters.
const jni_err: c_int = -1;

const Frame = extern struct {
    module: u64,
    local_depth: c_int,
};

const Step = enum(c_int) {
    commit,
    stop_admission,
    unbind,
    retire_bindings,
    abort,
    sweep,
    copy_rollback_error,
};

const Operations = extern struct {
    enter: *const fn (*anyopaque, *Frame) callconv(.c) c_int,
    leave: *const fn (*anyopaque, *const Frame) callconv(.c) void,
    open: *const fn (*anyopaque) callconv(.c) c_int,
    step: *const fn (*anyopaque, Step) callconv(.c) c_int,
    is_quarantined: *const fn () callconv(.c) c_int,
    reject: *const fn (*anyopaque) callconv(.c) void,
    quarantine: *const fn (*anyopaque, ?[*:0]const u8, c_int) callconv(.c) void,
    take_exception: *const fn (*anyopaque) callconv(.c) ?*anyopaque,
    discard_exception: *const fn (*anyopaque, *anyopaque) callconv(.c) void,
    restore_exception: *const fn (*anyopaque, *anyopaque) callconv(.c) void,
};

const Transaction = struct {
    context: *anyopaque,
    operations: *const Operations,

    fn step(self: Transaction, phase: Step) bool {
        return self.operations.step(self.context, phase) != 0;
    }

    fn isQuarantined(self: Transaction) bool {
        return self.operations.is_quarantined() != 0;
    }

    fn retainAfterFailure(self: Transaction, reason: [:0]const u8) void {
        self.operations.quarantine(self.context, reason.ptr, 1);
    }

    fn rollback(self: Transaction) void {
        if (!self.step(.stop_admission)) {
            if (!self.isQuarantined()) {
                self.retainAfterFailure("Guest rollback lost initialization ownership");
            }
            return;
        }

        const ops = self.operations;
        var first = ops.take_exception(self.context);
        defer if (first) |exception| ops.restore_exception(self.context, exception);

        if (!self.step(.unbind)) {
            self.retainAfterFailure("Load rollback cannot unregister VM entries; resources retained; discard process");
            return;
        }
        if (!self.step(.retire_bindings)) {
            self.retainAfterFailure("Load rollback cannot retire private native bindings");
            return;
        }

        const aborted = self.step(.abort);
        if (ops.take_exception(self.context)) |exception| {
            if (first == null) {
                first = exception;
            } else {
                ops.discard_exception(self.context, exception);
            }
        }
        if (!aborted) {
            self.retainAfterFailure("Guest rollback failed; resources retained; discard process");
            return;
        }
        _ = self.step(.sweep);
    }
};

fn run(context: *anyopaque, ops: *const Operations) callconv(.c) c_int {
    var frame: Frame = undefined;
    if (ops.enter(context, &frame) == 0) return jni_err;
    defer ops.leave(context, &frame);

    const transaction = Transaction{ .context = context, .operations = ops };
    const version = ops.open(context);
    if (version != jni_err) {
        if (transaction.step(.commit)) return version;
        ops.quarantine(context, "Guest commit failed; resources retained; discard process", 0);
        return jni_err;
    }

    if (transaction.isQuarantined()) {
        ops.quarantine(context, null, 0);
        return jni_err;
    }
    ops.reject(context);
    transaction.rollback();
    _ = transaction.step(.copy_rollback_error);
    return jni_err;
}

comptime {
    @export(&run, .{ .name = "gw_host_load_transaction", .visibility = .hidden });
}
