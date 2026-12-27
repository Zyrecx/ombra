#include "ombra/panel_watch.h"

#include "ombra/fullscreen.h"
#include "ombra/log.h"
#include "ombra/util.h"

#include <algorithm>
#include <utility>

namespace ombra {

namespace {

// From the first look after a Nudge to the second: the event may come before the window is minimized or restored.
constexpr DWORD kSwitchedMs = 200;

// Whether a look still has to wait: `seen` is when the first one saw it (0: this one does), `enough` how long it has to last.
bool TooSoon(int64_t& seen, int64_t now, int64_t enough) {
    if (!seen) seen = now;
    return now - seen < enough;
}

}  // namespace

PanelScreen LookForPanels(uint32_t pid) {
    const std::vector<WindowCandidate> windows = SnapshotTargetWindows();
    const int                          game    = GameWindowOf(windows, pid);
    PanelScreen                        out = DecidePanels(windows, game, game >= 0 && GameOwnsDisplay(windows[static_cast<size_t>(game)].id));
    out.displays = ActiveDisplays();
    out.covered  = CoveredDisplays(windows, out.displays, pid);
    if (game >= 0) {
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        const HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(windows[static_cast<size_t>(game)].id));
        if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &info)) out.game_device = NarrowUtf8(info.szDevice);
    }
    return out;
}

void PanelWatch::Watch(std::optional<uint32_t> pid) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_ || pid == pid_) return;
    pid_  = pid;
    told_ = std::nullopt;
    owned_ = true;
    back_ = lost_ = bare_ = 0;
    soon_  = 0;
    if (!pid) {
        if (timer_) SetThreadpoolTimer(timer_, nullptr, 0, 0);
        return;
    }
    if (!timer_) timer_ = CreateThreadpoolTimer(&PanelWatch::OnTimer, this, nullptr);
    if (!timer_) {
        Log::Warn("panels: no thread pool: none are shown");
        return;
    }
    if (!looking_) ArmLocked(0);
}

void PanelWatch::Nudge() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_ || !pid_ || !timer_) return;
    soon_ = 2;
    if (!looking_) ArmLocked(0);
}

std::optional<PanelScreen> PanelWatch::Now() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return told_;
}

void PanelWatch::Stop() {
    PTP_TIMER timer = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
        pid_     = std::nullopt;
        told_    = std::nullopt;
        timer    = std::exchange(timer_, nullptr);
    }
    if (!timer) return;
    SetThreadpoolTimer(timer, nullptr, 0, 0);
    WaitForThreadpoolTimerCallbacks(timer, TRUE);
    CloseThreadpoolTimer(timer);
}

void PanelWatch::ArmLocked(DWORD ms) {
    ULARGE_INTEGER due{};
    due.QuadPart = static_cast<ULONGLONG>(-static_cast<LONGLONG>(ms) * 10000);
    FILETIME at{due.LowPart, due.HighPart};
    SetThreadpoolTimer(timer_, &at, 0, 0);
}

void CALLBACK PanelWatch::OnTimer(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER) {
    static_cast<PanelWatch*>(context)->Tick();
}

void PanelWatch::Tick() {
    uint32_t pid = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_ || !pid_ || looking_) return;
        looking_ = true;
        pid      = *pid_;
        if (soon_) --soon_;
    }
    PanelScreen now  = look_(pid);
    bool        tell = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        looking_ = false;
        if (stopped_ || !pid_) return;
        if (pid_ != pid) {  // another game meanwhile
            ArmLocked(0);
            return;
        }
        // The looks a Nudge brings are close together, so what has to last is timed, not counted in looks. Less than
        // a period: the timer isn't exact.
        const int64_t at     = QpcNow();
        const int64_t enough = QpcFrequency() * period_ms_ / 1000 * 3 / 4;
        if (now.game_device.empty() && told_) now.game_device = told_->game_device;  // where its next window is likely
        // While the displays are being switched Windows may leave one out, or say nothing at all: a panel
        // there would jump over the game and back.
        const bool lost = told_ && std::any_of(told_->displays.begin(), told_->displays.end(), [&](const ActiveDisplay& was) {
            return std::none_of(now.displays.begin(), now.displays.end(), [&](const ActiveDisplay& d) { return d.id == was.id; });
        });
        if (!lost) lost_ = 0;
        else if (TooSoon(lost_, at, enough) || now.displays.empty()) now.displays = told_->displays;
        else lost_ = 0;
        // The same for what hides them: a program changing its window, or a switch from one to another.
        const bool bare = told_ && std::any_of(told_->covered.begin(), told_->covered.end(), [&](const std::string& was) {
            return std::find(now.covered.begin(), now.covered.end(), was) == now.covered.end();
        });
        const bool hold = bare && TooSoon(bare_, at, enough);
        if (!hold) bare_ = 0;
        if (hold)
            for (const std::string& was : told_->covered)
                if (std::find(now.covered.begin(), now.covered.end(), was) == now.covered.end()) now.covered.push_back(was);
        std::sort(now.covered.begin(), now.covered.end());
        // Hidden and shown at once: either costs the game about one late frame. But one that had its display
        // to itself takes it back only a moment after its window returns, and no panel may come between. Any game
        // may be one until it was seen without.
        if (now.game == PanelsShown::kFullscreen) owned_ = true;
        const bool again = owned_ && now.game == PanelsShown::kShown && told_ && told_->game != now.game;
        const bool wait  = again && TooSoon(back_, at, enough);
        if (wait) now.game = told_->game;
        else back_ = 0;
        if (now.game == PanelsShown::kShown) owned_ = false;
        tell  = told_ != now;
        if (tell) told_ = std::move(now);
        ArmLocked(soon_ == 2 ? 0 : soon_ ? (std::min)(kSwitchedMs, period_ms_) : period_ms_);
    }
    if (tell) changed_();
}

}  // namespace ombra
