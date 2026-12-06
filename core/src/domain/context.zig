//! Register layout of switch.S and start.S.
const builtin = @import("builtin");

const Domain = extern struct {
    sp: usize,
    tp: usize,
    pc: usize,
    saved: [29]u64,
};
const Arm64 = extern struct {
    x19: u64,
    x20: u64,
    callee: [10]u64,
    x18: u64,
    simd: [8]u64,
    fpcr: u64,
    fpsr: u64,
};
const X86 = extern struct {
    rbx: u64,
    rbp: u64,
    r12: u64,
    r13: u64,
    r14: u64,
    r15: u64,
    mxcsr: u64,
    fcw: u64,
};
const Controls = extern struct { fp: [2]u64, platform: u64 };

fn controls(domain: *const Domain, out: *Controls) callconv(.c) void {
    out.* = switch (builtin.cpu.arch) {
        .aarch64 => blk: {
            const regs: *const Arm64 = @ptrCast(&domain.saved);
            break :blk .{ .fp = .{ regs.fpcr, regs.fpsr }, .platform = regs.x18 };
        },
        .x86_64 => blk: {
            const regs: *const X86 = @ptrCast(&domain.saved);
            break :blk .{ .fp = .{ regs.mxcsr, regs.fcw }, .platform = 0 };
        },
        else => unreachable,
    };
}

fn seed(domain: *Domain, pc: usize, cookie: usize, entry: usize, state: Controls) void {
    domain.pc = pc;
    switch (builtin.cpu.arch) {
        .aarch64 => {
            const regs: *Arm64 = @ptrCast(&domain.saved);
            regs.x19 = cookie;
            regs.x20 = entry;
            regs.x18 = state.platform;
            regs.fpcr = state.fp[0];
            regs.fpsr = state.fp[1];
        },
        .x86_64 => {
            const regs: *X86 = @ptrCast(&domain.saved);
            regs.r12 = cookie;
            regs.r13 = entry;
            regs.mxcsr = state.fp[0];
            regs.fcw = state.fp[1];
        },
        else => unreachable,
    }
}

fn initialize(domain: *Domain, pc: usize, cookie: usize, entry: usize, borrowed: c_int) callconv(.c) void {
    var state: Controls = .{ .fp = .{ 0, 0 }, .platform = 0 };
    switch (builtin.cpu.arch) {
        .aarch64 => {
            if (borrowed != 0) state.platform = asm volatile ("mov %[value], x18"
                : [value] "=r" (-> u64),
            );
        },
        .x86_64 => {
            var mxcsr: u32 = 0;
            var fcw: u16 = 0;
            asm volatile ("stmxcsr (%[mxcsr]); fnstcw (%[fcw])"
                :
                : [mxcsr] "r" (&mxcsr),
                  [fcw] "r" (&fcw),
                : .{ .memory = true });
            state.fp = .{ mxcsr, fcw };
        },
        else => unreachable,
    }
    seed(domain, pc, cookie, entry, state);
}

fn restart(domain: *Domain, stack: usize, pc: usize, cookie: usize, entry: usize, interrupted: *const Controls) callconv(.c) void {
    domain.sp = stack;
    seed(domain, pc, cookie, entry, interrupted.*);
}

comptime {
    if (@sizeOf(Domain) != 256 or @offsetOf(Domain, "saved") != 24 or
        @offsetOf(Arm64, "x18") + 24 != 120 or @offsetOf(Arm64, "fpcr") + 24 != 192 or
        @offsetOf(X86, "r12") + 24 != 40 or @offsetOf(X86, "mxcsr") + 24 != 72)
        @compileError("execution domain assembly layout");
}

pub fn exportControlReader() void {
    @export(&controls, .{ .name = "gw_domain_get_controls", .visibility = .hidden });
}

pub fn exportHost() void {
    exportControlReader();
    @export(&initialize, .{ .name = "gw_domain_seed", .visibility = .hidden });
    @export(&restart, .{ .name = "gw_domain_restart", .visibility = .hidden });
}
