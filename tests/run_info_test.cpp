// Checks runtime/run_info.cpp (issue #185): the run on one log line, and when it is due again. No
// game files, no generated headers:
//   clang++ -std=c++20 -Wall -Wextra -O2 -pthread tests/run_info_test.cpp runtime/run_info.cpp -o build/run_info_test
#include "../runtime/run_info.h"

#include <cstdio>
#include <string>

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
    // CPUID's 48 bytes: padded at either end, runs of spaces inside, zeros after the text
    check(run_info::tidyName(std::string("Intel(R) Core(TM) i7-4770K CPU @ 3.50GHz\0\0\0\0\0\0\0", 48)) ==
              "Intel(R) Core(TM) i7-4770K CPU @ 3.50GHz", "trailing zeros dropped");
    check(run_info::tidyName("      Intel(R) Core(TM)2 Quad  CPU   Q6600  @ 2.40GHz") == "Intel(R) Core(TM)2 Quad CPU Q6600 @ 2.40GHz",
          "leading padding and runs of spaces");
    check(run_info::tidyName("AMD Ryzen 5 5600X 6-Core Processor             ") == "AMD Ryzen 5 5600X 6-Core Processor", "trailing padding");
    check(run_info::tidyName("").empty() && run_info::tidyName("   ").empty(), "nothing in, nothing out");

    check(run_info::describeCpu("AMD Ryzen 5 5600X 6-Core Processor", 6, 12) == "AMD Ryzen 5 5600X 6-Core Processor (6 cores, 12 threads)",
          "name, cores and threads");
    check(run_info::describeCpu("Some CPU", 0, 8) == "Some CPU (8 threads)", "no core count from the system");
    check(run_info::describeCpu("Some CPU", 1, 1) == "Some CPU (1 core, 1 thread)", "singular");
    check(run_info::describeCpu("", 0, 0) == "unknown", "nothing known");

    // This machine's own CPU: whatever it is, it has a name and at least one thread
    const std::string cpu = run_info::cpu();
    check(!cpu.empty() && cpu.find("thread") != std::string::npos, "this CPU is described");
    check(cpu.find("  ") == std::string::npos && cpu.front() != ' ', "and tidied");
    printf("this CPU: %s\n", cpu.c_str());

    // The line before anything is set, and after
    check(run_info::line() == "[run] unknown; CPU " + cpu + "; graphics unknown; settings unknown", "nothing set yet");
    run_info::setBuild("30e5912 (main, built 2026-11-15), Title Update 2, Linux");
    run_info::setGraphics("AMD Radeon RX 9070 XT (RADV GFX1201) (driver radv Mesa 25.2.4)");
    run_info::setSettings("resolution scale 2, 60 fps, anisotropic filtering 16x, matches at 1280x720");
    check(run_info::line() == "[run] 30e5912 (main, built 2026-11-15), Title Update 2, Linux; CPU " + cpu +
                                  "; graphics AMD Radeon RX 9070 XT (RADV GFX1201) (driver radv Mesa 25.2.4); "
                                  "resolution scale 2, 60 fps, anisotropic filtering 16x, matches at 1280x720",
          "every piece on the line");
    check(run_info::line().find('\n') == std::string::npos, "one line");

    // Due once every kEverySeconds calls: not in the first seconds (the top of the log has just said
    // it all), then at 5 minutes, 10 minutes...
    uint32_t dueAt[3] = {}, found = 0;
    for (uint32_t second = 1; second <= run_info::kEverySeconds * 3; second++)
        if (run_info::due() && found < 3)
            dueAt[found++] = second;
    check(found == 3 && dueAt[0] == run_info::kEverySeconds && dueAt[1] == run_info::kEverySeconds * 2 && dueAt[2] == run_info::kEverySeconds * 3,
          "due every kEverySeconds seconds");

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
