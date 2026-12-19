// terminal_log_test.cpp — перехват stdout/stderr в кольцевой буфер.
// Вывод остаётся виден в терминале (tee), а хвост доступен плагину.
#include "../../include/core/terminal_log.h"
#include "../test_framework.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

using namespace llama_gui::core;

static bool wait_for_text(const std::string& needle,
                         std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (TerminalLog::instance().tail(1 << 20).find(needle) !=
            std::string::npos) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

void test_captures_stdout_and_stderr() {
    TerminalLog& log = TerminalLog::instance();
    TEST_ASSERT(log.install());
    TEST_ASSERT(log.installed());

    std::printf("terminal-log-test stdout\n");
    std::fflush(stdout);
    std::fprintf(stderr, "terminal-log-test stderr\n");
    std::fflush(stderr);

    TEST_ASSERT(wait_for_text("terminal-log-test stdout",
                              std::chrono::milliseconds(2000)));
    TEST_ASSERT(wait_for_text("terminal-log-test stderr",
                              std::chrono::milliseconds(2000)));

    log.uninstall();
    TEST_ASSERT(!log.installed());
}

void test_tail_limit_and_clear() {
    TerminalLog& log = TerminalLog::instance();
    log.clear();
    log.append("0123456789", 10);
    TEST_ASSERT_EQUAL(log.tail(4), std::string("6789"));
    TEST_ASSERT_EQUAL(log.tail(0), std::string("0123456789"));
    log.clear();
    TEST_ASSERT_EQUAL(log.tail(10), std::string(""));
}

void test_ring_drops_old_data() {
    // append сохраняет только хвост max_bytes; после install(64) старые
    // строки вытесняются новыми.
    TerminalLog& log = TerminalLog::instance();
    TEST_ASSERT(log.install(64));
    const std::string line(40, 'x');
    log.append(("old-" + line + "\n").c_str(), 45);
    log.append(("new-" + line + "\n").c_str(), 45);
    const std::string tail = log.tail(1024);
    TEST_ASSERT(tail.find("new-") != std::string::npos);
    TEST_ASSERT(tail.find("old-") == std::string::npos);
    log.uninstall();
}

int main() {
    REGISTER_TEST(test_captures_stdout_and_stderr);
    REGISTER_TEST(test_tail_limit_and_clear);
    REGISTER_TEST(test_ring_drops_old_data);

    return test::TestRunner::instance().run();
}
