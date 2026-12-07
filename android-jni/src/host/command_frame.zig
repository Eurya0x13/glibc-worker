//! Host-owned preparation and retirement of a stable command slot.
const std = @import("std");
const Plan = @import("jni_layout").Plan;

const Value = u64;
const symbol_capacity = 256;
const diagnostic_capacity = 512;
const argument_capacity = @typeInfo(@FieldType(Plan, "types")).array.len + 2;
const native_typed = 9; // FB_NATIVE_TYPED

const Call = extern struct {
    request: c_int,
    response: c_int,
    module: u64,
    function: usize,
    tls_epoch: u64,
    body: extern union {
        symbol: [symbol_capacity]u8,
        shape: u32,
        plan: Plan,
    },
    diagnostic: [diagnostic_capacity]u8,
    args: [argument_capacity]Value,
    result: Value,
    operation: c_int,
    failure: c_int,
};

const Input = extern struct {
    plan: ?*const Plan,
    symbol: ?[*]const u8,
    arguments: ?[*]const Value,
    argument_count: usize,
    symbol_length: usize,
    module: u64,
    function: usize,
    shape: u32,
    operation: c_int,
};

const Reply = extern struct {
    value: Value,
    failure: c_int,
};

fn fill(call: *Call, depth: *c_int, input: *const Input) void {
    depth.* += 1;
    call.module = input.module;
    call.function = input.function;
    call.operation = input.operation;
    call.failure = 0;
    call.result = 0;
    call.diagnostic[0] = 0;

    if (input.operation == native_typed) {
        call.body.shape = input.shape;
    } else if (input.plan) |plan| {
        // Only descriptor bytes used by the Guest belong to this command.
        std.debug.assert(plan.count <= plan.types.len);
        const length = @offsetOf(Plan, "types") + @as(usize, plan.count);
        @memcpy(std.mem.asBytes(&call.body.plan)[0..length], std.mem.asBytes(plan)[0..length]);
    } else if (input.symbol) |symbol| {
        const length = input.symbol_length + 1;
        @memcpy(call.body.symbol[0..length], symbol[0..length]);
    } else {
        call.body.symbol[0] = 0;
    }

    const arguments = call.args[0..input.argument_count];
    if (input.arguments) |source| {
        @memcpy(arguments, source[0..arguments.len]);
    } else {
        @memset(arguments, 0);
    }
}

fn push(call: *Call, depth: *c_int, input: *const Input) callconv(.c) c_int {
    fill(call, depth, input);
    // Mailbox sequences are equality tokens. Zero is an ordinary request.
    return @atomicLoad(c_int, &call.request, .seq_cst) +% 1;
}

fn pushDirect(call: *Call, depth: *c_int, input: *const Input) callconv(.c) void {
    fill(call, depth, input);
}

fn pop(call: *const Call, depth: *c_int, index: c_int, diagnostic: *[diagnostic_capacity]u8) callconv(.c) Reply {
    const reply = Reply{ .value = call.result, .failure = call.failure };
    if (call.diagnostic[0] == 0) {
        diagnostic[0] = 0;
    } else {
        const message = std.mem.sliceTo(call.diagnostic[0 .. diagnostic.len - 1], 0);
        @memcpy(diagnostic[0..message.len], message);
        diagnostic[message.len] = 0;
    }

    // Reverse JNI may re-enter and grow the stack. Children must have retired
    // before this command releases its slot for the next invocation.
    std.debug.assert(depth.* == index + 1);
    depth.* = index;
    return reply;
}

comptime {
    if (@sizeOf(Call) != 2880 or @offsetOf(Call, "request") != 0 or
        @offsetOf(Call, "module") != 8 or @offsetOf(Call, "body") != 32 or
        @offsetOf(Call, "diagnostic") != 296 or @offsetOf(Call, "args") != 808 or
        @offsetOf(Call, "result") != 2864 or @offsetOf(Call, "operation") != 2872)
        @compileError("JNI command frame layout does not match C");
    @export(&push, .{ .name = "gw_host_command_push", .visibility = .hidden });
    @export(&pushDirect, .{ .name = "gw_host_command_push_direct", .visibility = .hidden });
    @export(&pop, .{ .name = "gw_host_command_pop", .visibility = .hidden });
}
