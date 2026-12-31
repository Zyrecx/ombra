#include "ombra-ui/ui/system.h"

#include "ombra-ui/ui/keys.h"
#include "ombra/util.h"

#include <gtk/gtk.h>

#include <ctime>

#include <sys/statvfs.h>

namespace ombra_ui {

// As the last event said: a Wayland program hears of the keyboard only while it has it.
unsigned SystemHeldMods() {
    GdkDisplay* const display  = gdk_display_get_default();
    GdkSeat* const    seat     = display ? gdk_display_get_default_seat(display) : nullptr;
    GdkDevice* const  keyboard = seat ? gdk_seat_get_keyboard(seat) : nullptr;
    if (!keyboard) return 0;
    const GdkModifierType held = gdk_device_get_modifier_state(keyboard);
    unsigned              mods = 0;
    if (held & GDK_CONTROL_MASK) mods |= kModCtrl;
    if (held & GDK_ALT_MASK) mods |= kModAlt;
    if (held & GDK_SHIFT_MASK) mods |= kModShift;
    if (held & GDK_SUPER_MASK) mods |= kModWin;
    return mods;
}

int SystemMenuDelayMs(int fallback) { return fallback; }  // no desktop has one for every program

DoubleClick SystemDoubleClick() {
    int                ms = 400, distance = 5;  // GTK's own defaults
    GdkDisplay* const display = gdk_display_get_default();
    if (display)
        g_object_get(gtk_settings_get_for_display(display), "gtk-double-click-time", &ms, "gtk-double-click-distance", &distance,
                     nullptr);
    return {static_cast<double>(ms), static_cast<float>(distance), static_cast<float>(distance)};
}

// GTK read it from the desktop when it connected, and follows it: nothing is asked here.
bool SystemThemeIsLight() {
    GdkDisplay* const display = gdk_display_get_default();
    if (!display) return false;
    GtkInterfaceColorScheme scheme = GTK_INTERFACE_COLOR_SCHEME_UNSUPPORTED;
    g_object_get(gtk_settings_get_for_display(display), "gtk-interface-color-scheme", &scheme, nullptr);
    return scheme == GTK_INTERFACE_COLOR_SCHEME_LIGHT;  // no preference: dark, as Ombra's own default
}

uint64_t UptimeMs() {
    timespec t{};
    clock_gettime(CLOCK_BOOTTIME, &t);  // counts sleep too
    return static_cast<uint64_t>(t.tv_sec) * 1000 + static_cast<uint64_t>(t.tv_nsec) / 1'000'000;
}

static uint64_t g_held_free_bytes = 0;  // 0: the disk's own

void HoldFreeBytes(uint64_t bytes) { g_held_free_bytes = bytes; }

std::optional<uint64_t> FreeBytesNear(std::wstring& folder) {
    struct statvfs fs{};
    while (!folder.empty() && statvfs(ombra::NarrowUtf8(folder).c_str(), &fs) != 0) {
        const size_t up = folder.find_last_of(L'/');
        folder.resize(up == std::wstring::npos || folder.size() == 1 ? 0 : up == 0 ? 1 : up);
    }
    // No blocks at all: a file system that doesn't count its space (some FUSE ones).
    if (folder.empty() || fs.f_blocks == 0) return std::nullopt;
    return g_held_free_bytes ? g_held_free_bytes : static_cast<uint64_t>(fs.f_bavail) * fs.f_frsize;
}

bool IsLetterOrDigit(wchar_t c) { return g_unichar_isalnum(static_cast<gunichar>(c)); }

static LocalTime Local(std::time_t at) {
    std::tm t{};
    localtime_r(&at, &t);
    return {t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec};
}

LocalTime LocalNow() { return Local(std::time(nullptr)); }

LocalTime LocalAt(int64_t unix_seconds) { return Local(static_cast<std::time_t>(unix_seconds)); }

}  // namespace ombra_ui
