//! sdk_hello (Zig) - the Zig driver's own smoke app.
//!
//! Plain Zig against the `wasmos.zig` shim, built by the staged SDK
//! (scripts/sdk/BUILD.py) with no flags but -o and no linker.metadata of its
//! own. It exercises what a developer never sees on the Zig path: the shims
//! staged flat so `@import("wasmos.zig")` resolves, the mandatory 8 KiB shadow
//! stack, the layout check that refuses a module whose globals would sit above
//! the kernel's user-VA mirror region, and the default manifest.
//!
//! The app also links a C source of its own, helper.c, which scripts/sdk/BUILD.py
//! hands to the driver with `-DSDK_HELLO_GREETING="from the C helper"`: the
//! driver compiles it in its -cflags block with the caller's defines, one
//! argument each, and the helper does not compile without it.
//!
//! Deliberately minimal. The Zig binding's breadth is covered by
//! examples/zig/hello; what is under test here is the driver.
const std = @import("std");
const wasmos = @import("wasmos.zig");

/// helper.c: the SDK_HELLO_GREETING string it was compiled with.
extern fn sdk_hello_greeting() [*:0]const u8;

pub fn main() u8 {
    wasmos.stdlib.println("Hello WASMOS from Zig via the SDK!", .{}) catch return 1;
    const greeting = std.mem.span(sdk_hello_greeting());
    wasmos.stdlib.println("sdkzig: C helper greeting={s}", .{greeting}) catch return 1;
    return 0;
}
