//! Order the two-phase Guest close and keep the earliest Java exception alive
//! through cleanup. The C adapter acquires and releases the JNI frame.
const Phase = enum(c_int) {
    complete,
    prepare,
    unbind,
    check,
    elf,
    release,
};

const Hook = extern struct {
    module: *u64,
    unbind_failed: *c_int,
    command_error: *const c_int,
};

const Context = *anyopaque;
const Exception = *anyopaque;
const Operations = extern struct {
    quarantined: *const fn () callconv(.c) c_int,
    step: *const fn (Context, u64, Phase) callconv(.c) c_int,
    take_exception: *const fn (Context) callconv(.c) ?Exception,
    discard_exception: *const fn (Context, Exception) callconv(.c) void,
    restore_exception: *const fn (Context, ?Exception) callconv(.c) void,
    finish: *const fn (Context, Phase) callconv(.c) c_int,
};

const Transaction = struct {
    context: Context,
    module: u64,
    hook: *const Hook,
    ops: *const Operations,
    pending: ?Exception = null,

    fn unloadHookFailedToUnbind(self: *const Transaction) bool {
        const saved_module = self.hook.module.*;
        const saved_failure = self.hook.unbind_failed.*;
        self.hook.module.* = self.module;
        self.hook.unbind_failed.* = 0;
        defer {
            self.hook.unbind_failed.* = saved_failure;
            self.hook.module.* = saved_module;
        }

        _ = self.step(.prepare);
        return self.hook.unbind_failed.* != 0;
    }

    fn step(self: *const Transaction, phase: Phase) bool {
        return self.ops.step(self.context, self.module, phase) != 0;
    }

    fn quarantined(self: *const Transaction) bool {
        return self.ops.quarantined() != 0;
    }

    fn withdraw(self: *Transaction) Phase {
        if (self.quarantined()) return .prepare;
        const hook_unbind_failed = self.unloadHookFailedToUnbind();
        self.withholdException();
        if (hook_unbind_failed) return .unbind;
        if (self.hook.command_error.* != 0 or self.quarantined()) return .prepare;

        // VM entries must be withdrawn and native trampolines must be idle
        // while the Guest image still exists.
        if (self.quarantined() or !self.step(.unbind)) return .unbind;
        if (self.quarantined() or !self.step(.check)) return .check;
        if (self.quarantined()) return .elf;

        _ = self.step(.elf);
        self.withholdException();
        if (self.hook.command_error.* != 0) return .elf;
        if (self.quarantined() or !self.step(.release)) return .release;
        return .complete;
    }

    fn withholdException(self: *Transaction) void {
        const next = self.ops.take_exception(self.context) orelse return;
        if (self.pending == null) {
            self.pending = next;
        } else {
            self.ops.discard_exception(self.context, next);
        }
    }
};

fn run(context: Context, module: u64, hook: *const Hook, ops: *const Operations) callconv(.c) c_int {
    var transaction = Transaction{ .context = context, .module = module, .hook = hook, .ops = ops };
    defer ops.restore_exception(context, transaction.pending);
    return ops.finish(context, transaction.withdraw());
}

comptime {
    @export(&run, .{ .name = "gw_host_close_transaction", .visibility = .hidden });
}
