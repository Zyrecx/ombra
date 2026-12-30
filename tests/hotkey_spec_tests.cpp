// Hotkey specs (hotkey_spec.h): parsing, the canonical spelling and what may be bound.

#include <doctest/doctest.h>

#include "ombra/hotkey_spec.h"

namespace ombra::test {

TEST_CASE("hotkey spec: parse is case-insensitive and order-free; format is canonical") {
    HotkeyCombo a, b;
    REQUIRE(ParseHotkeySpec("alt+f10", a));
    REQUIRE(ParseHotkeySpec("Alt+F10", b));
    CHECK(a == b);
    CHECK(a.mods == kHotkeyAlt);
    CHECK(a.vk == 0x79);

    HotkeyCombo c;
    REQUIRE(ParseHotkeySpec("shift+win+ctrl+alt+pageup", c));
    CHECK(FormatHotkeySpec(c) == "Ctrl+Alt+Shift+Win+PageUp");

    HotkeyCombo n;
    REQUIRE(ParseHotkeySpec("Ctrl+Num7", n));
    CHECK(n.vk == 0x67);
    CHECK(FormatHotkeySpec(n) == "Ctrl+Num7");
}

TEST_CASE("hotkey spec: every key that can be bound reads back from its own name") {
    int bindable = 0;
    for (unsigned vk = 0; vk < 0x100; ++vk) {
        const std::string name = HotkeyKeyName(vk);
        if (name.empty()) continue;
        ++bindable;
        HotkeyCombo combo;
        CHECK_MESSAGE(ParseHotkeySpec("Ctrl+" + name, combo), name);
        CHECK_MESSAGE((combo.mods == kHotkeyCtrl && combo.vk == vk), name);
        CHECK_FALSE_MESSAGE(IsModifierVk(vk), name);
    }
    CHECK(bindable == 26 + 10 + 24 + 10 + 8);  // letters, digits, F keys, number pad, named keys
}

TEST_CASE("hotkey spec: rejects what it can't bind") {
    HotkeyCombo c;
    CHECK_FALSE(ParseHotkeySpec("", c));
    CHECK_FALSE(ParseHotkeySpec("Alt+", c));
    CHECK_FALSE(ParseHotkeySpec("Alt+Alt+X", c));
    CHECK_FALSE(ParseHotkeySpec("Hyper+X", c));
    CHECK_FALSE(ParseHotkeySpec("Alt+F25", c));
    CHECK_FALSE(ParseHotkeySpec("Alt+`", c));  // layout-dependent, deliberately unsupported
    CHECK(FormatHotkeySpec(HotkeyCombo{kHotkeyAlt, 0xC0}).empty());  // that key's code on a US layout
}

TEST_CASE("hotkey spec: a global hotkey needs Ctrl, Alt or Win") {
    CHECK(ValidateHotkeySpec("Alt+F10") == HotkeyProblem::None);
    CHECK(ValidateHotkeySpec("Win+F9") == HotkeyProblem::None);
    CHECK(ValidateHotkeySpec("A") == HotkeyProblem::NeedsModifier);
    CHECK(ValidateHotkeySpec("F12") == HotkeyProblem::NeedsModifier);
    // Shift alone would eat every capital letter under RegisterHotKey.
    CHECK(ValidateHotkeySpec("Shift+A") == HotkeyProblem::NeedsModifier);
    // Macro keys nobody types may stand alone.
    CHECK(ValidateHotkeySpec("F13") == HotkeyProblem::None);
    CHECK(ValidateHotkeySpec("Shift+F24") == HotkeyProblem::None);
    CHECK(ValidateHotkeySpec("Alt+F4") == HotkeyProblem::Reserved);
    CHECK(ValidateHotkeySpec("Ctrl+Alt+F4") == HotkeyProblem::None);
    CHECK(ValidateHotkeySpec("nonsense") == HotkeyProblem::Unparseable);
}

}  // namespace ombra::test
