#pragma once

// What the controls ask the operating system. One .cpp per platform: system_win.cpp, system_linux.cpp.

#include <cstdint>
#include <optional>
#include <string>

namespace ombra_ui {

// The modifiers held down right now (kMod*), from the keyboard. Key handlers ask HeldMods (controls.h).
unsigned SystemHeldMods();

// How long the pointer rests on a menu row before its submenu opens; `fallback` if there is no such setting.
int SystemMenuDelayMs(int fallback);

// How soon and how near the first press a second one must be to make a double-click.
struct DoubleClick {
    double ms = 0;
    float  dx = 0, dy = 0;  // pixels, to either side
};
DoubleClick SystemDoubleClick();

// Whether the user asked the system for light programs.
bool SystemThemeIsLight();

// Milliseconds since the PC started, for comparing two moments.
uint64_t UptimeMs();

// Free space for this user where `folder` is or would be: `folder` becomes the nearest one that exists.
// Nothing when there is none, as on an unplugged drive.
std::optional<uint64_t> FreeBytesNear(std::wstring& folder);
// Answers `bytes` for every folder that has an answer, so pictures of a page don't change with the disk.
void HoldFreeBytes(uint64_t bytes);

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
