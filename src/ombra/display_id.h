// The displays that are on, and an identity for each that survives being unplugged: \\.\DISPLAYn is
// handed out anew and may be another display's next time.
#pragma once

#include "ombra/pixels.h"

#include <string>
#include <vector>

namespace ombra {

struct ActiveDisplay {
    std::string id;      // Windows' path of the monitor on its port: kept across unplugging and restarts
    std::string name;    // what the monitor calls itself ("Q27G4"); a laptop's own often has none
    std::string device;  // "\\.\DISPLAY1", for now only
    bool        internal = false;  // the laptop's own
    PixelRect   bounds{};          // on the desktop
    bool operator==(const ActiveDisplay& o) const {
        return id == o.id && name == o.name && device == o.device && internal == o.internal && SameRect(bounds, o.bounds);
    }
};

// By place on the desktop, left to right. Two that show the same picture share a `device`. Empty if Windows won't say.
// Windows only (display_id_win.cpp).
std::vector<ActiveDisplay> ActiveDisplays();

// The main display's `device`. Empty if the system has none to name: always on Linux, where Wayland doesn't say.
std::string PrimaryDisplayDevice();

// The display `id` names, or -1. On another port a monitor's id differs: the only one of its model stands for it
// then, unless `alike`: it had a twin (HasTwin), which would be taken for it.
int FindDisplay(const std::vector<ActiveDisplay>& displays, const std::string& id, bool alike = false);

// Whether another display of the same model as `id` is on.
bool HasTwin(const std::vector<ActiveDisplay>& displays, const std::string& id);

}  // namespace ombra
