#include "ombra/display_id.h"

#include "ombra/util.h"

#include <algorithm>
#include <tuple>

namespace ombra {

static bool IsInternal(DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY t) {
    return t == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL || t == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_LVDS ||
           t == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED || t == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED;
}

std::string PrimaryDisplayDevice() {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &info)) return {};
    return NarrowUtf8(info.szDevice);
}

std::vector<ActiveDisplay> ActiveDisplays() {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG                                 got = ERROR_INSUFFICIENT_BUFFER;
    for (int i = 0; i < 3 && got == ERROR_INSUFFICIENT_BUFFER; ++i) {  // one may be plugged in between the calls
        UINT32 path_count = 0, mode_count = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) return {};
        paths.resize(path_count);
        modes.resize(mode_count);
        got = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr);
        if (got == ERROR_SUCCESS) paths.resize(path_count);
    }
    if (got != ERROR_SUCCESS) return {};

    std::vector<ActiveDisplay> out;
    for (const DISPLAYCONFIG_PATH_INFO& path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source), path.sourceInfo.adapterId, path.sourceInfo.id};
        DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
        target.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof(target), path.targetInfo.adapterId, path.targetInfo.id};
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS ||
            !target.monitorDevicePath[0])
            continue;
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        if (!EnumDisplaySettingsExW(source.viewGdiDeviceName, ENUM_CURRENT_SETTINGS, &mode, 0)) continue;
        const LONG x = mode.dmPosition.x, y = mode.dmPosition.y;
        out.push_back({NarrowUtf8(target.monitorDevicePath), NarrowUtf8(target.monitorFriendlyDeviceName),
                       NarrowUtf8(source.viewGdiDeviceName), IsInternal(target.outputTechnology),
                       {x, y, x + static_cast<LONG>(mode.dmPelsWidth), y + static_cast<LONG>(mode.dmPelsHeight)}});
    }
    std::sort(out.begin(), out.end(), [](const ActiveDisplay& a, const ActiveDisplay& b) {
        return std::tie(a.bounds.left, a.bounds.top, a.id) < std::tie(b.bounds.left, b.bounds.top, b.id);
    });
    return out;
}

}  // namespace ombra
