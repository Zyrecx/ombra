// Where the overlay's opening time goes, in ms since the process was created: a log line after
// "overlay shown" carries it, so a report of a slow open says which step was slow. Main thread only.
#pragma once

#include "ombra-ui/machine.h"

#include <chrono>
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
    // The process's age places the first mark, a steady clock the rest: a clock change while the overlay opens
    // doesn't skew them.
    static double SinceProcessStartMs() {
        using Clock = std::chrono::steady_clock;
        static const double            first = ProcessAgeMs();
        static const Clock::time_point base  = Clock::now();
        return first + std::chrono::duration<double, std::milli>(Clock::now() - base).count();
    }
};

}  // namespace ombra_ui
