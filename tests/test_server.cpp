#include "server.h"

#include <chrono>
#include <cstdio>
#include <string>

namespace
{
    int g_passed = 0;
    int g_failed = 0;

    void check(bool condition, const std::string &test_name)
    {
        if (condition)
        {
            std::printf("[PASS] %s\n", test_name.c_str());
            ++g_passed;
        }
        else
        {
            std::printf("[FAIL] %s\n", test_name.c_str());
            ++g_failed;
        }
    }
} // namespace

// Idle-server test: zero clients connect. Verifies the timerfd keeps firing
// on schedule (~100ms interval, so ~20 ticks in ~2s) purely from the
// listen_fd + timer_fd being in the same epoll set, per the Phase 3 plan.
int main()
{
    Server server(0); // port 0: OS picks an ephemeral port; nothing connects

    auto start = std::chrono::steady_clock::now();
    server.run_for_testing(20);
    auto end = std::chrono::steady_clock::now();

    double elapsed_s = std::chrono::duration<double>(end - start).count();

    check(server.timer_tick_count() >= 20, "at least 20 timer ticks fired");
    check(elapsed_s > 1.5 && elapsed_s < 3.0, "elapsed time ~2s for 20 ticks at 100ms interval");

    std::printf("%d/%d checks passed\n", g_passed, g_passed + g_failed);
    return g_failed == 0 ? 0 : 1;
}