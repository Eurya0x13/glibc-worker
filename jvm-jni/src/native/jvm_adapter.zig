//! JVM profile and lifecycle entry points for the native adapter.
const lifecycle = @import("lifecycle.zig");
const profiles = @import("profiles.zig");

comptime {
    @export(&profiles.update, .{ .name = "gw_jvm_profile_update", .visibility = .hidden });
    @export(&lifecycle.runtime, .{ .name = "gw_jvm", .visibility = .hidden });
    @export(&lifecycle.install, .{ .name = "gw_jvm_install", .visibility = .hidden });
    @export(&lifecycle.restore, .{ .name = "gw_jvm_restore", .visibility = .hidden });
    @export(&lifecycle.hasHooks, .{ .name = "gw_jvm_has_hooks", .visibility = .hidden });
}
