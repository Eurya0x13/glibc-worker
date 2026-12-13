//! Compile the Host runtime and a separate GNU carrier archive.
const std = @import("std");
const builtin = @import("builtin");

comptime {
    if (!std.mem.eql(u8, builtin.zig_version_string, "0.16.0"))
        @compileError("core requires exactly Zig 0.16.0");
}

pub fn build(b: *std.Build) void {
    const requested = b.standardTargetOptions(.{});
    if (requested.result.abi.isAndroid() and requested.result.cpu.arch != .aarch64)
        std.process.fatal("Android requires arm64-v8a", .{});
    var query = requested.query;
    if (requested.result.cpu.arch == .aarch64) {
        query.cpu_features_add.addFeature(@intFromEnum(std.Target.aarch64.Feature.reserve_x18));
    }
    const host = b.resolveTargetQuery(query);
    const root = b.createModule(.{
        .root_source_file = b.path("src/core_runtime.zig"),
        .target = host,
        .optimize = .ReleaseFast,
        .pic = true,
        .error_tracing = false,
        .stack_check = false,
        .stack_protector = false,
    });
    const object = b.addObject(.{ .name = "core_runtime", .root_module = root });
    object.bundle_compiler_rt = false;
    const install = b.addInstallFileWithDir(object.getEmittedBin(), .prefix, "core_runtime.o");
    b.getInstallStep().dependOn(&install.step);

    const plan = b.addObject(.{
        .name = "bootstrap_plan",
        .root_module = b.createModule(.{
            .root_source_file = b.path("src/bootstrap/loader_plan.zig"),
            .target = host,
            .optimize = .ReleaseFast,
            .pic = true,
            .error_tracing = false,
            .stack_check = false,
            .stack_protector = false,
        }),
    });
    plan.bundle_compiler_rt = false;
    const plan_install = b.addInstallFileWithDir(plan.getEmittedBin(), .prefix, "bootstrap_plan.o");
    b.step("bootstrap-plan", "Compile the load planner for standalone fixtures").dependOn(&plan_install.step);

    const queue = b.addObject(.{
        .name = "signal_queue",
        .root_module = b.createModule(.{
            .root_source_file = b.path("src/domain/signal_inbox.zig"),
            .target = host,
            .optimize = .ReleaseFast,
            .pic = true,
            .error_tracing = false,
            .stack_check = false,
            .stack_protector = false,
        }),
    });
    queue.bundle_compiler_rt = false;
    const queue_install = b.addInstallFileWithDir(queue.getEmittedBin(), .prefix, "signal_queue.o");
    b.getInstallStep().dependOn(&queue_install.step);
    b.step("signal-queue", "Compile the libc-independent signal queue").dependOn(&queue_install.step);

    const nonlocal_state = b.addObject(.{
        .name = "nonlocal_state",
        .root_module = b.createModule(.{
            .root_source_file = b.path("src/domain/nonlocal_state.zig"),
            .target = host,
            .optimize = .ReleaseFast,
            .pic = true,
            .error_tracing = false,
            .stack_check = false,
            .stack_protector = false,
        }),
    });
    nonlocal_state.bundle_compiler_rt = false;
    const install_nonlocal_state = b.addInstallFileWithDir(nonlocal_state.getEmittedBin(), .prefix, "nonlocal_state.o");
    b.step("nonlocal-state", "Compile Host unwind state for standalone fixtures").dependOn(&install_nonlocal_state.step);

    const gnu = b.resolveTargetQuery(.{
        .cpu_arch = host.result.cpu.arch,
        .cpu_model = .baseline,
        .cpu_features_add = query.cpu_features_add,
        .os_tag = .linux,
        .abi = .gnu,
    });
    const owner = b.createModule(.{
        .root_source_file = b.path("src/domain/borrowed_carrier_owner.zig"),
        .target = gnu,
        .optimize = .ReleaseFast,
        .pic = true,
        .link_libc = true,
        .error_tracing = false,
        .stack_check = false,
        .stack_protector = false,
    });
    owner.addImport("carrier_abi", b.createModule(.{
        .root_source_file = b.path("src/bootstrap/borrowed_carrier.zig"),
    }));
    const library = b.addLibrary(.{
        .name = "glibc_worker_borrowed_owner_gnu",
        .root_module = owner,
        .linkage = .static,
    });
    library.bundle_compiler_rt = false;
    const library_install = b.addInstallArtifact(library, .{});
    b.getInstallStep().dependOn(&library_install.step);
    b.step("gnu-owner", "Install the archive for the GNU owner").dependOn(&library_install.step);
}
