/* warp/kernel_logger.h - the vb::ILogger the kernel hands every WARP module
 * (warp/kernel_logger.cpp). */
#ifndef WASMOS_WARP_KERNEL_LOGGER_H
#define WASMOS_WARP_KERNEL_LOGGER_H

#include "src/core/common/ILogger.hpp"

/* The logger WARP's diagnostics go through: one instance for every module on
 * every CPU, valid for the life of the kernel. */
vb::ILogger& warp_kernel_logger();

#endif
