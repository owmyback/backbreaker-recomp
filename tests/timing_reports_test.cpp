// Checks runtime/timing_reports.h (issue #185): what BB_PERF, BB_CP_TIME and BB_GPU_TIME ask for, and
// what the timing_reports setting adds. Header-only, no game files:
//   clang++ -std=c++20 -Wall -Wextra -O2 tests/timing_reports_test.cpp -o build/timing_reports_test
#include "../runtime/timing_reports.h"

#include <cstdio>

static int failures = 0, checks = 0;

static void check(bool ok, const char* what)
{
    checks++;
    if (!ok)
    {
        failures++;
        printf("FAIL %s\n", what);
    }
}

int main()
{
    using timing_reports::fromEnvironment;
    using timing_reports::withSetting;

    // No variable set: nothing on
    auto none = fromEnvironment(nullptr, nullptr, nullptr);
    check(!none.perf && !none.cpTime && none.gpuTime == 0, "nothing set, nothing on");

    // Each variable is on when set, whatever its value (as before the setting existed)
    check(fromEnvironment("1", nullptr, nullptr).perf, "BB_PERF=1");
    check(fromEnvironment("0", nullptr, nullptr).perf, "BB_PERF=0 is still set");
    check(fromEnvironment("", nullptr, nullptr).perf, "BB_PERF= is still set");
    check(!fromEnvironment("1", nullptr, nullptr).cpTime && fromEnvironment("1", nullptr, nullptr).gpuTime == 0, "BB_PERF alone leaves the others off");
    check(fromEnvironment(nullptr, "1", nullptr).cpTime && !fromEnvironment(nullptr, "1", nullptr).perf, "BB_CP_TIME=1");

    // BB_GPU_TIME's first character is its level: 1 by kind of work, 2 with detail, 3 with draws
    check(fromEnvironment(nullptr, nullptr, "1").gpuTime == 1, "BB_GPU_TIME=1");
    check(fromEnvironment(nullptr, nullptr, "2").gpuTime == 2, "BB_GPU_TIME=2");
    check(fromEnvironment(nullptr, nullptr, "3").gpuTime == 3, "BB_GPU_TIME=3");
    check(fromEnvironment(nullptr, nullptr, "9").gpuTime == 3, "BB_GPU_TIME=9 is the most there is");
    check(fromEnvironment(nullptr, nullptr, "").gpuTime == 1, "BB_GPU_TIME= is set: level 1");
    check(fromEnvironment(nullptr, nullptr, "0").gpuTime == 1, "BB_GPU_TIME=0 is set: level 1");

    // The setting: the three together
    auto on = withSetting(none);
    check(on.perf && on.cpTime && on.gpuTime == 1, "the setting alone: all three, GPU time by kind of work");
    // ...and a variable that asks for more keeps it
    check(withSetting(fromEnvironment(nullptr, nullptr, "3")).gpuTime == 3, "the setting keeps BB_GPU_TIME=3");
    check(withSetting(fromEnvironment("1", "1", "2")).gpuTime == 2, "the setting keeps BB_GPU_TIME=2");

    // The process's own state: what this test was started with, then turned on
    const timing_reports::State before = timing_reports::g_state;
    check(timing_reports::perf() == before.perf && timing_reports::cpTime() == before.cpTime && timing_reports::gpuTime() == before.gpuTime,
          "the readers give the state");
    timing_reports::turnOn();
    check(timing_reports::perf() && timing_reports::cpTime() && timing_reports::gpuTime() >= 1, "turnOn: all three on");

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
