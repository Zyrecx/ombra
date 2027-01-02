#include "ombra/capture_picker.h"

namespace ombra {

const MonitorInfo* FindMonitor(const std::vector<MonitorInfo>& monitors, const std::string& device) {
    if (!device.empty() && device != "primary")
        for (const MonitorInfo& m : monitors)
            if (m.device == device) return &m;
    // Capture records the primary for a device that's gone (capture.cpp, ResolveMonitorByDevice).
    for (const MonitorInfo& m : monitors)
        if (m.primary) return &m;
    return nullptr;
}

}  // namespace ombra
