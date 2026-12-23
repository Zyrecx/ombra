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
    static double SinceProcessStartMs() {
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
