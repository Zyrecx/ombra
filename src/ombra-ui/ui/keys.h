#pragma once

// Keys and modifiers as the controls and screens see them. The numbers are Windows' virtual-key and
// MOD_* ones on every platform: saved shortcuts hold them. Letters and digits are their own
// characters ('Z', '1'). keys_win.cpp checks each against Windows' own name.

namespace ombra_ui {

inline constexpr unsigned kKeyBackspace = 0x08, kKeyTab = 0x09, kKeyEnter = 0x0D, kKeyEscape = 0x1B, kKeySpace = 0x20,
                          kKeyPageUp = 0x21, kKeyPageDown = 0x22, kKeyEnd = 0x23, kKeyHome = 0x24, kKeyLeft = 0x25,
                          kKeyUp = 0x26, kKeyRight = 0x27, kKeyDown = 0x28, kKeyDelete = 0x2E, kKeyComma = 0xBC,
                          kKeyPeriod = 0xBE;

inline constexpr unsigned kModAlt = 1, kModCtrl = 2, kModShift = 4, kModWin = 8;

}  // namespace ombra_ui
