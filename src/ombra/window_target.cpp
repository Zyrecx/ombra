#include "ombra/window_target.h"
#include "ombra/brand.h"
#include "ombra/util.h"

namespace ombra {

namespace {

// Strict "a outranks b" for a fresh pick.
bool Outranks(const WindowCandidate& a, const WindowCandidate& b) {
    if (a.minimized != b.minimized) return !a.minimized;
    if (a.foreground != b.foreground) return a.foreground;
    if (a.covers_monitor != b.covers_monitor) return a.covers_monitor;
    return a.area > b.area;
}

}  // namespace

bool IsOmbraImage(const std::wstring& image_path) {
    const size_t       slash = image_path.find_last_of(L"\\/");
    const std::wstring name  = LowerCase(slash == std::wstring::npos ? image_path : image_path.substr(slash + 1));
    return name == L"" OMBRA_ENGINE_EXE || name == L"" OMBRA_UI_EXE;
}

std::wstring NormalizeFolderPath(const std::wstring& path) {
    std::wstring out = LowerCase(path);
    for (wchar_t& c : out)
        if (c == L'/') c = L'\\';
    while (!out.empty() && out.back() == L'\\') out.pop_back();
    return out;
}

WindowSwitchAction StepWindowSwitch(WindowSwitchState& state, uint64_t want, uint64_t current,
                                    bool current_exists, int64_t now_ms, int64_t settle_ms) {
    if (want == current || (want == 0 && current != 0 && !current_exists)) {
        state.pending = false;
        return WindowSwitchAction::None;
    }
    if (!state.pending || state.to != want) {
        state.pending  = true;
        state.to       = want;
        state.since_ms = now_ms;
        return WindowSwitchAction::Wait;
    }
    if (now_ms - state.since_ms < settle_ms) return WindowSwitchAction::Wait;
    state.pending = false;
    return WindowSwitchAction::Switch;
}

bool WindowMatchesTarget(const WindowTarget& target, const WindowCandidate& w) {
    if (IsOmbraImage(w.image_path)) return false;
    if (target.is_game) return !w.image_path.empty() && target.is_game(w.image_path);
    if (target.match.empty()) return false;
    const std::wstring want = LowerCase(target.match);
    return LowerCase(w.title).find(want) != std::wstring::npos || LowerCase(w.image_path).find(want) != std::wstring::npos;
}

int ChooseTargetWindow(const WindowTarget& target, const std::vector<WindowCandidate>& windows,
                       uint64_t current_id) {
    int best    = -1;
    int current = -1;
    for (size_t i = 0; i < windows.size(); ++i) {
        if (!WindowMatchesTarget(target, windows[i])) continue;
        if (best < 0 || Outranks(windows[i], windows[static_cast<size_t>(best)])) best = static_cast<int>(i);
        if (current_id != 0 && windows[i].id == current_id) current = static_cast<int>(i);
    }
    if (current < 0) return best;

    const WindowCandidate& cur = windows[static_cast<size_t>(current)];
    const WindowCandidate& top = windows[static_cast<size_t>(best)];
    if (best != current && top.foreground && top.covers_monitor && !cur.covers_monitor) return best;
    return current;
}

int ChooseWindowToOpen(const WindowTarget& target, const std::vector<WindowCandidate>& windows,
                       uint64_t current_id) {
    const int pick = ChooseTargetWindow(target, windows, current_id);
    if (pick >= 0 && windows[static_cast<size_t>(pick)].minimized) return ChooseTargetWindow(target, windows, 0);
    return pick;
}

}  // namespace ombra
