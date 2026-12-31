#include "ombra-ui/desktop_panels.h"

namespace ombra_ui {

void PanelButtonPointer::Move(PixelPoint, bool) {}
bool PanelButtonPointer::Down(PixelPoint, bool) { return false; }
bool PanelButtonPointer::Up(PixelPoint) { return false; }
void PanelButtonPointer::Leave() {}

std::vector<PanelCard> PanelCardsWithButtons() { return {}; }
void WakePanels() {}
void SetHeaderParts(void*, const std::vector<PixelRect>&) {}

}  // namespace ombra_ui
