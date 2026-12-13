//! Host resource stores and same-carrier JNI handoff.
const std = @import("std");
const builtin = @import("builtin");

comptime {
    if (!std.mem.eql(u8, builtin.zig_version_string, "0.16.0"))
        @compileError("android-jni requires exactly Zig 0.16.0");
}

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    if (target.result.abi.isAndroid() and target.result.cpu.arch != .aarch64)
        std.process.fatal("Android requires arm64-v8a", .{});
    var platform_query = target.query;
    if (target.result.cpu.arch == .aarch64) {
        platform_query.cpu_features_add.addFeature(@intFromEnum(std.Target.aarch64.Feature.reserve_x18));
    }
    const platform_target = b.resolveTargetQuery(platform_query);
    const frame = b.createModule(.{
        .root_source_file = b.path("src/common/handoff_frame.zig"),
    });
    const layout = b.createModule(.{
        .root_source_file = b.path("src/common/jni_layout.zig"),
    });
    const bootstrap_wire = b.createModule(.{
        .root_source_file = b.path("src/common/bootstrap_wire.zig"),
    });
    const module = b.createModule(.{
        .root_source_file = b.path("src/host/host_store.zig"),
        .target = platform_target,
        .optimize = .ReleaseSafe,
        .pic = true,
        .error_tracing = false,
        .stack_check = false,
        .stack_protector = false,
        .link_libc = true,
    });
    const options = b.addOptions();
    options.addOption(bool, "vm_handles", b.option(bool, "vm-handles", "Use HotSpot handles") orelse false);
    module.addOptions("store_options", options);
    module.addImport("handoff_frame", frame);
    module.addImport("jni_layout", layout);
    module.addImport("bootstrap_wire", bootstrap_wire);
    const object = b.addObject(.{
        .name = "host_store",
        .root_module = module,
    });
    object.bundle_compiler_rt = false;
    const install = b.addInstallFileWithDir(object.getEmittedBin(), .prefix, "host_store.o");
    b.step("host-store", "Compile and install the private Host object").dependOn(&install.step);
    b.getInstallStep().dependOn(&install.step);

    const guest_module = b.createModule(.{
        .root_source_file = b.path("src/guest/guest_handoff.zig"),
        .target = platform_target,
        .optimize = .ReleaseFast,
        .pic = true,
        .error_tracing = false,
        .stack_check = false,
        .stack_protector = false,
    });
    const domain_context = b.createModule(.{
        .root_source_file = b.path("../core/src/domain/context.zig"),
    });
    guest_module.addImport("domain_context", domain_context);
    guest_module.addImport("borrowed_carrier", b.createModule(.{
        .root_source_file = b.path("../core/src/bootstrap/borrowed_carrier.zig"),
    }));
    guest_module.addImport("handoff_frame", frame);
    guest_module.addImport("jni_layout", layout);
    guest_module.addImport("bootstrap_wire", bootstrap_wire);
    const guest = b.addObject(.{ .name = "guest_handoff", .root_module = guest_module });
    guest.bundle_compiler_rt = false;
    const guest_install = b.addInstallFileWithDir(guest.getEmittedBin(), .prefix, "guest_handoff.o");
    b.step("guest-handoff", "Compile the same-carrier Guest handoff").dependOn(&guest_install.step);

    // Mixed Host/Guest sanitizer fixtures link this without the shared
    // bootstrap and descriptor exports already provided by host_store.o.
    const images = b.addObject(.{
        .name = "guest_image_registry",
        .root_module = b.createModule(.{
            .root_source_file = b.path("src/guest/guest_image_registry.zig"),
            .target = platform_target,
            .optimize = .ReleaseFast,
            .pic = true,
            .error_tracing = false,
            .stack_check = false,
            .stack_protector = false,
        }),
    });
    images.bundle_compiler_rt = false;
    const images_install = b.addInstallFileWithDir(images.getEmittedBin(), .prefix, "guest_image_registry.o");
    b.step("guest-images", "Compile the Guest image store for native fixtures").dependOn(&images_install.step);

    const plan_module = b.createModule(.{
        .root_source_file = b.path("src/guest/native_plan_cache.zig"),
        .target = platform_target,
        .optimize = .ReleaseFast,
        .pic = true,
        .error_tracing = false,
        .stack_check = false,
        .stack_protector = false,
    });
    plan_module.addImport("jni_layout", layout);
    const plans = b.addObject(.{ .name = "guest_native_plans", .root_module = plan_module });
    plans.bundle_compiler_rt = false;
    const plans_install = b.addInstallFileWithDir(plans.getEmittedBin(), .prefix, "guest_native_plans.o");
    b.step("guest-native-plans", "Compile the Guest libffi cache for native fixtures").dependOn(&plans_install.step);

    const host_handoff = b.createModule(.{
        .root_source_file = b.path("src/host/direct_handoff.zig"),
    });
    host_handoff.addImport("handoff_frame", frame);
    const tests = b.createModule(.{
        .root_source_file = b.path("tests/direct_handoff.zig"),
        .target = target,
        .optimize = .Debug,
        .link_libc = true,
    });
    tests.addImport("handoff_frame", frame);
    tests.addImport("host_handoff", host_handoff);
    tests.addImport("guest_handoff", guest_module);
    const test_run = b.addRunArtifact(b.addTest(.{ .root_module = tests }));
    b.step("test-handoff", "Test the Zig handoff protocol").dependOn(&test_run.step);

    const jump_tests = b.addTest(.{
        .root_module = b.createModule(.{
            .root_source_file = b.path("src/guest/guest_jump_records.zig"),
            .target = target,
            .optimize = .Debug,
        }),
    });
    b.step("test-guest-jump-records", "Test Guest continuation records").dependOn(&b.addRunArtifact(jump_tests).step);
}
