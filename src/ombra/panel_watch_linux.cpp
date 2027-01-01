#include "ombra/panel_watch.h"

namespace ombra {

// TODO: with the list of windows (window_target_linux.cpp), which Wayland gives to no program.
PanelScreen LookForPanels(uint32_t) { return PanelsShown::kNoGame; }

}  // namespace ombra
