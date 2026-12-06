//! JVM profile and hook-recipe entry points for the native adapter.
const families = @import("families.zig");
const profiles = @import("profiles.zig");

comptime {
    @export(&families.lookup, .{ .name = "gw_jvm_shape", .visibility = .hidden });
    @export(&profiles.current, .{ .name = "gw_jvm_profile_current", .visibility = .hidden });
    @export(&profiles.update, .{ .name = "gw_jvm_profile_update", .visibility = .hidden });
}
