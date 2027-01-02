// The events file only so far: the sampler does nothing on Linux yet.
#include "ombra/proc_linux.h"
#include "ombra/telemetry.h"
#include "ombra/telemetry_platform.h"

#include <fstream>
#include <sstream>
#include <utility>

#include <unistd.h>

namespace ombra {

namespace telemetry_detail {

double UptimeSeconds() { return ProcessAgeSeconds(getpid()).value_or(0); }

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

TelemetrySampler::TelemetrySampler(Probe probe, std::chrono::seconds interval) : probe_(std::move(probe)), interval_(interval) {}
TelemetrySampler::~TelemetrySampler() = default;

}  // namespace ombra
