//! Private ABI adapters for owner admission and architecture state.
comptime {
    _ = @import("bootstrap/owner.zig");
    _ = @import("bootstrap/loader_plan.zig");
    @import("bootstrap/borrowed_carrier.zig").exportRetirement();
    _ = @import("domain/signal_contract.zig");
    _ = @import("domain/nonlocal_state.zig");
    @import("domain/context.zig").exportHost();
}
