// Looks where on-screen panels may be up (panel_visibility.h), during a game or on the desktop, and tells
// when that changes: at once when the window in front changes (Nudge), and once a second for the rest, such
// as a window moved over the game. Costs nothing while no add-on has a panel up: no timer, no look.
#pragma once

#include "ombra/panel_visibility.h"

#include <windows.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>

namespace ombra {

// One look at the screen, for the game with process `pid`; 0: no game runs.
PanelScreen LookForPanels(uint32_t pid);

class PanelWatch {
public:
    using Look = std::function<PanelScreen(uint32_t pid)>;
    // Now() differs. On a thread-pool thread, under none of the watch's locks: by the time it runs
    // Now() may have moved on, so ask it.
    using Changed = std::function<void()>;

    PanelWatch(Look look, Changed changed, DWORD period_ms = 1000)
        : look_(std::move(look)), changed_(std::move(changed)), period_ms_(period_ms) {}
    ~PanelWatch() { Stop(); }
    PanelWatch(const PanelWatch&) = delete;
    PanelWatch& operator=(const PanelWatch&) = delete;

    // The game to look at from now on, 0 for the desktop alone; nullopt rests. Another game is told anew,
    // the same one changes nothing. Never waits for a look.
    void Watch(std::optional<uint32_t> pid);
    // The window in front changed: looks now, and once more when Windows has finished the switch. Any thread;
    // never waits for a look.
    void Nudge();
    // The last look at what is watched now; nullopt before the first.
    std::optional<PanelScreen> Now() const;
    // Ends the timer, waiting for a look under way: not under a lock `changed` takes.
    void Stop();

private:
    static void CALLBACK OnTimer(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER);
    void Tick();
    void ArmLocked(DWORD ms);

    const Look    look_;
    const Changed changed_;
    const DWORD   period_ms_;

    mutable std::mutex         mutex_;  // never held across a look
    std::optional<uint32_t>    pid_;
    std::optional<PanelScreen> told_;          // about pid_
    bool                       owned_ = true;  // the game last had its display to itself, or was never seen without
    // Since when (QPC; 0: not now) every look has seen what only counts once it lasts about a period:
    int64_t                    back_ = 0;  // such a game shown without
    int64_t                    lost_ = 0;  // a display missing
    int64_t                    bare_ = 0;  // a program in fullscreen gone
    PTP_TIMER                  timer_   = nullptr;  // made by the first Watch
    bool                       looking_ = false;    // a look is under way, and arms the next
    int                        soon_    = 0;        // looks a Nudge still wants
    bool                       stopped_ = false;
};

}  // namespace ombra
