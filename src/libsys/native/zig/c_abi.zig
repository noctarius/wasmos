/// The translated libsys_native C ABI, imported once so every Zig caller sees
/// one set of types. `libsys.zig` wraps what a service should use; reach for
/// this namespace directly only for declarations that have no wrapper. The
/// `libsys_c` module is `c_abi.h` run through `zig translate-c` by the build
/// for the module's own target, so the types are the header's, not a copy.
pub const c = @import("libsys_c");
