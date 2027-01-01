// The supervisor's system half on Windows: WGC capture, the DXGI adapters, the vendor encoders.
#include "ombra/supervisor_system.h"

#include "ombra/capture.h"
#include "ombra/gputopo.h"
#include "ombra/log.h"
#include "ombra/window_target.h"

#include <windows.h>

#include <winrt/base.h>

namespace ombra::supervisor_system {

bool GuardBuild(const char* context, const std::function<bool()>& build) {
    try {
        return build();
    } catch (winrt::hresult_error const& e) {
        Log::Warn("%s: the build threw 0x%08lX %ls", context,
                  static_cast<unsigned long>(static_cast<HRESULT>(e.code())), e.message().c_str());
        return false;
    }
}

std::unique_ptr<ICaptureSource> MakeCapture() { return std::make_unique<Capture>(); }
std::unique_ptr<IVideoEncoder>  MakeEncoder(EncoderBackend backend) { return CreateVideoEncoder(backend); }

std::optional<EncodeAdapter> ResolveAdapter(const std::string& preference, const CaptureTarget& target,
                                            const AdapterId* exclude, const AdapterId* game_gpu) {
    // A window's monitor is wherever the window Capture will pick is now; a move to a monitor on
    // another GPU is caught by the supervisor's periodic recheck.
    HMONITOR monitor = nullptr;
    if (target.mode == CaptureTarget::Mode::Window) {
        const std::vector<WindowCandidate> windows = SnapshotTargetWindows();
        if (const int pick = ChooseWindowToOpen(target.window, windows, target.preferred_window); pick >= 0)
            monitor = MonitorFromWindow(reinterpret_cast<HWND>(windows[static_cast<size_t>(pick)].id), MONITOR_DEFAULTTONULL);
    } else {
        monitor = MonitorForDevice(target.monitor_device);
    }
    return ResolveEncodeAdapter(preference, monitor, exclude, game_gpu);
}

std::vector<AdapterFacts> ListAdapters() { return EnumerateAdapters(nullptr); }
bool                      RuntimeReplaced() { return AmfRuntimeReplaced(); }
EncoderHealthResult CheckHealth(const EncoderHealthRequest& req, WakeEvent* stop) { return CheckEncoderHealth(req, stop); }

bool DisplayShows(const std::string& monitor_device) { return DisplayShowsMonitor(monitor_device); }
int  DisplayPaths() { return ActiveDisplayPaths(); }
bool WindowExists(uint64_t id) { return IsWindow(reinterpret_cast<HWND>(id)) != FALSE; }

}  // namespace ombra::supervisor_system
