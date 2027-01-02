#include "ombra/engine_window.h"

#include "ombra/engine_loop.h"

#include <cerrno>
#include <utility>

#include <signal.h>

namespace ombra {

namespace {

// TODO: the displays' state (each desktop has its own way to tell) and a tray icon.
class NoWindow final : public EngineWindow {
public:
    bool        DisplayOff() const override { return false; }
    void        SetDisplaySink(std::function<void(bool)> sink) override { if (sink) sink(false); }
    EngineTray* ShowTray(const std::string&, const std::string&) override { return nullptr; }
    void        HideTray() override {}
};

// TODO: the GlobalShortcuts portal. Until then every combo is reported as not bound,
// and a changed one as it was at the start: RequestApply has to have the loop call ApplyPending.
class NoHotkeys final : public HotkeyBackend {
public:
    void               SetPolicy(HotkeyPolicy) override {}
    HotkeyRegistration Register(int, HotkeyBinding) override { return {}; }
    void               UnregisterAll() override {}
    void               SetForegroundGame(const std::wstring&) override {}
    void               RequestApply() override {}
    void               SetLeaseTimer(bool) override {}
};

// In a signal handler: QuitEngineLoop only sets a flag and writes to an eventfd.
void OnStopSignal(int) {
    const int error = errno;
    QuitEngineLoop();
    errno = error;
}

}  // namespace

std::unique_ptr<EngineWindow> EngineWindow::Open() { return std::make_unique<NoWindow>(); }

std::unique_ptr<HotkeyRegistry> MakeHotkeys(std::vector<HotkeyActionSpec> actions, HotkeyPolicy policy, EngineWindow*) {
    return std::make_unique<HotkeyRegistry>(std::move(actions), std::make_unique<NoHotkeys>(), policy);
}

// A handler, not a blocked signal: programs the engine starts would inherit the block.
void StopOnCtrlC(bool on) {
    struct sigaction action{};
    action.sa_handler = on ? OnStopSignal : SIG_DFL;
    action.sa_flags   = SA_RESTART;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
}

void RunEngineLoop() { WaitForEngineQuit(); }

}  // namespace ombra
