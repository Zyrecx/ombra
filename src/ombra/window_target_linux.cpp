#include "ombra/window_target.h"

namespace ombra {

// TODO: Wayland lets no program list the others' windows; each desktop needs its own way.
std::vector<WindowCandidate> SnapshotTargetWindows() { return {}; }

}  // namespace ombra
