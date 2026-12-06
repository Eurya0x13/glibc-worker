//! Shared, TLS-free Linux fault classification for Host signal entries.
const linux = @import("std").os.linux;

const Contract = extern struct {
    version: u32,
    size: u32,
    host_reserved: u64,
};

const host = 1;
const guest = 2;
const invalid = @intFromEnum(linux.E.INVAL);

fn bit(number: c_int) u64 {
    return @as(u64, 1) << @as(u6, @intCast(number - 1));
}

export fn gw_signal_fault_number(number: c_int) c_int {
    return switch (number) {
        @intFromEnum(linux.SIG.SEGV),
        @intFromEnum(linux.SIG.BUS),
        @intFromEnum(linux.SIG.ILL),
        @intFromEnum(linux.SIG.FPE),
        @intFromEnum(linux.SIG.TRAP),
        @intFromEnum(linux.SIG.SYS),
        => 1,
        else => 0,
    };
}

export fn gw_signal_sync_fault(number: c_int, code: c_int) c_int {
    return if (code > 0) gw_signal_fault_number(number) else 0;
}

export fn gw_signal_contract_validate(value: ?*const Contract) c_int {
    const contract = value orelse return invalid;
    if (contract.version != 1 or contract.size != @sizeOf(Contract)) return invalid;

    const unavailable = bit(@intFromEnum(linux.SIG.KILL)) | bit(@intFromEnum(linux.SIG.STOP));
    return if (contract.host_reserved & unavailable != 0) invalid else 0;
}

export fn gw_signal_contract_owner(
    value: ?*const Contract,
    number: c_int,
    source: c_int,
    executing: c_int,
    output: ?*c_int,
) c_int {
    const owner = output orelse return invalid;
    if (number < 1 or number > 64 or number == @intFromEnum(linux.SIG.KILL) or
        number == @intFromEnum(linux.SIG.STOP) or number == 32 or number == 33)
        return invalid;
    if (gw_signal_contract_validate(value) != 0) return invalid;

    owner.* = switch (source) {
        1 => host,
        2 => if (value.?.host_reserved & bit(number) != 0)
            return @intFromEnum(linux.E.BUSY)
        else
            guest,
        3 => if (gw_signal_fault_number(number) != 0 and (executing == host or executing == guest))
            executing
        else
            return invalid,
        else => return invalid,
    };
    return 0;
}

// Adopted GNU threads can reach this with Guest TLS. Re-deliver explicitly
// because Linux can report the PC after the faulting instruction.
export fn gw_signal_default_fault(number: c_int) noreturn {
    const Action = extern struct { entry: usize, flags: usize, restorer: usize, mask: u64 };
    const action = Action{ .entry = 0, .flags = 0, .restorer = 0, .mask = 0 };
    const mask = bit(number);
    if (linux.syscall4(.rt_sigaction, @intCast(number), @intFromPtr(&action), 0, 8) == 0 and
        linux.syscall4(.rt_sigprocmask, linux.SIG.UNBLOCK, @intFromPtr(&mask), 0, 8) == 0)
    {
        _ = linux.syscall3(.tgkill, linux.syscall0(.getpid), linux.syscall0(.gettid), @intCast(number));
    }
    _ = linux.syscall1(.exit_group, @intCast(128 + number));
    unreachable;
}
