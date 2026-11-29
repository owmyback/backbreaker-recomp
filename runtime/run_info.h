#pragma once
#include <cstdint>
#include <string>

// What a run is, on one log line: the build, the CPU, the graphics card and the settings (#185).
// The top of the log says all of it, each in its own line, but a player's report carries only the
// log's last 2 MiB: after a long session those lines are gone, and a performance report can't be
// read without them. So the line is repeated every few minutes, and the end of any log has one.
namespace run_info
{
    // "AMD Ryzen 5 5600X 6-Core Processor (6 cores, 12 threads)": the name the CPU gives itself,
    // and how many cores and hardware threads the system lets the game use
    std::string cpu();

    // The pieces, as the top of the log learns them. main() sets the build and the settings, the
    // Vulkan context sets the graphics card once it has picked one.
    void setBuild(const std::string& build);
    void setGraphics(const std::string& graphics);
    void setSettings(const std::string& settings);

    // "[run] <build>; CPU <cpu>; graphics <card>; <settings>" - a piece not set yet reads "unknown"
    std::string line();

    // Called once a second (the GPU thread's status line): true every kEverySeconds calls, when
    // the line is due again
    constexpr uint32_t kEverySeconds = 300;
    bool due();

    // A CPU's name as CPUID gives it has padding at either end and runs of spaces inside
    // ("Intel(R) Core(TM) i7-4770K CPU @ 3.50GHz" is padded to 48 bytes): one space between words
    std::string tidyName(const std::string& raw);

    // The cores and threads in words; a count of 0 is one the system didn't give and is left out
    std::string describeCpu(const std::string& name, unsigned cores, unsigned threads);
}
