// The run on one log line, repeated every few minutes (#185): see run_info.h.
#include "run_info.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif

#ifdef _WIN32
#include <vector>
#include <windows.h>
#else
#include <fstream>
#include <set>
#include <utility>
#endif

namespace run_info
{
    namespace
    {
        std::mutex g_lock;
        std::string g_build, g_graphics, g_settings;
        std::atomic<uint32_t> g_seconds{0};

        std::string cpuidName()
        {
#if defined(__x86_64__) || defined(__i386__)
            if (__get_cpuid_max(0x80000000, nullptr) < 0x80000004)
                return {};
            char name[49] = {};
            for (unsigned leaf = 0; leaf < 3; leaf++)
            {
                unsigned regs[4] = {};
                __get_cpuid(0x80000002 + leaf, &regs[0], &regs[1], &regs[2], &regs[3]);
                std::memcpy(name + leaf * 16, regs, 16);
            }
            return name;
#else
            return {};
#endif
        }

        // Physical cores (a core with two hardware threads counts once); 0 when the system doesn't say
        unsigned coreCount()
        {
#ifdef _WIN32
            DWORD bytes = 0;
            GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &bytes);
            if (!bytes)
                return 0;
            std::vector<uint8_t> buffer(bytes);
            if (!GetLogicalProcessorInformationEx(RelationProcessorCore, (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buffer.data(), &bytes))
                return 0;
            unsigned cores = 0;
            for (DWORD at = 0; at + sizeof(DWORD) * 2 <= bytes;)
            {
                auto* entry = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)(buffer.data() + at);
                if (!entry->Size)
                    break;
                if (entry->Relationship == RelationProcessorCore)
                    cores++;
                at += entry->Size;
            }
            return cores;
#else
            // /proc/cpuinfo has one block per hardware thread, each with its package and its core
            std::ifstream f("/proc/cpuinfo");
            std::set<std::pair<long, long>> cores;
            long package = 0;
            for (std::string l; std::getline(f, l);)
            {
                const size_t colon = l.find(':');
                if (colon == std::string::npos)
                    continue;
                if (l.compare(0, 11, "physical id") == 0)
                    package = std::strtol(l.c_str() + colon + 1, nullptr, 10);
                else if (l.compare(0, 7, "core id") == 0)
                    cores.insert({ package, std::strtol(l.c_str() + colon + 1, nullptr, 10) });
            }
            return unsigned(cores.size());
#endif
        }
    }

    std::string tidyName(const std::string& raw)
    {
        std::string out;
        for (char ch : raw)
        {
            const bool space = ch == ' ' || ch == '\t' || ch == '\0';
            if (!space)
                out += ch;
            else if (!out.empty() && out.back() != ' ')
                out += ' ';
        }
        if (!out.empty() && out.back() == ' ')
            out.pop_back();
        return out;
    }

    std::string describeCpu(const std::string& name, unsigned cores, unsigned threads)
    {
        std::string out = name.empty() ? "unknown" : name;
        std::string counts;
        if (cores)
            counts = std::to_string(cores) + (cores == 1 ? " core" : " cores");
        if (threads)
            counts += (counts.empty() ? "" : ", ") + std::to_string(threads) + (threads == 1 ? " thread" : " threads");
        return counts.empty() ? out : out + " (" + counts + ")";
    }

    std::string cpu()
    {
        static const std::string text = describeCpu(tidyName(cpuidName()), coreCount(), std::thread::hardware_concurrency());
        return text;
    }

    void setBuild(const std::string& build) { std::lock_guard g(g_lock); g_build = build; }
    void setGraphics(const std::string& graphics) { std::lock_guard g(g_lock); g_graphics = graphics; }
    void setSettings(const std::string& settings) { std::lock_guard g(g_lock); g_settings = settings; }

    std::string line()
    {
        const std::string processor = cpu();
        std::lock_guard g(g_lock);
        auto orUnknown = [](const std::string& s) { return s.empty() ? std::string("unknown") : s; };
        return "[run] " + orUnknown(g_build) + "; CPU " + processor + "; graphics " + orUnknown(g_graphics) + "; " +
               (g_settings.empty() ? std::string("settings unknown") : g_settings);
    }

    bool due() { return ++g_seconds % kEverySeconds == 0; }
}
