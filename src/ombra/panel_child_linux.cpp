#include "ombra/panel_child.h"

#include "ombra/log.h"

#include <algorithm>
#include <climits>

#include <poll.h>

namespace ombra {

// TODO: start it, once the engine runs on Linux and has panels to draw.
std::unique_ptr<PanelChild> StartPanelChild(const PanelChild::Launch&) {
    Log::Warn("panels: not drawn on Linux yet");
    return nullptr;
}

bool WaitForPanelChild(const StopEvent& stop, WakeEvent& wake, const PanelChild*, uint32_t ms) {
    pollfd on[] = {{stop.Native(), POLLIN, 0}, {wake.Native(), POLLIN, 0}};
    poll(on, 2, ms == WakeEvent::kForever ? -1 : static_cast<int>(std::min<uint32_t>(ms, INT_MAX)));
    if (on[1].revents & POLLIN) wake.Wait(0);  // poll doesn't clear it
    return false;
}

}  // namespace ombra
