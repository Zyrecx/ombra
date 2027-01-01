// Exclusive fullscreen on Linux: Wayland has none, a fullscreen window is composited like any other.
#include "ombra/fullscreen.h"

namespace ombra {

FullscreenFlag ReadFullscreenFlag(const std::wstring&) { return FullscreenFlag::None; }
bool           ClearUserFullscreenFlag(const std::wstring&) { return true; }

bool AnyDisplayOwnedExclusively() { return false; }
bool OwnsDisplayExclusively(uint64_t) { return false; }
bool GameOwnsDisplay(uint64_t) { return false; }

}  // namespace ombra
