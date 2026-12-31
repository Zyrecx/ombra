#include "ombra-ui/ui/system.h"

#include "ombra-ui/ui/keys.h"
#include "ombra/util.h"

#include <windows.h>

namespace ombra_ui {

static LocalTime FromSystemTime(const SYSTEMTIME& t) {
    return {t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond};
}

unsigned SystemHeldMods() {
    const auto down = [](int vk) { return (GetKeyState(vk) & 0x8000) != 0; };
    unsigned mods = 0;
    if (down(VK_CONTROL)) mods |= kModCtrl;
    if (down(VK_MENU)) mods |= kModAlt;
    if (down(VK_SHIFT)) mods |= kModShift;
    if (down(VK_LWIN) || down(VK_RWIN)) mods |= kModWin;
    return mods;
}

int SystemMenuDelayMs(int fallback) {
    UINT delay = 0;
    return SystemParametersInfoW(SPI_GETMENUSHOWDELAY, 0, &delay, 0) ? static_cast<int>(delay < 60000 ? delay : 60000) : fallback;
}

DoubleClick SystemDoubleClick() {
    return {static_cast<double>(GetDoubleClickTime()), GetSystemMetrics(SM_CXDOUBLECLK) * 0.5f,
            GetSystemMetrics(SM_CYDOUBLECLK) * 0.5f};
}

bool SystemThemeIsLight() { return ombra::WindowsAppsUseLightTheme(); }

uint64_t UptimeMs() { return GetTickCount64(); }

static uint64_t g_held_free_bytes = 0;  // 0: the disk's own

void HoldFreeBytes(uint64_t bytes) { g_held_free_bytes = bytes; }

std::optional<uint64_t> FreeBytesNear(std::wstring& folder) {
    ULARGE_INTEGER avail{};
    while (!folder.empty() && !GetDiskFreeSpaceExW(folder.c_str(), &avail, nullptr, nullptr)) {
        const size_t up = folder.find_last_of(L"\\/");
        folder.resize(up == std::wstring::npos ? 0 : up);
    }
    if (folder.empty()) return std::nullopt;
    return g_held_free_bytes ? g_held_free_bytes : avail.QuadPart;
}

bool IsLetterOrDigit(wchar_t c) { return IsCharAlphaNumericW(c) != 0; }

LocalTime LocalNow() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    return FromSystemTime(t);
}

LocalTime LocalAt(int64_t unix_seconds) {
    const uint64_t ticks = static_cast<uint64_t>(unix_seconds) * 10'000'000ull + 116'444'736'000'000'000ull;
    const FILETIME utc{static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
    SYSTEMTIME t{}, local{};
    FileTimeToSystemTime(&utc, &t);
    SystemTimeToTzSpecificLocalTimeEx(nullptr, &t, &local);
    return FromSystemTime(local);
}

}  // namespace ombra_ui
