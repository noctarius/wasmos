/* warp/kernel_logger.cpp - routes WARP's ILogger diagnostics to the kernel log
 * (warp/kernel_logger.h).  Every piece goes into the calling thread's line
 * (warp_log.h), which writes each statement with one klog_write: the one
 * logger instance is shared by every module on every CPU and holds no state of
 * its own, so two threads logging at once cannot mix their statements. */

#include "warp/kernel_logger.h"

#include <cstddef>
#include <cstdint>

extern "C" {
#include "warp_log.h"
}

namespace {

class KernelLogger final : public vb::ILogger {
  public:
    KernelLogger& operator<<(char const* const msg) override {
        if (msg) {
            size_t n = 0;
            while (msg[n] != '\0') {
                ++n;
            }
            warp_log_line_append(warp_log_line_current(), msg, n);
        }
        return *this;
    }
    /* WARP passes text taken from the module (names, signatures) as a span. */
    KernelLogger& operator<<(const vb::Span<char const>& msg) override {
        warp_log_line_append_data(warp_log_line_current(), msg.data(), msg.size());
        return *this;
    }
    /* In decimal, in place: the statement's own text or endStatement ends the
     * line. */
    KernelLogger& operator<<(uint32_t const v) override {
        warp_log_line_append_u32(warp_log_line_current(), v);
        return *this;
    }
    void endStatement(vb::LogLevel const level) override {
        (void)level;
        warp_log_line_end(warp_log_line_current());
    }
};

KernelLogger g_logger;

} // namespace

vb::ILogger& warp_kernel_logger() {
    return g_logger;
}
