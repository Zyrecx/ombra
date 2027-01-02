#include "ombra/capture_picker.h"

namespace ombra {

// TODO: Wayland lets no program list the displays' pictures or the others' windows; each desktop, or its portal's
// own picker, needs its own way.
std::vector<MonitorInfo> EnumerateAllMonitors() { return {}; }
std::vector<WindowInfo>  EnumerateCapturableWindows() { return {}; }

namespace {
ThumbnailResult NoPicture() {
    ThumbnailResult none;
    none.error = "previews aren't available on Linux yet";
    return none;
}
}  // namespace

ThumbnailResult CaptureWindowThumbnailToPng(uint64_t, uint32_t, const std::wstring&) { return NoPicture(); }
ThumbnailResult CaptureMonitorThumbnailToPng(const std::string&, uint32_t, const std::wstring&) { return NoPicture(); }

}  // namespace ombra
