//! The GNU service links this object with its own libc and platform adapters.
pub const invoke = @import("direct_handoff.zig").invoke;

comptime {
    _ = @import("direct_handoff.zig");
    _ = @import("elf_executor.zig");
    _ = @import("guest_image_registry.zig");
    _ = @import("tls_lease.zig");
    _ = @import("tls_admission.zig");
    _ = @import("profile_state.zig");
    _ = @import("guest_jump_records.zig");
    _ = @import("native_plan_cache.zig");
    _ = @import("bootstrap_wire");
    @import("jni_layout").exportParser();
    @import("borrowed_carrier").exportRetirement();
    @import("domain_context").exportControlReader();
}
