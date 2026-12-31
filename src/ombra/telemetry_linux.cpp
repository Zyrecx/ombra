// The events file only so far: no TelemetrySampler on Linux yet.
#include "ombra/telemetry.h"
#include "ombra/telemetry_platform.h"

#include <algorithm>
#include <fstream>
#include <sstream>

#include <time.h>
#include <unistd.h>

namespace ombra {

namespace telemetry_detail {

double UptimeSeconds() {
    std::ifstream file("/proc/self/stat");
    std::string   stat;
    std::getline(file, stat);
    // The program's name, in brackets, may hold spaces and brackets itself; the start is the 20th field after it.
    std::istringstream fields(stat.substr(std::min(stat.size(), stat.rfind(')') + 1)));
    std::string        skipped;
    for (int i = 0; i < 19; ++i) fields >> skipped;
    double   start = 0;
    timespec now{};
    if (!(fields >> start) || clock_gettime(CLOCK_BOOTTIME, &now) != 0) return 0;
    return static_cast<double>(now.tv_sec) + static_cast<double>(now.tv_nsec) / 1e9 -
           start / static_cast<double>(sysconf(_SC_CLK_TCK));
}

}  // namespace telemetry_detail

// Private is what the process alone holds, in memory or swapped out: proc(5) status, in kB.
bool GetProcessRssMb(double& ws_mb, double& private_mb) {
    std::ifstream status("/proc/self/status");
    double        resident = -1, anonymous = -1, swapped = 0;
    for (std::string line; std::getline(status, line);) {
        std::istringstream fields(line);
        std::string        name;
        double             kb = 0;
        if (!(fields >> name >> kb)) continue;
        if (name == "VmRSS:") resident = kb;
        if (name == "RssAnon:") anonymous = kb;
        if (name == "VmSwap:") swapped = kb;
    }
    if (resident < 0 || anonymous < 0) return false;
    ws_mb      = resident / 1024.0;
    private_mb = (anonymous + swapped) / 1024.0;
    return true;
}

double Telemetry::LastGpuDedicatedMb() { return -1.0; }

}  // namespace ombra
