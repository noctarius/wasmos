/* font_service_imports.h - the one header `zig translate-c` turns into
 * font_service.zig's `font_c` module.
 * Aggregates the native-driver API table (wasmos_driver_api_t), the font IPC
 * opcodes, and the vendored stb_truetype declarations, so the Zig source imports
 * one header rather than each of them. */
#ifndef WASMOS_FONT_SERVICE_IMPORTS_H
#define WASMOS_FONT_SERVICE_IMPORTS_H

#include "../../drivers/include/wasmos_native_driver.h"
#include "../../drivers/include/wasmos_driver_abi.h"
#include "../../../src/libc/include/wasmos/font_ipc.h"
#include "../../../src/libc/include/fcntl.h"
void wasmos_stbtt_alloc_reset(void);
uint32_t wasmos_stbtt_alloc_refused(void);
#include "../../../libs/stb/stb_truetype.h"

#endif
