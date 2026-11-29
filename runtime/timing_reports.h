#pragma once
// The timing reports in the log (#73, #121, #146): BB_PERF's [perf] line every second, its thread
// times and [hitch] reports, BB_CP_TIME's line for the command processor and BB_GPU_TIME's for the
// GPU. They were three environment variables, which a player on Windows has no easy way to set, and
// a performance report can't be read without them (#185): timing_reports=1 in settings.ini (or
// --timing-reports 1) turns on the three together. The variables still work, and say more: a
// BB_GPU_TIME of 2 or 3 adds detail the setting doesn't ask for.
#include <cstdlib>

namespace timing_reports
{
    struct State
    {
        bool perf = false;   // BB_PERF: set to anything
        bool cpTime = false; // BB_CP_TIME: set to anything (its line is one of BB_PERF's)
        int gpuTime = 0;     // BB_GPU_TIME: 0 not set, 1 by kind of work, 2 with detail, 3 with draws
    };

    // What the three variables ask for; a null pointer is a variable that isn't set
    inline State fromEnvironment(const char* perf, const char* cpTime, const char* gpuTime)
    {
        State s;
        s.perf = perf != nullptr;
        s.cpTime = cpTime != nullptr;
        s.gpuTime = !gpuTime ? 0 : gpuTime[0] >= '3' ? 3 : gpuTime[0] >= '2' ? 2 : 1;
        return s;
    }

    // The setting: the three together, keeping a higher BB_GPU_TIME
    inline State withSetting(State s)
    {
        s.perf = s.cpTime = true;
        if (s.gpuTime < 1) s.gpuTime = 1;
        return s;
    }

    // Read when the process starts. An inline variable, so in every file that includes this it is
    // set before that file's own globals that read it.
    inline State g_state = fromEnvironment(std::getenv("BB_PERF"), std::getenv("BB_CP_TIME"), std::getenv("BB_GPU_TIME"));

    // main(), once the settings are read and before the game's threads start
    inline void turnOn() { g_state = withSetting(g_state); }

    inline bool perf() { return g_state.perf; }
    inline bool cpTime() { return g_state.cpTime; }
    inline int gpuTime() { return g_state.gpuTime; }
}
