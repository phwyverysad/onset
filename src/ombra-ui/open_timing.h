// Where the overlay's opening time goes, in ms since the process was created: a log line after
// "overlay shown" carries it, so a report of a slow open says which step was slow. Main thread only.
#pragma once

#include <windows.h>

#include <cstdio>
#include <string>

namespace ombra_ui {

class OpenTiming {
public:
    static void Mark(const char* step) {
        char part[48];
        std::snprintf(part, sizeof(part), "%s%s %.0f", Text().empty() ? "" : ", ", step, SinceProcessStartMs());
        Text() += part;
    }
    static const std::string& Summary() { return Text(); }

private:
    static std::string& Text() {
        static std::string text;
        return text;
    }
    // The system clock places the first mark, the performance counter the rest: a clock change while
    // the overlay opens doesn't skew them.
    static double SinceProcessStartMs() {
        static const double        first = SystemClockSinceStartMs();
        static const LARGE_INTEGER base  = Counter();
        LARGE_INTEGER              frequency{};
        QueryPerformanceFrequency(&frequency);
        return first + static_cast<double>(Counter().QuadPart - base.QuadPart) * 1000.0 /
                           static_cast<double>(frequency.QuadPart);
    }
    static LARGE_INTEGER Counter() {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return now;
    }
    static double SystemClockSinceStartMs() {
        FILETIME created{}, exited{}, kernel{}, user{}, now{};
        if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return 0.0;
        GetSystemTimePreciseAsFileTime(&now);
        const auto ticks = [](const FILETIME& t) {
            return static_cast<long long>((static_cast<unsigned long long>(t.dwHighDateTime) << 32) | t.dwLowDateTime);
        };
        return static_cast<double>(ticks(now) - ticks(created)) / 1e4;
    }
};

}  // namespace ombra_ui
