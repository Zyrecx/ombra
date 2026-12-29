#include "ombra-ui/panel_buttons.h"

#include "ombra-ui/pipe_client.h"
#include "ombra-ui/popup_window.h"
#include "ombra/json.h"
#include "ombra/log.h"
#include "ombra/protocol.h"

#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace ombra_ui {

namespace {

constexpr wchar_t kButtonWindowClass[] = L"OmbraPanelButton";  // not the panels' class: toasts go around those
constexpr size_t  kMaxUnsent           = 8;                    // the engine doesn't answer: later presses are lost
constexpr DWORD   kEngineMs            = 1500;
constexpr size_t  kLabelMax            = 192;

// What PanelButtonPointer sends: wparam one of these, lparam the point on the desktop. Not the mouse's own
// messages: the pointer isn't over the window, so tracking its leaving would end at once.
enum : WPARAM { kSentLeave, kSentMove, kSentDown, kSentUp };
UINT SentMessage() {
    static const UINT message = RegisterWindowMessageW(L"OmbraPanelButtonPointer");
    return message;
}

void Send(HWND hwnd, WPARAM what, POINT at = {}) { PostMessageW(hwnd, SentMessage(), what, MAKELPARAM(at.x, at.y)); }

HWND ButtonWindowAt(POINT at) {
    for (HWND h = nullptr; (h = FindWindowExW(nullptr, h, kButtonWindowClass, nullptr)) != nullptr;) {
        RECT r{};
        if (IsWindowVisible(h) && GetWindowRect(h, &r) && PtInRect(&r, at)) return h;
    }
    return nullptr;
}

// A button's card is its window's title, which another process can read.
void Label(HWND hwnd, const PanelCard& c) {
    wchar_t text[kLabelMax];
    swprintf_s(text, L"%ld %ld %ld %ld %.2f %d %ld %ld %.0f", c.at.left, c.at.top, c.at.right, c.at.bottom, c.radius, c.spot,
               c.from.x, c.from.y, c.since_ms);
    SetWindowTextW(hwnd, text);
}

bool Inside(HWND hwnd, LPARAM at) {
    RECT client{};
    GetClientRect(hwnd, &client);
    return PtInRect(&client, POINT{GET_X_LPARAM(at), GET_Y_LPARAM(at)}) != FALSE;
}

HWND MakeWindow(WNDPROC proc, const RECT& at) {
    static const ATOM cls = [proc] {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc   = proc;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kButtonWindowClass;
        return RegisterClassExW(&wc);
    }();
    if (!cls) return nullptr;
    const HWND hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kButtonWindowClass, L"",
                                      WS_POPUP, at.left, at.top, at.right - at.left, at.bottom - at.top, nullptr, nullptr,
                                      GetModuleHandleW(nullptr), nullptr);
    if (!hwnd) return nullptr;
    SetLayeredWindowAttributes(hwnd, 0, 1, LWA_ALPHA);  // can't be seen; at 0 clicks would go through
    SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
    return hwnd;
}

}  // namespace

bool PanelCard::Moving(double now_ms) const { return (from.x || from.y) && now_ms < since_ms + kPopupEnterSec * 1000; }

RECT PanelCard::Now(double now_ms) const {
    const float left = CurveAt(1, 0, kPopupEnterSec, /*ease_out=*/true, (now_ms - since_ms) / 1000);
    RECT        r    = at;
    OffsetRect(&r, std::lround(static_cast<float>(from.x) * left), std::lround(static_cast<float>(from.y) * left));
    return r;
}

LRESULT CALLBACK PanelButtons::Proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_CLOSE) {  // from outside, as a panel's own window
        PostQuitMessage(0);
        return 0;
    }
    const Hit* hit = reinterpret_cast<const Hit*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!hit) return DefWindowProcW(hwnd, msg, wparam, lparam);
    PanelButtons& self = *hit->owner;
    if (msg == SentMessage()) {
        RECT at{};
        GetWindowRect(hwnd, &at);
        const bool inside = PtInRect(&at, POINT{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)}) != FALSE;
        switch (wparam) {
            case kSentLeave:
                if (self.pointed_ == hit->id || self.held_ == hit->id) self.SetPointed({}, {});
                break;
            case kSentMove: self.Move(*hit, inside, /*down=*/true); break;
            case kSentDown: self.Hold(*hit); break;
            case kSentUp:   self.Release(*hit, inside); break;
        }
        return 0;
    }
    switch (msg) {
        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT leave{sizeof(leave), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&leave);
            // Without the button down, its release was missed.
            self.Move(*hit, Inside(hwnd, lparam), (wparam & MK_LBUTTON) != 0);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (self.pointed_ == hit->id) self.SetPointed({}, self.held_);
            return 0;
        case WM_LBUTTONDOWN:
            SetCapture(hwnd);
            self.Hold(*hit);
            return 0;
        case WM_LBUTTONUP: {
            self.Release(*hit, Inside(hwnd, lparam));  // first: ending the capture ends the press
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        case WM_CAPTURECHANGED:
            if (self.held_ == hit->id) self.SetPointed(self.pointed_, {});
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void PanelButtons::Move(const Hit& hit, bool inside, bool down) {
    SetPointed(inside ? hit.id : PanelButtonId{}, down ? held_ : PanelButtonId{});
}

void PanelButtons::Hold(const Hit& hit) { SetPointed(hit.id, hit.id); }

void PanelButtons::Release(const Hit& hit, bool inside) {
    const bool pressed = inside && held_ == hit.id;
    SetPointed(inside ? hit.id : PanelButtonId{}, {});
    if (pressed) press_(hit.id);
}

void PanelButtons::SetPointed(PanelButtonId pointed, PanelButtonId held) {
    pointed_ = std::move(pointed);
    held_    = std::move(held);
}

HWND PanelButtons::WindowOf(const PanelButtonId& id) const {
    for (const auto& hit : hits_)
        if (hit->id == id) return hit->hwnd;
    return nullptr;
}

// Higher up, it would take the clicks meant for what lies over the panel.
void PanelButtons::PlaceOver(const Hit& hit, HWND panel) const {
    HWND above = GetWindow(panel, GW_HWNDPREV);
    for (; above; above = GetWindow(above, GW_HWNDPREV)) {
        if (above == hit.hwnd) return;
        if (std::none_of(hits_.begin(), hits_.end(), [&](const auto& h) { return h->hwnd == above; })) break;
    }
    SetWindowPos(hit.hwnd, above ? above : HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

void PanelButtons::Set(const std::vector<PanelButtonAt>& buttons) {
    bool changed = false;
    std::erase_if(hits_, [&](const auto& hit) {
        if (std::any_of(buttons.begin(), buttons.end(), [&](const PanelButtonAt& b) { return b.id == hit->id; })) return false;
        if (pointed_ == hit->id) SetPointed({}, held_);
        if (held_ == hit->id) SetPointed(pointed_, {});
        SetWindowLongPtrW(hit->hwnd, GWLP_USERDATA, 0);  // the messages of its end aren't the user's
        DestroyWindow(hit->hwnd);
        changed = true;
        return true;
    });
    for (const PanelButtonAt& b : buttons) {
        auto it = std::find_if(hits_.begin(), hits_.end(), [&](const auto& hit) { return hit->id == b.id; });
        const bool added = it == hits_.end();
        if (added) {
            const HWND hwnd = MakeWindow(Proc, b.at);
            if (!hwnd) {
                if (!std::exchange(warned_, true)) ombra::Log::Warn("panels: no window for a button (%lu): it can't be pressed", GetLastError());
                continue;
            }
            it = hits_.insert(hits_.end(), std::make_unique<Hit>(Hit{b.id, hwnd, b.at, this}));
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(it->get()));
        }
        Hit& hit = **it;
        if (!EqualRect(&hit.at, &b.at)) {
            hit.at = b.at;
            SetWindowPos(hit.hwnd, nullptr, b.at.left, b.at.top, b.at.right - b.at.left, b.at.bottom - b.at.top,
                         SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
        }
        if (added || !(hit.card == b.card)) {
            hit.card = b.card;
            Label(hit.hwnd, b.card);
            changed = true;
        }
        if (b.over) PlaceOver(hit, b.over);
        if (added) ShowWindow(hit.hwnd, SW_SHOWNOACTIVATE);
    }
    if (!changed) return;
    if (const HWND overlay = FindWindowW(ombra::kOverlayWindowClassW, nullptr)) PostMessageW(overlay, PanelCardsMessage(), 0, 0);
}

std::vector<PanelCard> PanelCardsWithButtons() {
    std::vector<PanelCard> cards;
    for (HWND h = nullptr; (h = FindWindowExW(nullptr, h, kButtonWindowClass, nullptr)) != nullptr;) {
        wchar_t   text[kLabelMax]{};
        PanelCard c;
        if (!IsWindowVisible(h) || !GetWindowTextW(h, text, ARRAYSIZE(text)) ||
            swscanf_s(text, L"%ld %ld %ld %ld %f %d %ld %ld %lf", &c.at.left, &c.at.top, &c.at.right, &c.at.bottom, &c.radius, &c.spot,
                      &c.from.x, &c.from.y, &c.since_ms) != 9)
            continue;
        if (!IsRectEmpty(&c.at) && std::find(cards.begin(), cards.end(), c) == cards.end()) cards.push_back(c);
    }
    // The windows' order changes on its own.
    std::sort(cards.begin(), cards.end(), [](const PanelCard& a, const PanelCard& b) {
        return std::pair(a.at.left, a.at.top) < std::pair(b.at.left, b.at.top);
    });
    return cards;
}

UINT PanelCardsMessage() {
    static const UINT message = RegisterWindowMessageW(L"OmbraPanelCards");
    return message;
}

void PanelButtonPointer::Move(POINT at, bool free) {
    if (pressed_) return Send(pressed_, kSentMove, at);
    const HWND now = free ? ButtonWindowAt(at) : nullptr;
    if (now == over_) return;
    if (over_) Send(over_, kSentLeave);
    over_ = now;
    if (over_) Send(over_, kSentMove, at);
}

bool PanelButtonPointer::Down(POINT at, bool free) {
    Move(at, free);
    if (!over_) return false;
    pressed_ = over_;
    Send(pressed_, kSentDown);
    return true;
}

bool PanelButtonPointer::Up(POINT at) {
    if (!pressed_) return false;
    Send(std::exchange(pressed_, nullptr), kSentUp, at);
    return true;
}

void PanelButtonPointer::Leave() {
    if (over_) Send(over_, kSentLeave);
    over_ = pressed_ = nullptr;
}

void SendPanelPress(const PanelButtonId& id) {
    struct Sender {
        std::mutex                mutex;
        std::deque<PanelButtonId> unsent;
        bool                      running = false;

        void Run() {
            PipeClient engine;
            for (;;) {
                PanelButtonId next;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (unsent.empty()) {
                        running = false;
                        return;
                    }
                    next = std::move(unsent.front());
                    unsent.pop_front();
                }
                ombra::JsonValue req = ombra::JsonValue::MakeObject();
                req.Set("type", ombra::JsonValue::MakeStr("panel_press"));
                req.Set("addon", ombra::JsonValue::MakeStr(next.addon));
                req.Set("panel", ombra::JsonValue::MakeStr(next.panel));
                req.Set("button", ombra::JsonValue::MakeStr(next.button));
                const std::optional<ombra::JsonValue> reply = engine.Request(std::move(req), kEngineMs);
                const ombra::JsonValue *ok = reply ? reply->Find("ok") : nullptr, *error = reply ? reply->Find("error") : nullptr;
                if (!ok || !ok->b)
                    ombra::Log::Warn("panels: %s/%s: %s wasn't pressed: %s", next.addon.c_str(), next.panel.c_str(), next.button.c_str(),
                                     error ? error->str.c_str() : "no answer from the engine");
            }
        }
    };
    static Sender& sender = *new Sender;  // its thread may outlive main
    std::lock_guard<std::mutex> lock(sender.mutex);
    if (sender.unsent.size() >= kMaxUnsent) return;
    sender.unsent.push_back(id);
    if (!std::exchange(sender.running, true)) std::thread([] { sender.Run(); }).detach();
}

}  // namespace ombra_ui
