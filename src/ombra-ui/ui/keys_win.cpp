#include "ombra-ui/ui/keys.h"

#include <windows.h>

namespace ombra_ui {

static_assert(kKeyBackspace == VK_BACK && kKeyTab == VK_TAB && kKeyEnter == VK_RETURN && kKeyEscape == VK_ESCAPE);
static_assert(kKeySpace == VK_SPACE && kKeyPageUp == VK_PRIOR && kKeyPageDown == VK_NEXT);
static_assert(kKeyEnd == VK_END && kKeyHome == VK_HOME && kKeyDelete == VK_DELETE);
static_assert(kKeyLeft == VK_LEFT && kKeyUp == VK_UP && kKeyRight == VK_RIGHT && kKeyDown == VK_DOWN);
static_assert(kKeyComma == VK_OEM_COMMA && kKeyPeriod == VK_OEM_PERIOD);
static_assert(kKeyMenu == VK_APPS && kKeyF10 == VK_F10);
static_assert(kModAlt == MOD_ALT && kModCtrl == MOD_CONTROL && kModShift == MOD_SHIFT && kModWin == MOD_WIN);

}  // namespace ombra_ui
