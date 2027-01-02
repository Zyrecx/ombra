#include "ombra/ui_process.h"

#include "ombra/log.h"

#include <mutex>

namespace ombra {

namespace {
void SayNotShown() {
    static std::once_flag said;
    std::call_once(said, [] { Log::Warn("toasts: not shown on Linux yet"); });
}
}  // namespace

// TODO: start them, once ombra-ui has --toast and --panels on Linux.
std::unique_ptr<ToastProcess> StartToast(const std::wstring&, ToastChannel*) {
    SayNotShown();
    return nullptr;
}
std::unique_ptr<ToastChannel> OpenSaveToastChannel() {
    SayNotShown();
    return nullptr;
}
std::unique_ptr<ToastChannel> OpenInfoToastChannel() {
    SayNotShown();
    return nullptr;
}

PanelChild::Handle StartPanelsUi(PanelChild::Handle) { return WakeEvent::kNoHandle; }

}  // namespace ombra
