/* c_abi.h - the libsys_native C ABI as one header, the input `zig translate-c`
 * turns into the `libsys_c` module that c_abi.zig re-exports
 * (scripts/buildgen/wasmos_rules.py, native_libsys_modules). The translation
 * carries no libc include path, so nothing reached from here may include
 * wasmos_cast.h. */
#ifndef WASMOS_LIBSYS_NATIVE_C_ABI_H
#define WASMOS_LIBSYS_NATIVE_C_ABI_H

#include "wasmos_driver_abi.h"
#include "wasmos/libsys_native.h"
#include "wasmos/coroutine_native.h"

#endif
