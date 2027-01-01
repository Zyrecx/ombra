#include "ombra-ui/machine.h"

#include "ombra/proc_linux.h"
#include "ombra/util.h"

#include <gtk/gtk.h>
#include <unistd.h>

#include <cmath>
#include <string>

namespace ombra_ui {

std::optional<MainDisplay> FindMainDisplay() {
    GdkDisplay* const display = gdk_display_get_default();
    if (!display) return {};
    auto* const first = static_cast<GdkMonitor*>(g_list_model_get_item(gdk_display_get_monitors(display), 0));
    if (!first) return {};
    GdkRectangle at{};
    gdk_monitor_get_geometry(first, &at);  // in the desktop's units: its scale makes them pixels
    const double      scale = gdk_monitor_get_scale(first);
    const MainDisplay found{static_cast<int>(std::lround(at.width * scale)), static_cast<int>(std::lround(at.height * scale)),
                            static_cast<int>(std::lround(gdk_monitor_get_refresh_rate(first) / 1000.0))};
    g_object_unref(first);
    return found;
}

double MemoryGb() {
    const long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGESIZE);
    return pages > 0 && size > 0 ? static_cast<double>(pages) * static_cast<double>(size) / (1024.0 * 1024.0 * 1024.0) : 0;
}

double ProcessAgeMs() { return ombra::ProcessAgeSeconds(getpid()).value_or(0) * 1000.0; }

std::wstring HomeFolder() { return ombra::WideFromUtf8(g_get_home_dir()); }

bool IsSharedRuntimeLocation(const std::wstring& path) {
    auto under = [&](std::wstring root) {
        while (!root.empty() && root.back() == L'/') root.pop_back();
        return !root.empty() && path.starts_with(root + L"/");
    };
    const char* const java = g_getenv("JAVA_HOME");
    return under(L"/usr") || under(L"/opt") || (java && under(ombra::WideFromUtf8(java)));
}

}  // namespace ombra_ui
