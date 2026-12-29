#include "ombra-ui/panel_window.h"

#include "ombra-ui/popup_window.h"
#include "ombra-ui/toast_window.h"
#include "ombra/addon_path.h"
#include "ombra/brand.h"
#include "ombra/config.h"
#include "ombra/display_id.h"
#include "ombra/log.h"
#include "ombra/panel_visibility.h"
#include "ombra/protocol.h"
#include "ombra/util.h"
#include "ombra/window_target.h"

#include <shellscalingapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <thread>
#include <utility>

namespace ombra_ui {

namespace {

constexpr UINT  kPicturePx   = 256;   // the long side a picture is kept at
constexpr size_t kRefusedMax = 64;
constexpr DWORD kFollowMs    = 1000;  // how often the game's window is looked at
constexpr DWORD kSettleMs    = 200;   // and once this soon after the panels came: its window may be on its way back
constexpr DWORD kCoveredMs   = 500;   // how often a display a program fills is looked at
constexpr DWORD kHungMs      = 10000; // a line not taken by then: the drawing hangs
constexpr wchar_t kPanelWindowClass[] = L"OmbraPanelWindow";
constexpr double kBackSec   = 0.12;  // from a toast's leaving to the panel's return: it is nearly out
constexpr double kEndedSec  = 0.6;   // from the end of one that never said it leaves: replaced, the next comes within this

double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

UINT LookMessage() {
    static const UINT message = RegisterWindowMessageW(L"OmbraPanelsLook");
    return message;
}

uint64_t FileTimeOf(const FILETIME& t) { return static_cast<uint64_t>(t.dwHighDateTime) << 32 | t.dwLowDateTime; }

// When the settings were last saved.
uint64_t ConfigSaved() {
    WIN32_FILE_ATTRIBUTE_DATA file{};
    return GetFileAttributesExW((ombra::ConfigDirW() + L"\\config.json").c_str(), GetFileExInfoStandard, &file)
               ? FileTimeOf(file.ftLastWriteTime) : 0;
}

// Closing one from outside (an installer, taskkill) ends the process, never leaves it windowless.
LRESULT CALLBACK PanelProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_CLOSE) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool PictureAllowed(const std::wstring& path) {
    const std::wstring given_dir = ombra::AddonPicturesDir();
    const bool         given     = !given_dir.empty() && path.starts_with(given_dir + L"\\");
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    std::string error = "it can't be opened";
    bool        ok    = false;
    if (file != INVALID_HANDLE_VALUE) {
        std::string   head(given ? ombra::kGivenPictureMaxBytes + 1 : ombra::kAddonIconHeadBytes, '\0');
        LARGE_INTEGER size{};
        DWORD         got = 0;
        if (GetFileSizeEx(file, &size) && ReadFile(file, head.data(), static_cast<DWORD>(head.size()), &got, nullptr)) {
            head.resize(got);
            ok = given ? ombra::CheckGivenPicture(head, error) : ombra::CheckAddonPicture(head, static_cast<uint64_t>(size.QuadPart), error);
        }
        CloseHandle(file);
    }
    if (!ok) ombra::Log::Warn("panels: %ls isn't shown: %s", path.c_str(), error.c_str());
    return ok;
}

}  // namespace

std::shared_ptr<const FileIcon> PanelBoard::Load(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA file{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &file)) {
        // One an add-on handed over goes with its run, while the HUD editor can still show the panel.
        if (const auto had = pictures_.find(path); had != pictures_.end()) return had->second.icon;
        file = {};
    }
    const uint64_t size    = static_cast<uint64_t>(file.nFileSizeHigh) << 32 | file.nFileSizeLow;
    const uint64_t written = FileTimeOf(file.ftLastWriteTime);
    const auto [it, added] = pictures_.try_emplace(path);
    Picture& p             = it->second;
    if (added || p.size != size || p.written != written)
        p = {size, written, PictureAllowed(path) ? std::make_shared<const FileIcon>(LoadFileIcon(path, kPicturePx)) : nullptr};
    return p.icon;
}

void PanelBoard::Set(const ombra::PanelFeed& feed) {
    std::vector<Panel> next;
    for (const ombra::PanelFeed::Item& item : feed.panels) {
        auto old = std::find_if(panels_.begin(), panels_.end(), [&](const Panel& p) {
            return p.view && p.item.addon == item.addon && p.item.id == item.id;
        });
        Panel panel;
        if (old != panels_.end() && old->item.dir == item.dir && ombra::JsonEquals(old->item.panel, item.panel) &&
            old->item.scale == item.scale && old->item.opacity == item.opacity &&
            old->item.content_opacity == item.content_opacity) {
            panel = std::move(*old);
        } else {
            std::string error;
            auto        layout = ombra::ParsePanelLayout(item.panel, error);
            if (!layout) {  // the engine checked it already
                ombra::Log::Warn("panels: %s/%s isn't shown: %s", item.addon.c_str(), item.id.c_str(), error.c_str());
                continue;
            }
            if (item.opacity) SetCardOpacity(*layout, *item.opacity);
            if (item.content_opacity) layout->root.opacity = *item.content_opacity;
            // The same view: a button stays under the pointer.
            panel.view = old != panels_.end() ? std::move(old->view) : std::make_unique<PanelView>();
            panel.view->Set(std::move(*layout), [&](const std::string& path) {
                return Load(ombra::PanelPicturePath(item.dir, path));
            });
            panel.revision = ++revisions_;
        }
        panel.item = item;
        next.push_back(std::move(panel));
    }
    panels_ = std::move(next);
    windows_.clear();  // they index the panels before
    no_room_.clear();
    // What no panel shows any more goes; a refused one is remembered, up to a point, to be logged once.
    std::erase_if(pictures_, [&](const auto& p) { return p.second.icon ? p.second.icon.use_count() == 1 : pictures_.size() > kRefusedMax; });
}

void PanelBoard::Place(const Theme& t, const RECT& area, float s, const std::vector<RECT>& keep_clear) {
    std::vector<StackPanel> stack;
    for (const Panel& p : panels_) {
        const D2D1_SIZE_F size = p.view->Measure(t, s * static_cast<float>(p.item.scale));
        stack.push_back({ParseToastSpot(p.item.spot), p.item.attached, p.item.in_clips, static_cast<int>(size.width),
                         static_cast<int>(size.height)});
    }
    StackResult placed = StackPanels(stack, area, ToastCard::EdgeRadius(t, s), s, keep_clear);
    windows_ = std::move(placed.windows);
    no_room_ = std::move(placed.hidden);
}

void PanelBoard::Draw(Canvas& canvas, const Theme& t, float s, const StackWindow& w) {
    ID2D1DeviceContext* const dc = canvas.native();
    const auto rect = [](const RECT& r) {
        return D2D1::RectF(static_cast<float>(r.left), static_cast<float>(r.top), static_cast<float>(r.right),
                           static_cast<float>(r.bottom));
    };
    ComPtr<ID2D1PathGeometry> shape;
    if (w.attached) {
        std::vector<AttachedBand> bands;
        for (const StackWindow::Item& i : w.items)
            bands.push_back({static_cast<float>(i.rect.top), static_cast<float>(i.rect.bottom), panels_[i.panel].view->Surface(t, true)});
        shape = DrawAttachedShape(dc, w.spot, rect(w.shape), ToastCard::EdgeRadius(t, s), bands);
        if (!shape) return;
    }
    for (const StackWindow::Item& i : w.items) {
        const Panel& p = panels_[i.panel];
        p.view->Draw(canvas, t, s * static_cast<float>(p.item.scale), rect(i.rect), shape.Get());
    }
}

std::vector<PanelButtonAt> PanelBoard::Buttons(const Theme& t, float s, const StackWindow& w) {
    std::vector<PanelButtonAt> out;
    for (const StackWindow::Item& i : w.items) {
        const Panel&      p    = panels_[i.panel];
        const D2D1_RECT_F card = D2D1::RectF(static_cast<float>(i.rect.left), static_cast<float>(i.rect.top),
                                             static_cast<float>(i.rect.right), static_cast<float>(i.rect.bottom));
        PanelCard         on{w.attached ? w.shape : i.rect,
                             w.attached ? ToastCard::EdgeRadius(t, s) : p.view->Radius(t, s * static_cast<float>(p.item.scale), card),
                             w.attached ? static_cast<int>(w.spot) : -1};
        OffsetRect(&on.at, w.bounds.left, w.bounds.top);
        for (PanelView::Button& b : p.view->Buttons(t, s * static_cast<float>(p.item.scale), card)) {
            RECT at{static_cast<LONG>(std::lround(b.rect.left)), static_cast<LONG>(std::lround(b.rect.top)),
                    static_cast<LONG>(std::lround(b.rect.right)), static_cast<LONG>(std::lround(b.rect.bottom))};
            OffsetRect(&at, w.bounds.left, w.bounds.top);
            if (!IsRectEmpty(&at)) out.push_back({{p.item.addon, p.item.id, std::move(b.id)}, at, nullptr, on});
        }
    }
    return out;
}

bool PanelBoard::Point(const PanelButtonId& pointed, bool down) {
    bool changed = false;
    for (Panel& p : panels_) {
        const bool here = !pointed.None() && p.item.addon == pointed.addon && p.item.id == pointed.panel;
        if (p.view->Point(here ? pointed.button : std::string(), here && down)) {
            p.revision = ++revisions_;
            changed    = true;
        }
    }
    return changed;
}

std::vector<int64_t> PanelBoard::Look(const StackWindow& w) const {
    std::vector<int64_t> look{w.bounds.right - w.bounds.left, w.bounds.bottom - w.bounds.top};
    const auto           add = [&](const RECT& r) { look.insert(look.end(), {r.left, r.top, r.right, r.bottom}); };
    add(w.shape);
    for (const StackWindow::Item& i : w.items) {
        look.push_back(panels_[i.panel].revision);
        add(i.rect);
    }
    return look;
}

namespace {

// The last line that came over the feed. Read on a thread of its own, which ends the process if the
// drawing never takes it: the engine then starts another.
struct FeedReader {
    HANDLE      feed = nullptr;
    HANDLE      news  = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE      taken = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::mutex  mutex;
    std::string line;
    bool        fresh = false, ended = false;

    void Run() {
        std::string rest;
        char        buf[16 * 1024];
        DWORD       got = 0;
        while (ReadFile(feed, buf, sizeof(buf), &got, nullptr) && got) {
            rest.append(buf, got);
            const size_t end = rest.rfind('\n');
            if (end == std::string::npos) continue;
            const size_t before = end ? rest.rfind('\n', end - 1) : std::string::npos;
            const size_t start  = before == std::string::npos ? 0 : before + 1;
            {
                std::lock_guard<std::mutex> lock(mutex);
                line  = rest.substr(start, end - start);
                fresh = true;
            }
            rest.erase(0, end + 1);
            SetEvent(news);
            if (WaitForSingleObject(taken, kHungMs) == WAIT_TIMEOUT) {
                ombra::Log::Error("panels: the drawing hangs: ending");
                TerminateProcess(GetCurrentProcess(), 2);
            }
        }
        std::lock_guard<std::mutex> lock(mutex);
        ended = true;
        SetEvent(news);
    }
};

struct Where {
    RECT  area{};
    float scale = 1;
    bool operator==(const Where& o) const { return EqualRect(&area, &o.area) && scale == o.scale; }
};

class PanelWindows {
public:
    bool Init() {
        // WARP: small, mostly still pictures take it a sixth of the memory a graphics driver brings, and
        // less CPU; the game keeps its GPU.
        if (!gfx_.Init(/*warp=*/true, nullptr)) return false;
        if (!theme_.InitFonts(gfx_.dwrite.Get())) return false;
        FollowSettings();
        return true;
    }
    ~PanelWindows() {
        WatchFront(false);
        while (!live_.empty()) Drop(live_.size() - 1);
        Follow(0);
    }

    void Set(const ombra::PanelFeed& feed) {
        if (pid_ != feed.game_pid || !any_) look_at_ = 0, settling_ = true;
        pid_ = feed.game_pid;
        any_ = !feed.panels.empty();
        std::map<std::string, ombra::PanelFeed> by_device;
        for (const ombra::PanelFeed::Item& item : feed.panels) by_device[item.device].panels.push_back(item);
        std::erase_if(sides_, [&](const auto& s) { return !by_device.contains(s.first); });
        for (const auto& [device, part] : by_device) {
            const auto [side, added] = sides_.try_emplace(device);
            if (added) side->second.theme = theme_;
            if (added && device.empty()) look_at_ = 0, settling_ = true;
            side->second.board.Set(part);
        }
        placed_ = false;
    }

    // Brings the screen up to date. False: drawing failed.
    bool Update() {
        const ULONGLONG now  = GetTickCount64();
        const bool      look = any_ && (now >= look_at_ || (game_ && !IsWindow(game_)));
        if (look) {
            look_at_ = now + (std::exchange(settling_, false) ? kSettleMs : kFollowMs);
            PickGame();
            FollowSettings();
        }
        FollowHeader();
        const bool ok = Arrange();
        if (look) StayAbove();
        return ok;
    }

    // Which buttons can be pressed now, and what the pointer does to them. After anything else changed.
    bool Settle() {
        FollowHeader();
        if (!placed_ && !Arrange()) return false;
        SetButtons();
        bool changed = false;
        for (auto& [device, side] : sides_) changed |= side.board.Point(buttons_.Pointed(), buttons_.Down());
        if (!changed) return true;
        placed_ = false;
        if (!Arrange()) return false;
        SetButtons();
        return true;
    }

    // Until the game is to be looked at again, a panel comes back or has moved.
    DWORD Wait() const {
        const ULONGLONG now  = GetTickCount64();
        DWORD           wait = !any_ ? INFINITE : now >= look_at_ ? 0 : static_cast<DWORD>(look_at_ - now);
        const auto until = [&](double at) {
            if (at > 0) wait = (std::min)(wait, static_cast<DWORD>(std::ceil((std::max)(0.0, at - Now()) * 1000)));
        };
        for (const Live& l : live_) until(l.back_at);
        until(settle_at_);
        return wait;
    }

    // A toast came or leaves: does this window stand in its place?
    bool Look(HWND hwnd) {
        for (Live& l : live_) {
            if (l.hwnd != hwnd) continue;
            l.back_at = 0;  // as this toast says, whatever was waited for
            FollowSettings();  // it has read them just now: both slide, or neither
            return MakeWay(l);
        }
        return true;
    }
    // The toast's process, while panels are away for it.
    HANDLE Toast() const { return toast_; }
    DWORD  ToastPid() const { return toast_pid_; }
    void   ToastEnded() {
        Follow(0);
        for (Live& l : live_)
            if (l.away.Gone() && l.back_at <= 0) l.back_at = Now() + kEndedSec;
    }
    bool ComeBack() {
        for (Live& l : live_) {
            if (l.back_at <= 0 || Now() < l.back_at) continue;
            l.back_at = 0;
            if (!Move(l, /*away=*/false)) return false;
        }
        return true;
    }

private:
    // The panels of one display.
    struct Side {
        Theme                theme;   // its own: another font scale would build every font anew
        PanelBoard           board;
        std::optional<Where> where;   // as it was last placed; none: nothing shows there
    };
    struct Live {
        HWND                 hwnd     = nullptr;
        std::string          device;  // whose Side it is of
        ToastSpot            spot     = ToastSpot::TopLeft;
        bool                 attached = false, docks = false, in_clips = false;
        RECT                 bounds{};       // its panels', where they stand or are on their way to
        RECT                 frame{};        // the window: also where they'd stand without the overlay
        PopupSlide           slide{};        // a floating one's, out of the overlay's header or back
        std::vector<int64_t> look{};
        PopupSurface         surface{};
        PopupAway            away{};         // out of a toast's place; its window stays
        double               back_at = 0;    // when it returns; 0: not yet known, or not away
        std::vector<PanelButtonAt> buttons{};
    };

    // The open overlay, in front or not. It takes every click on its display and hands on those meant for a panel.
    static HWND OpenOverlay() {
        for (HWND h = nullptr; (h = FindWindowExW(nullptr, h, ombra::kOverlayWindowClassW, nullptr)) != nullptr;)
            if (IsWindowVisible(h)) return h;
        return nullptr;
    }

    // The overlay opened, closed or shows something else at its top. The panels go back floating, and are again what
    // they were once there: an attached shape makes no sense off its edge.
    void FollowHeader() {
        const HWND        overlay = OpenOverlay();
        std::vector<RECT> parts   = overlay ? HeaderParts(overlay) : std::vector<RECT>{};
        const bool        same    = std::equal(parts.begin(), parts.end(), header_.begin(), header_.end(),
                                               [](const RECT& a, const RECT& b) { return EqualRect(&a, &b) != FALSE; });
        if (!parts.empty() && (!same || returning_)) {
            header_    = std::move(parts);
            returning_ = false;
            slide_     = animate_;
            placed_    = false;
        } else if (parts.empty() && !header_.empty() && !returning_) {
            returning_ = true;
            slide_     = animate_;
            settle_at_ = animate_ ? Now() + kPopupEnterSec : Now();
            placed_    = false;
        }
        if (settle_at_ <= 0 || Now() < settle_at_) return;
        settle_at_ = 0;
        placed_    = false;
        if (std::exchange(returning_, false)) header_.clear();
    }

    // A panel's button above the overlay would take the clicks meant for what the overlay shows there.
    void StayUnder(HWND overlay) const {
        if (!(GetWindowLongPtrW(overlay, GWL_EXSTYLE) & WS_EX_TOPMOST)) return;
        std::vector<HWND> above;
        for (HWND h = GetWindow(overlay, GW_HWNDPREV); h; h = GetWindow(h, GW_HWNDPREV))
            if (std::any_of(live_.begin(), live_.end(), [&](const Live& l) { return l.hwnd == h; })) above.push_back(h);
        for (const HWND h : above)
            SetWindowPos(h, overlay, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }

    // Over the game, clicks are the game's. Where the engine says a panel is on a display instead, the game
    // isn't what that one shows; but it may just have come back there.
    bool GameInFrontOn(const std::string& device) const {
        DWORD      pid   = 0;
        const HWND front = GetForegroundWindow();
        if (!pid_ || !front || !GetWindowThreadProcessId(front, &pid) || pid != pid_) return false;
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        return GetMonitorInfoW(MonitorFromWindow(front, MONITOR_DEFAULTTONEAREST), &mi) && ombra::WideFromUtf8(device) == mi.szDevice;
    }

    // The displays a program fills. The engine takes their panels down, but a moment later: its
    // rule, at the moment something comes to the front.
    const std::vector<std::string>& Covered() {
        const HWND      front = GetForegroundWindow();
        const ULONGLONG now   = GetTickCount64();
        if (front != covered_front_ || (!covered_.empty() && now >= covered_at_)) {
            covered_front_ = front;
            covered_at_    = now + kCoveredMs;
            covered_       = ombra::CoveredDisplays(ombra::SnapshotTargetWindows(), ombra::ActiveDisplays(), 0);
        }
        return covered_;
    }

    void SetButtons() {
        std::vector<PanelButtonAt> now;
        bool                       any = false;
        const HWND                 overlay = OpenOverlay();
        RECT                       dimmed{};
        if (overlay) {
            GetWindowRect(overlay, &dimmed);
            StayUnder(overlay);
        }
        for (const Live& l : live_) {
            if (l.buttons.empty()) continue;
            any = true;
            RECT       both{};
            const bool under = IntersectRect(&both, &dimmed, &l.bounds) != FALSE;  // the overlay
            if (l.away.Gone() || (!under && (l.device.empty() || GameInFrontOn(l.device)))) continue;
            if (!l.device.empty()) {
                const std::vector<std::string>& covered = Covered();
                if (std::find(covered.begin(), covered.end(), l.device) != covered.end()) continue;
            }
            for (const PanelButtonAt& b : l.buttons) now.push_back({b.id, b.at, l.hwnd, b.card});
        }
        WatchFront(any);
        if (now.empty() && buttons_.Empty()) return;
        buttons_.Set(now);
    }

    void WatchFront(bool on) {
        if (on == (front_hook_ != nullptr)) return;
        if (on) {
            // Its call comes with this thread's messages and so wakes it: that is all it is for.
            front_hook_ = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                                          [](HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD) { PostThreadMessageW(GetCurrentThreadId(), WM_NULL, 0, 0); },
                                          0, 0, WINEVENT_OUTOFCONTEXT);
        } else {
            UnhookWinEvent(front_hook_);
            front_hook_ = nullptr;
        }
    }

    void Follow(DWORD pid) {
        if (pid && pid == toast_pid_) return;
        if (toast_) CloseHandle(toast_);
        toast_     = pid ? OpenProcess(SYNCHRONIZE, FALSE, pid) : nullptr;
        toast_pid_ = toast_ ? pid : 0;
    }

    bool Move(Live& l, bool away) {
        return animate_ ? l.away.Go(gfx_, l.surface, l.spot, l.attached, away, Now()) : l.away.Put(gfx_, l.surface, l.spot, l.attached, away);
    }

    bool MakeWay(Live& l) {
        if (const DWORD pid = ToastInPlaceOf(l.bounds)) {
            Follow(pid);
            l.back_at = toast_ ? 0 : Now() + kEndedSec;  // it can't be waited for
            return l.away.Gone() || Move(l, /*away=*/true);
        }
        // One already on its way back isn't put off: a panel may change its size with every feed.
        if (l.away.Gone() && l.back_at <= 0) l.back_at = Now() + (animate_ ? kBackSec : 0);
        return true;
    }

    bool Arrange() {
        bool same = placed_;
        for (auto& [device, side] : sides_) {
            const std::optional<Where> where = device.empty() ? GamePlace() : DevicePlace(device);
            if (where == side.where) continue;
            if (where && (!side.where || where->scale != side.where->scale))
                for (Live& l : live_)
                    if (l.device == device) l.look.clear();
            side.where = where;
            same       = false;
        }
        if (same) return true;
        placed_ = true;

        // Each window goes on as the one of its kind and spot, so a change never blinks.
        std::vector<Live> before = std::move(live_);
        live_.clear();
        bool ok = true;
        for (auto& [device, side] : sides_) {
            if (!side.where) continue;
            side.theme.SetFontScale(side.where->scale);
            side.board.Place(side.theme, side.where->area, side.where->scale, header_);
            for (StackWindow w : side.board.Windows()) {
                if (returning_) OffsetRect(&w.bounds, w.home.x - w.bounds.left, w.home.y - w.bounds.top);
                const auto of = [&](bool attached) {
                    return std::find_if(before.begin(), before.end(), [&](const Live& l) {
                        return l.hwnd && l.device == device && l.spot == w.spot && l.attached == attached && l.docks == w.docks &&
                               l.in_clips == w.in_clips;
                    });
                };
                const auto old = of(w.attached);
                Live live{nullptr, device, w.spot, w.attached, w.docks, w.in_clips};
                if (old != before.end()) std::swap(live, *old);
                // Off its edge an attached one is another window, which starts where that one is.
                else live.slide.Set(w.docks && !w.attached && of(true) != before.end() ? w.home : POINT{w.bounds.left, w.bounds.top});
                live_.push_back(std::move(live));
                Live& l = live_.back();
                if (!(ok = Show(l, side, w))) break;
                l.buttons.clear();
                l.buttons = side.board.Buttons(side.theme, side.where->scale, w);
                if (l.slide.Moving(Now()))
                    for (PanelButtonAt& b : l.buttons) {
                        b.card.from     = {l.slide.From().x - l.slide.To().x, l.slide.From().y - l.slide.To().y};
                        b.card.since_ms = std::round(l.slide.Start() * 1000);
                    }
            }
            if (!ok) break;
        }
        slide_ = false;
        for (Live& l : before) live_.push_back(std::move(l));
        const size_t keep = live_.size() - before.size();
        while (live_.size() > keep) Drop(live_.size() - 1);
        return ok;
    }

    // Again each time, as the engine does: a game may open a second window, or a launcher first.
    void PickGame() {
        const std::vector<ombra::WindowCandidate> windows = ombra::SnapshotTargetWindows();
        const int                                 i       = ombra::GameWindowOf(windows, pid_);
        game_ = i < 0 ? nullptr : reinterpret_cast<HWND>(static_cast<uintptr_t>(windows[static_cast<size_t>(i)].id));
    }

    void FollowSettings() {
        const uint64_t saved = ConfigSaved();
        const bool     light = ombra::WindowsAppsUseLightTheme();  // the "system" theme goes by it
        if (themed_ && saved == config_saved_ && light == light_) return;
        const ombra::ConfigLoadResult loaded = ombra::LoadConfig();
        if (themed_ && loaded.unreadable) return;  // again at the next look
        themed_ = true;
        if (!loaded.unreadable) config_saved_ = saved;
        light_        = light;
        animate_      = loaded.config.ui_toast_animate;
        ApplyPopupTheme(theme_, loaded);
        for (auto& [device, side] : sides_) side.theme = theme_;
        for (Live& l : live_) l.look.clear();
        placed_ = false;
    }

    // A game that makes itself topmost when it is clicked lands above the panels.
    void StayAbove() {
        struct Order {
            const PanelWindows* self;
            bool                past_game = false, under = false;
        } order{this};
        EnumWindows([](HWND hwnd, LPARAM at) -> BOOL {  // from the top
            Order& o = *reinterpret_cast<Order*>(at);
            if (hwnd == o.self->game_) o.past_game = true;
            else if (o.past_game)
                o.under = std::any_of(o.self->live_.begin(), o.self->live_.end(), [&](const Live& l) { return l.hwnd == hwnd; });
            return !o.under;
        }, reinterpret_cast<LPARAM>(&order));
        if (!order.under) return;
        for (const Live& l : live_)
            SetWindowPos(l.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }

    void Drop(size_t i) {
        if (gfx_.dc) gfx_.dc->SetTarget(nullptr);
        live_[i].surface.Reset();
        if (live_[i].hwnd) DestroyWindow(live_[i].hwnd);
        live_.erase(live_.begin() + static_cast<std::ptrdiff_t>(i));
    }

    // The part of the game's display panels may use: all of it under a game that fills it, else
    // what the taskbar leaves.
    std::optional<Where> GamePlace() const {
        if (!game_ || !IsWindow(game_) || !IsWindowVisible(game_) || IsIconic(game_)) return std::nullopt;
        const HMONITOR mon = MonitorFromWindow(game_, MONITOR_DEFAULTTONEAREST);
        MONITORINFO    mi{sizeof(mi)};
        UINT           dpi = 96, dpi_y = 96;
        if (!GetMonitorInfoW(mon, &mi)) return std::nullopt;
        GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpi, &dpi_y);
        return Where{CoversMonitor(game_, mi.rcMonitor) ? mi.rcMonitor : mi.rcWork, static_cast<float>(dpi) / 96.0f};
    }

    // What the taskbar leaves of another display. None: it went, and the engine says next where its panels go.
    static std::optional<Where> DevicePlace(const std::string& device) {
        struct Find {
            std::wstring         device;
            std::optional<Where> where;
        } find{ombra::WideFromUtf8(device), {}};
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR mon, HDC, LPRECT, LPARAM at) -> BOOL {
            Find&          f = *reinterpret_cast<Find*>(at);
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (!GetMonitorInfoW(mon, &mi) || f.device != mi.szDevice) return TRUE;
            UINT dpi = 96, dpi_y = 96;
            GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpi, &dpi_y);
            f.where = Where{mi.rcWork, static_cast<float>(dpi) / 96.0f};
            return FALSE;
        }, reinterpret_cast<LPARAM>(&find));
        return find.where;
    }

    bool Show(Live& l, Side& side, const StackWindow& w) {
        std::vector<int64_t> look  = side.board.Look(w);
        const bool           moved = !EqualRect(&l.bounds, &w.bounds);
        const int            width = w.bounds.right - w.bounds.left, height = w.bounds.bottom - w.bounds.top;
        const bool           first = !l.hwnd;
        const double         now   = Now();
        const POINT          to{w.bounds.left, w.bounds.top}, at = l.slide.At(now);
        const bool           off   = l.slide.To().x != to.x || l.slide.To().y != to.y;  // not where it stands or goes
        // Resized on the way, it goes on from where it is.
        const bool           go    = (slide_ || l.slide.Moving(now)) && !w.attached && off && (at.x != to.x || at.y != to.y);
        RECT                 frame = w.bounds;
        const auto           hold  = [&](const RECT& r) { UnionRect(&frame, &frame, &r); };
        if (!w.attached) hold({w.home.x, w.home.y, w.home.x + width, w.home.y + height});
        if (go) hold({at.x, at.y, at.x + width, at.y + height});
        else if (!off && l.slide.Moving(now)) hold(l.frame);
        const bool reframed = !EqualRect(&frame, &l.frame);
        if (!first && !moved && !reframed && look == l.look) return true;
        const bool resized = width != l.bounds.right - l.bounds.left || height != l.bounds.bottom - l.bounds.top;
        if (first) {
            l.hwnd = CreatePopupWindow(kPanelWindowClass, L"" OMBRA_PRODUCT_NAME " Panel", PanelProc, frame, w.in_clips, nullptr);
            if (!l.hwnd || !l.surface.Create(gfx_, l.hwnd, width, height)) return false;
        } else if (resized) {
            if (!l.surface.Resize(gfx_, width, height)) return false;
            if (l.away.Gone()) {  // as far as it is high now
                if (!(l.away.At(now) < 1 ? l.away.Go(gfx_, l.surface, l.spot, l.attached, /*away=*/true, now)
                                         : l.away.Put(gfx_, l.surface, l.spot, l.attached, /*away=*/true)))
                    return false;
            }
        }
        if (!first && reframed)  // its order kept: raised, it would cover a toast. StayAbove sees to the game
            SetWindowPos(l.hwnd, nullptr, frame.left, frame.top, frame.right - frame.left, frame.bottom - frame.top,
                         SWP_NOACTIVATE | SWP_NOZORDER);
        const POINT origin{frame.left, frame.top};
        if (w.attached) {
            l.slide.Set(to);  // its place in the window is PopupAway's
        } else if (!first && go) {
            if (!l.slide.Go(gfx_, l.surface, origin, at, to, now)) return false;
        } else if (!first && (off || origin.x != l.frame.left || origin.y != l.frame.top)) {
            if (!l.slide.Put(gfx_, l.surface, origin, to)) return false;
        }
        l.frame = frame;
        if (first || resized || look != l.look) {
            gfx_.dc->SetTarget(l.surface.bitmap.Get());
            gfx_.dc->BeginDraw();
            gfx_.dc->Clear(D2D1::ColorF(0, 0, 0, 0));
            Canvas canvas(gfx_.dc.Get(), side.theme.TextRendering());
            side.board.Draw(canvas, side.theme, side.where->scale, w);
            HRESULT hr = gfx_.dc->EndDraw();
            if (SUCCEEDED(hr)) hr = l.surface.swapchain->Present(0, 0);
            if (FAILED(hr)) {
                ombra::Log::Warn("panels: drawing failed (0x%08X)", hr);
                return false;
            }
        }
        l.bounds = w.bounds;
        l.look   = std::move(look);
        if (first) {
            if (!w.attached && !(go ? l.slide.Go(gfx_, l.surface, origin, at, to, Now()) : l.slide.Put(gfx_, l.surface, origin, to))) return false;
            const DWORD toast = ToastInPlaceOf(l.bounds);
            if (!l.away.Put(gfx_, l.surface, l.spot, l.attached, toast != 0)) return false;  // with the first commit
            ShowWindow(l.hwnd, SW_SHOWNOACTIVATE);
        }
        if (go) settle_at_ = Now() + kPopupEnterSec;
        return !moved || MakeWay(l);
    }

    PopupGraphics        gfx_;
    PanelButtons         buttons_{SendPanelPress};
    std::vector<std::string> covered_;
    HWND                 covered_front_ = nullptr;
    ULONGLONG            covered_at_    = 0;
    HWINEVENTHOOK        front_hook_ = nullptr;  // while a panel has a button that may be pressed
    Theme                theme_;
    std::map<std::string, Side> sides_;  // by PanelFeed::Item::device
    std::vector<Live>    live_;
    uint32_t             pid_  = 0;
    HWND                 game_ = nullptr;
    ULONGLONG            look_at_      = 0;  // when its window is picked again
    bool                 settling_     = false;  // the look after the next one comes early
    bool                 any_          = false;  // the last feed has panels
    uint64_t             config_saved_ = 0;      // the settings the theme is of
    bool                 light_        = false, themed_ = false;
    bool                 animate_   = true;     // ui.toast_animate, for making way
    HANDLE               toast_     = nullptr;  // the process panels are away for
    DWORD                toast_pid_ = 0;
    std::vector<RECT>    header_{};           // the open overlay's, on the desktop: kept clear
    bool                 returning_ = false;  // it closed, and what it moved is on its way back
    bool                 slide_     = false;  // what moves next does so because of it
    double               settle_at_ = 0;      // when what moves is there; 0: nothing does
    bool                 placed_ = false;  // the boards' windows are of the last feed and theme
};

int Pump(FeedReader& reader) {
    PanelWindows windows;
    if (!windows.Init()) return 1;
    for (;;) {
        if (!windows.ComeBack() || !windows.Settle()) return 1;
        const DWORD  toast   = windows.ToastPid();
        const HANDLE waits[] = {reader.news, windows.Toast()};
        const DWORD  count   = waits[1] ? 2 : 1;
        const DWORD  woke    = MsgWaitForMultipleObjects(count, waits, FALSE, windows.Wait(), QS_ALLINPUT);
        if (woke == WAIT_FAILED) return 1;
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return 0;
            if (msg.message != LookMessage()) DispatchMessageW(&msg);
            else if (!windows.Look(msg.hwnd)) return 1;
        }
        if (woke == WAIT_OBJECT_0 + count) continue;
        if (woke == WAIT_OBJECT_0 + 1) {
            // After the messages: one of the toast that replaced it has already changed whom to follow.
            if (windows.ToastPid() == toast) windows.ToastEnded();
            continue;
        }
        std::string line;
        {
            std::lock_guard<std::mutex> lock(reader.mutex);
            if (reader.ended) return 0;
            if (std::exchange(reader.fresh, false)) {
                line.swap(reader.line);
                SetEvent(reader.taken);
            }
        }
        if (!line.empty()) {
            const std::optional<ombra::PanelFeed> feed = ombra::ReadPanelFeed(line);
            if (!feed) {
                ombra::Log::Error("panels: the engine sent a line that can't be read");
                return 1;
            }
            windows.Set(*feed);
        }
        if (!windows.Update()) return 1;
    }
}

}  // namespace

int RunPanels(HANDLE feed) {
    // The thread may still wait on the pipe when this returns; the process's end is its end.
    auto* reader = new FeedReader;
    reader->feed = feed;
    std::thread([reader] { reader->Run(); }).detach();
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);  // the pictures' decoder
    const int     rc  = Pump(*reader);
    if (SUCCEEDED(com)) CoUninitialize();
    return rc;
}

std::vector<RECT> PanelsOnScreen(const RECT& monitor) {
    struct Found {
        const RECT&       monitor;
        std::vector<RECT> rects;
    } found{monitor, {}};
    EnumWindows([](HWND hwnd, LPARAM at) -> BOOL {
        Found&  f = *reinterpret_cast<Found*>(at);
        wchar_t cls[ARRAYSIZE(kPanelWindowClass) + 1]{};  // one more, so a longer name differs
        RECT    r{}, on{};
        if (IsWindowVisible(hwnd) && GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) && wcscmp(cls, kPanelWindowClass) == 0 &&
            GetWindowRect(hwnd, &r) && IntersectRect(&on, &r, &f.monitor))
            f.rects.push_back(r);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&found));
    return found.rects;
}

static void PostToPanels(UINT msg) {
    HWND panel = nullptr;
    while ((panel = FindWindowExW(nullptr, panel, kPanelWindowClass, nullptr)) != nullptr) PostMessageW(panel, msg, 0, 0);
}
void TellPanels() { PostToPanels(LookMessage()); }
void WakePanels() { PostToPanels(WM_NULL); }

// A property each, its four sides in 16 bits: another process reads it without asking.
static std::wstring HeaderProp(size_t i) { return L"OmbraHeader" + std::to_wstring(i); }

void SetHeaderParts(HWND overlay, const std::vector<RECT>& parts) {
    const auto side = [](LONG v) { return static_cast<uint64_t>(std::clamp<LONG>(v, 0, 0xFFFF)); };
    for (size_t i = 0; i < kHeaderParts; ++i) {
        const RECT r = i < parts.size() ? parts[i] : RECT{};
        if (IsRectEmpty(&r)) RemovePropW(overlay, HeaderProp(i).c_str());
        else SetPropW(overlay, HeaderProp(i).c_str(), reinterpret_cast<HANDLE>(side(r.left) << 48 | side(r.top) << 32 | side(r.right) << 16 | side(r.bottom)));
    }
}

std::vector<RECT> HeaderParts(HWND overlay) {
    std::vector<RECT> parts;
    RECT              window{};
    if (!GetWindowRect(overlay, &window)) return parts;
    for (size_t i = 0; i < kHeaderParts; ++i) {
        const uint64_t v = reinterpret_cast<uint64_t>(GetPropW(overlay, HeaderProp(i).c_str()));
        RECT r{static_cast<LONG>(v >> 48), static_cast<LONG>(v >> 32 & 0xFFFF), static_cast<LONG>(v >> 16 & 0xFFFF), static_cast<LONG>(v & 0xFFFF)};
        if (!v) continue;
        OffsetRect(&r, window.left, window.top);
        parts.push_back(r);
    }
    return parts;
}

}  // namespace ombra_ui
