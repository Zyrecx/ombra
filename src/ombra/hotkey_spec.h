#pragma once

// "Mod+Mod+Key" hotkey strings (config's hotkeys.*): parsing, the one canonical spelling, and the
// rule for what may be bound at all. Shared by the engine (registration, set_config validation) and
// ombra-ui (the capture control, conflict checks) so the two can never disagree on what a string
// means. No engine or UI dependencies: it builds into ombra_core and the ombra-ui exe alike.

#include <string>
#include <string_view>

namespace ombra {

// Modifiers and keys carry Windows' numbers on every system (hotkeys_win.cpp checks them against windows.h).
// Letters and digits are their capital ASCII codes; F1-F24 and Num0-Num9 run on from their first.
inline constexpr unsigned kHotkeyAlt = 0x1, kHotkeyCtrl = 0x2, kHotkeyShift = 0x4, kHotkeyWin = 0x8;

namespace key_code {
inline constexpr unsigned kShift = 0x10, kCtrl = 0x11, kAlt = 0x12, kPause = 0x13, kPageUp = 0x21, kPageDown = 0x22,
                          kEnd = 0x23, kHome = 0x24, kInsert = 0x2D, kDelete = 0x2E, kLeftWin = 0x5B, kRightWin = 0x5C,
                          kNum0 = 0x60, kF1 = 0x70, kScrollLock = 0x91, kLeftShift = 0xA0, kRightShift = 0xA1,
                          kLeftCtrl = 0xA2, kRightCtrl = 0xA3, kLeftAlt = 0xA4, kRightAlt = 0xA5;
}  // namespace key_code

struct HotkeyCombo {
    unsigned mods = 0;  // kHotkeyAlt | kHotkeyCtrl | kHotkeyShift | kHotkeyWin
    unsigned vk   = 0;
    bool operator==(const HotkeyCombo&) const = default;
};

// Case-insensitive, any modifier order ("alt+f10", "Shift+Ctrl+Home"). False on anything
// unrecognised; callers fall back to a known default rather than guess.
bool ParseHotkeySpec(std::string_view spec, HotkeyCombo& out);

// Canonical spelling: Ctrl+Alt+Shift+Win+Key. Empty if `vk` isn't a bindable key.
std::string FormatHotkeySpec(const HotkeyCombo& combo);

// The key's own name ("F10", "Z", "PageUp"); empty if it can't be bound.
std::string HotkeyKeyName(unsigned vk);

// Modifier keys themselves (either side), which a capture control shows live but never commits.
bool IsModifierVk(unsigned vk);

enum class HotkeyProblem {
    None,
    Unparseable,    // not a key this build can bind
    NeedsModifier,  // a bare key, or Shift alone: it would fire while typing or playing
    Reserved,       // Alt+F4
};

// What's wrong with binding `combo` globally, if anything. F13-F24 may be bound bare (no keyboard
// types them; they exist for macro keys). Shift alone doesn't count as a modifier: under
// RegisterHotKey, Shift+A would eat every capital A typed anywhere.
HotkeyProblem ValidateHotkeyCombo(const HotkeyCombo& combo);
HotkeyProblem ValidateHotkeySpec(std::string_view spec);

// One plain sentence for a problem, for set_config's rejection and the capture control.
const char* HotkeyProblemText(HotkeyProblem problem);

}  // namespace ombra
