//! One process-wide loader session. C holds the module mutex across these
//! state transitions and keeps transport and observer calls in their scopes.
const Phase = enum { unconfigured, configured, ready, stopped };

const Admission = enum(c_int) {
    admitted,
    quarantined,
    not_ready,
    busy,
    stale,
    scope_held,
    scope_would_wait,
    self_active,
    stopped,
};

extern fn gw_module_is_quarantined() c_int;
extern fn gw_module_has_slots() c_int;
extern fn gw_module_state(u64) c_int;
extern fn gw_module_pin(u64) c_int;

const CloseConflict = enum(c_int) { allowed, held, would_wait };
extern fn gw_module_close_conflict(u64) CloseConflict;

const module_live: c_int = 2; // GW_MODULE_LIVE

const Lifecycle = struct {
    phase: Phase = .unconfigured,
    in_flight: c_uint = 0,
    last_handle: u64 = 0,

    fn quarantine() bool {
        return gw_module_is_quarantined() != 0;
    }

    fn configure(self: *Lifecycle) Admission {
        if (quarantine()) return .quarantined;
        if (self.phase != .unconfigured) return .busy;
        self.phase = .configured;
        return .admitted;
    }

    fn activate(self: *Lifecycle) Admission {
        if (quarantine()) return .quarantined;
        if (self.phase != .configured) return .not_ready;
        self.phase = .ready;
        return .admitted;
    }

    fn stop(self: *Lifecycle) Admission {
        if (quarantine()) return .quarantined;
        if (self.phase != .configured and self.phase != .ready) return .not_ready;
        if (self.in_flight != 0 or gw_module_has_slots() != 0) return .busy;
        self.phase = .stopped;
        return .admitted;
    }

    fn beginOpen(self: *Lifecycle) Admission {
        if (quarantine()) return .quarantined;
        if (self.phase != .ready) return .not_ready;
        self.in_flight +%= 1;
        return .admitted;
    }

    fn allowClose(self: *const Lifecycle, id: u64) Admission {
        if (quarantine()) return .quarantined;
        if (self.phase != .ready or gw_module_state(id) != module_live) return .stale;
        return .admitted;
    }

    fn closeScope(id: u64) Admission {
        return switch (gw_module_close_conflict(id)) {
            .allowed => .admitted,
            .held => .scope_held,
            .would_wait => .scope_would_wait,
        };
    }

    fn beginCloseProbe(self: *Lifecycle, id: u64) Admission {
        const allowed = self.allowClose(id);
        if (allowed != .admitted) return allowed;
        const scope = closeScope(id);
        if (scope != .admitted) return scope;

        // Keep config alive across current_module even if another thread
        // closes the final image while that callback is running.
        self.in_flight +%= 1;
        return .admitted;
    }
};

var lifecycle: Lifecycle = .{};

fn configure() callconv(.c) Admission {
    return lifecycle.configure();
}

fn activate() callconv(.c) Admission {
    return lifecycle.activate();
}

fn stop() callconv(.c) Admission {
    return lifecycle.stop();
}

fn pin(id: u64) callconv(.c) c_int {
    if (Lifecycle.quarantine() or lifecycle.phase != .ready) return 0;
    return gw_module_pin(id);
}

fn beginOpen() callconv(.c) Admission {
    return lifecycle.beginOpen();
}

fn allowDeferredClose(id: u64) callconv(.c) Admission {
    return lifecycle.allowClose(id);
}

fn beginCloseProbe(id: u64) callconv(.c) Admission {
    return lifecycle.beginCloseProbe(id);
}

fn finishCloseProbe(id: u64, self: c_int) callconv(.c) Admission {
    if (Lifecycle.quarantine()) return .quarantined;
    if (self != 0) return .self_active;
    if (gw_module_state(id) != module_live) return .stale;
    return Lifecycle.closeScope(id);
}

fn waitCloseStatus() callconv(.c) Admission {
    if (Lifecycle.quarantine()) return .quarantined;
    return switch (lifecycle.phase) {
        .ready => .admitted,
        .stopped => .stopped,
        .unconfigured, .configured => .not_ready,
    };
}

fn endOperation() callconv(.c) void {
    lifecycle.in_flight -%= 1;
}

fn recordCommit(id: u64) callconv(.c) void {
    lifecycle.last_handle = id;
}

fn lastHandle() callconv(.c) u64 {
    return lifecycle.last_handle;
}

comptime {
    @export(&configure, .{ .name = "gw_backend_configure", .visibility = .hidden });
    @export(&activate, .{ .name = "gw_backend_activate", .visibility = .hidden });
    @export(&stop, .{ .name = "gw_backend_stop", .visibility = .hidden });
    @export(&pin, .{ .name = "gw_backend_pin", .visibility = .hidden });
    @export(&beginOpen, .{ .name = "gw_backend_begin_open", .visibility = .hidden });
    @export(&allowDeferredClose, .{ .name = "gw_backend_allow_deferred_close", .visibility = .hidden });
    @export(&beginCloseProbe, .{ .name = "gw_backend_begin_close_probe", .visibility = .hidden });
    @export(&finishCloseProbe, .{ .name = "gw_backend_finish_close_probe", .visibility = .hidden });
    @export(&waitCloseStatus, .{ .name = "gw_backend_wait_close_status", .visibility = .hidden });
    @export(&endOperation, .{ .name = "gw_backend_end_operation", .visibility = .hidden });
    @export(&recordCommit, .{ .name = "gw_backend_record_commit", .visibility = .hidden });
    @export(&lastHandle, .{ .name = "gw_backend_last_handle", .visibility = .hidden });
}
