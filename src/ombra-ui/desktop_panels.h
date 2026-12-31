// What the open overlay and the on-screen panels, drawn by another process, tell each other. On Windows their
// windows carry it (panel_buttons.cpp, panel_window.cpp); on Linux no panels are shown yet, so there is none.
#pragma once

#include "ombra-ui/panel_board.h"

#include <vector>

namespace ombra_ui {

// The pointer over the open overlay, which covers the panels and so gets their clicks: hands on to a button's
// window what is meant for it. `free`: the overlay has nothing of its own there. Points are the desktop's.
class PanelButtonPointer {
public:
    void Move(PixelPoint at, bool free);
    bool Down(PixelPoint at, bool free);  // true: a press on a button began, the overlay leaves it alone
    bool Up(PixelPoint at);               // true: it was that press
    void Leave();
    bool Over() const { return over_ != nullptr; }
    bool Pressing() const { return pressed_ != nullptr; }

private:
    void *over_ = nullptr, *pressed_ = nullptr;  // windows
};

// The cards of all buttons that can be pressed now, whichever process shows them.
std::vector<PanelCard> PanelCardsWithButtons();

// Has the panels see now whether the overlay is open, for their buttons and its header. Doesn't wait.
void WakePanels();
// What the open overlay shows at its top, in its window, for as long as that lives: panels in the way move below it.
// At most kHeaderParts. `overlay`: its window, as the system has it.
inline constexpr size_t kHeaderParts = 4;
void SetHeaderParts(void* overlay, const std::vector<PixelRect>& parts);

}  // namespace ombra_ui
