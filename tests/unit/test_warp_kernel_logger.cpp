/* test_warp_kernel_logger.cpp - how WARP's log statements reach the kernel log
 * through the logger the kernel hands every module (warp/kernel_logger.cpp).
 *
 * WARP reports a diagnostic as a chain of pieces ended by a '\n' or
 * vb::endStatement; each statement must reach the kernel log in one klog_write,
 * whole and tagged, even when another thread logs between its pieces.
 *
 * klog_write and klog_printf are replaced by a capture of every write. The
 * calling thread's line (warp_log_line_current) is played by the test: a case
 * "switches threads" by choosing which of two lines the lookup returns, exactly
 * as a preemption between two pieces leaves it.
 *
 * Each case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "test_shuffle.h"
#include "warp/kernel_logger.h"
#include "warp_log.h"

namespace {

std::vector<std::string> g_writes;
warp_log_line_t g_lines[2];
int g_thread;

void reset() {
    g_writes.clear();
    std::memset(g_lines, 0, sizeof(g_lines));
    g_thread = 0;
}

vb::ILogger& logger() {
    return warp_kernel_logger();
}

vb::Span<char const> span(const char* s) {
    return vb::Span<char const>(s, std::strlen(s));
}

void end(vb::ILogger& log) {
    log << &vb::endStatement<vb::LogLevel::LOGERROR>;
}

} // namespace

extern "C" {

void klog_write(const char* s) {
    if (s) {
        g_writes.emplace_back(s);
    }
}

void klog_printf(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    g_writes.emplace_back(buf);
}

warp_log_line_t* warp_log_line_current(void) {
    return &g_lines[g_thread];
}

} // extern "C"

/* Regression: #1082 -- every << piece was its own klog_write, so another CPU's
 * output could land inside a WARP statement ("Linking failed for: " ... "env"). */
static int test_a_statement_is_one_tagged_write() {
    reset();
    vb::ILogger& log = logger();
    log << "Linking failed for: " << span("env") << " " << span("no_such_hostcall")
        << ". Calling this function will lead to a trap.";
    end(log);
    if (g_writes.size() != 1u) {
        return __LINE__;
    }
    return g_writes[0] ==
                   "[warp] Linking failed for: env no_such_hostcall. Calling this function will "
                   "lead to a trap.\n"
               ? 0
               : __LINE__;
}

static int test_a_number_prints_in_place() {
    reset();
    vb::ILogger& log = logger();
    log << "Section " << static_cast<uint32_t>(11u) << " size mismatch";
    end(log);
    return (g_writes.size() == 1u && g_writes[0] == "[warp] Section 11 size mismatch\n") ? 0
                                                                                         : __LINE__;
}

static int test_a_newline_in_a_piece_ends_the_statement() {
    reset();
    logger() << "No stacktrace records found\n";
    return (g_writes.size() == 1u && g_writes[0] == "[warp] No stacktrace records found\n")
               ? 0
               : __LINE__;
}

/* Thread 0 is preempted inside its statement and thread 1 logs a whole one
 * before thread 0 finishes: both lines come out whole, each in one write. */
static int test_statements_of_two_threads_do_not_mix() {
    reset();
    vb::ILogger& log = logger();
    g_thread = 0;
    log << "Wasm Version";
    g_thread = 1;
    log << "Section " << static_cast<uint32_t>(3u) << " size mismatch";
    end(log);
    g_thread = 0;
    log << static_cast<uint32_t>(2u) << "not supported";
    end(log);
    if (g_writes.size() != 2u) {
        return __LINE__;
    }
    if (g_writes[0] != "[warp] Section 3 size mismatch\n") {
        return __LINE__;
    }
    return g_writes[1] == "[warp] Wasm Version2not supported\n" ? 0 : __LINE__;
}

/* A statement longer than one line is written in line-sized parts: no write
 * exceeds one console record, the tag opens only the first, and no byte is
 * lost. */
/* Review of PR #1086 -- the line held one console record (255 bytes), but a
 * kernel-log write stays whole at any length (serial_write holds the serial
 * lock across it): a statement with a long mangled import name went out as
 * two writes, and another CPU's line could land between them. */
static int test_a_long_statement_is_still_one_write() {
    reset();
    std::string name(300u, 'x');
    vb::ILogger& log = logger();
    log << "Linking failed for: " << span("env") << " "
        << vb::Span<char const>(name.data(), name.size());
    end(log);
    return (g_writes.size() == 1u && g_writes[0] == "[warp] Linking failed for: env " + name + "\n")
               ? 0
               : __LINE__;
}

/* Review of PR #1086 -- names come from the module and may hold any byte: a
 * NUL cut the line short at the write, dropping the rest and its newline so
 * the next kernel log line was glued onto it, and a '\n' ended the statement
 * early. Control bytes in a span are written as '?'. */
static int test_a_control_byte_in_a_name_cannot_cut_or_end_the_line() {
    reset();
    static const char name[] = {'f', 'o', 'o', '\0', 'b', 'a', 'r', '\n', 'z'};
    vb::ILogger& log = logger();
    log << "Linking failed for: " << span("env") << " " << vb::Span<char const>(name, sizeof(name));
    end(log);
    logger() << "next\n";
    if (g_writes.size() != 2u) {
        return __LINE__;
    }
    if (g_writes[0] != "[warp] Linking failed for: env foo?bar?z\n") {
        return __LINE__;
    }
    return g_writes[1] == "[warp] next\n" ? 0 : __LINE__;
}

/* What a statement cut short leaves in the line is written, ended, once; an
 * empty line writes nothing. __cxa_throw calls this before it reports the
 * throw. */
static int test_abandoning_a_statement_writes_what_it_collected() {
    reset();
    logger() << "Linking failed for: ";
    warp_log_line_abandon(warp_log_line_current());
    warp_log_line_abandon(warp_log_line_current());
    return (g_writes.size() == 1u && g_writes[0] == "[warp] Linking failed for: \n") ? 0 : __LINE__;
}

static int test_an_overlong_statement_is_split_without_loss() {
    reset();
    std::string name(600u, 'x');
    vb::ILogger& log = logger();
    log << "Linking failed for: " << vb::Span<char const>(name.data(), name.size());
    end(log);
    if (g_writes.size() != 2u) {
        return __LINE__;
    }
    for (const std::string& w : g_writes) {
        if (w.size() > WARP_LOG_LINE_MAX - 1u) {
            return __LINE__;
        }
    }
    if (g_writes[0].rfind("[warp] Linking failed for: ", 0) != 0 ||
        g_writes[1].find("[warp]") != std::string::npos) {
        return __LINE__;
    }
    return (g_writes[0] + g_writes[1]) == "[warp] Linking failed for: " + name + "\n" ? 0
                                                                                      : __LINE__;
}

int main() {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_statement_is_one_tagged_write),
        WASMOS_TEST_CASE(test_a_number_prints_in_place),
        WASMOS_TEST_CASE(test_a_newline_in_a_piece_ends_the_statement),
        WASMOS_TEST_CASE(test_statements_of_two_threads_do_not_mix),
        WASMOS_TEST_CASE(test_an_overlong_statement_is_split_without_loss),
        WASMOS_TEST_CASE(test_a_long_statement_is_still_one_write),
        WASMOS_TEST_CASE(test_a_control_byte_in_a_name_cannot_cut_or_end_the_line),
        WASMOS_TEST_CASE(test_abandoning_a_statement_writes_what_it_collected),
    };
    if (wasmos_test_run_all(cases, static_cast<int>(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    std::printf("test_warp_kernel_logger: ok\n");
    return 0;
}
