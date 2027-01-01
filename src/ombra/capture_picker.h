// What Settings' display and window pickers show: every display and window that can be recorded, and
// a picture of one.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ombra {

// One connected display, for the Settings monitor picker (list_monitors pipe query) -- independent
// of capture.monitors' *chosen* list (config.h's MonitorSpec/ResolveCaptureMonitors), this reports
// every display Windows currently knows about so the UI can offer them all as toggles. `device` is
// the same "\\.\DISPLAYn" string MonitorSpec::device expects, so a UI-picked entry round-trips
// straight into capture.monitors with no translation.
struct MonitorInfo {
    std::string device;
    std::string label;  // "Primary" or the bare "DISPLAYn" (same stripping as MonitorSpec::label)
    // Physical pixels on the virtual desktop; left/top go negative for a screen left of or above
    // the primary.
    int32_t     left = 0;
    int32_t     top = 0;
    uint32_t    width = 0;
    uint32_t    height = 0;
    bool        primary = false;
};
std::vector<MonitorInfo> EnumerateAllMonitors();
// The entry of `monitors` that capture records for a capture.monitors device: the one whose
// MonitorInfo::device it names, else (also for "primary" or empty) the primary, as capture falls
// back. Null when no monitor is primary (none is active yet, as at sign-in).
const MonitorInfo* FindMonitor(const std::vector<MonitorInfo>& monitors, const std::string& device);

// One capturable top-level window, for the Settings window-target picker (list_windows pipe
// query). Built from SnapshotTargetWindows (window_target.h), the same list Capture::Open() picks
// from, minus untitled windows.
struct WindowInfo {
    std::string title;
    std::string process;     // exe filename only (e.g. "notepad.exe")
    std::string image_path;  // full path; empty when the process couldn't be queried
    bool        minimized      = false;
    bool        foreground     = false;
    bool        covers_monitor = false;
    int64_t     area           = 0;
    // A same-session key for "which window do I screenshot right now" only -- never persisted.
    uint64_t hwnd = 0;
};
std::vector<WindowInfo> EnumerateCapturableWindows();

// Result of a one-shot thumbnail capture for the window-picker grid.
struct ThumbnailResult {
    bool        ok = false;
    std::string error;  // set when !ok -- a routine, retryable condition (window closed in the
                         // gap between list_windows and this call, no device, WGC session
                         // failed to open), never a reason to die() the whole engine.
    uint32_t    width = 0;
    uint32_t    height = 0;
};

// Opens a short-lived WGC session against `hwnd` (WindowInfo::hwnd; must still be a valid, visible top-level
// window), grabs one frame, downsamples it so neither dimension exceeds `max_dim`, and writes it
// as a PNG to `out_path` (WriteBgraPng, screenshot.h). Never die()s -- unlike Capture::Open(),
// every failure here returns ok=false with a reason, since this backs a Settings picker that must
// survive any single tile failing without taking the recording engine down with it.
//
// Deliberately not a Capture method: Capture's multi-slot push-model design (kSlots, the
// FrameArrived subscription, ClaimSlotForEncoding) exists for a long-lived encode pipeline this
// one-shot grab doesn't need. Its device is the default hardware adapter, not the encode adapter.
//
// Must be called with COM already initialized MTA on the caller's thread -- same contract
// WriteBgraPng already has.
ThumbnailResult CaptureWindowThumbnailToPng(uint64_t hwnd, uint32_t max_dim, const std::wstring& out_path);

// Same one-shot shape as CaptureWindowThumbnailToPng above (own D3D11 device + WGC session, never
// die()s), for the Settings monitor picker instead of the window picker. `device` is a
// MonitorInfo::device string (list_monitors) -- resolved to a live HMONITOR the same way
// Capture::Open() resolves capture.monitors entries (ResolveMonitorByDevice, capture.cpp).
ThumbnailResult CaptureMonitorThumbnailToPng(const std::string& device, uint32_t max_dim, const std::wstring& out_path);

}  // namespace ombra
