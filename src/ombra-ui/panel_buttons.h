// What makes the buttons of the on-screen panels clickable. A panel's window lets every click through
// (popup_window.h), so each button gets an invisible window of its own over it, for as long as it can be pressed.
#pragma once

#include <windows.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ombra_ui {

struct PanelButtonId {
    std::string addon, panel, button;
    bool operator==(const PanelButtonId&) const = default;
    bool None() const { return button.empty(); }
};

// The surface a button stands on. The overlay doesn't dim it.
struct PanelCard {
    RECT  at{};       // on the desktop; an attached one's without its fillets
    float radius = 0;
    int   spot   = -1;  // attached: the ToastSpot its shape grows from
    // On its way to `at` (PopupSlide): how far off it began, and when (motion::NowMs, one clock for all processes).
    POINT  from{};
    double since_ms = 0;
    bool   Moving(double now_ms) const;
    RECT   Now(double now_ms) const;
    bool   operator==(const PanelCard& o) const {
        return EqualRect(&at, &o.at) && radius == o.radius && spot == o.spot && from.x == o.from.x && from.y == o.from.y &&
               since_ms == o.since_ms;
    }
};

struct PanelButtonAt {
    PanelButtonId id;
    RECT          at{};            // on the desktop
    HWND          over = nullptr;  // the window it is drawn in: its own goes right above that one, never higher
    PanelCard     card{};
};

class PanelButtons {
public:
    using Press = std::function<void(const PanelButtonId&)>;
    explicit PanelButtons(Press press) : press_(std::move(press)) {}
    ~PanelButtons() { Set({}); }
    PanelButtons(const PanelButtons&) = delete;
    PanelButtons& operator=(const PanelButtons&) = delete;

    // Those that can be pressed now. One that was there before keeps its window, and a press under way.
    void Set(const std::vector<PanelButtonAt>& buttons);
    bool Empty() const { return hits_.empty(); }

    // The one the pointer is over, and whether it is held down there. A press counts when it is let go
    // over the button it began on. Nothing here takes the focus.
    const PanelButtonId& Pointed() const { return pointed_; }
    bool                 Down() const { return !held_.None() && held_ == pointed_; }

    HWND WindowOf(const PanelButtonId& id) const;

private:
    struct Hit {
        PanelButtonId id;
        HWND          hwnd = nullptr;
        RECT          at{};
        PanelButtons* owner = nullptr;
        PanelCard     card{};
    };
    static LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
    void Move(const Hit& hit, bool inside, bool down);
    void Hold(const Hit& hit);
    void Release(const Hit& hit, bool inside);
    void SetPointed(PanelButtonId pointed, PanelButtonId held);
    void PlaceOver(const Hit& hit, HWND panel) const;

    const Press                       press_;
    std::vector<std::unique_ptr<Hit>> hits_;  // their windows point at them
    PanelButtonId                     pointed_, held_;
    bool                              warned_ = false;
};

// The pointer over the open overlay, which covers the panels and so gets their clicks: hands on to a button's
// window what is meant for it. `free`: the overlay has nothing of its own there. Points are the desktop's.
class PanelButtonPointer {
public:
    void Move(POINT at, bool free);
    bool Down(POINT at, bool free);  // true: a press on a button began, the overlay leaves it alone
    bool Up(POINT at);               // true: it was that press
    void Leave();
    bool Over() const { return over_ != nullptr; }
    bool Pressing() const { return pressed_ != nullptr; }

private:
    HWND over_ = nullptr, pressed_ = nullptr;
};

// The cards of all buttons that can be pressed now, whichever process shows them.
std::vector<PanelCard> PanelCardsWithButtons();
// Sent to the overlay's window when they may have changed.
UINT PanelCardsMessage();

// Tells the engine a button was pressed. Doesn't wait; presses arrive in order.
void SendPanelPress(const PanelButtonId& id);

}  // namespace ombra_ui
