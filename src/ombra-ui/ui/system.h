#pragma once

// What the controls ask the operating system. One .cpp per platform: system_win.cpp here.

#include <cstdint>

namespace ombra_ui {

// The modifiers held down right now (kMod*), from the keyboard. Key handlers ask HeldMods (controls.h).
unsigned SystemHeldMods();

// How long the pointer rests on a menu row before its submenu opens; `fallback` if there is no such setting.
int SystemMenuDelayMs(int fallback);

// Milliseconds since the PC started, for comparing two moments.
uint64_t UptimeMs();

// A letter or a digit in any script.
bool IsLetterOrDigit(wchar_t c);

struct LocalTime {
    int year = 0, month = 1, day = 1;  // from 1
    int hour = 0, minute = 0, second = 0;
};
LocalTime LocalNow();
// At the offset from UTC that date had: summer time in summer, also when asked in winter.
LocalTime LocalAt(int64_t unix_seconds);

}  // namespace ombra_ui
