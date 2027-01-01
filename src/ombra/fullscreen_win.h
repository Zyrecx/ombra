// Where Windows keeps "Disable fullscreen optimizations", and the value it is a part of.
#pragma once

#include "ombra/fullscreen.h"

#include <windows.h>

#include <string>

namespace ombra {

// The Compatibility tab stores its choices as a REG_SZ named after the exe's full path: tokens
// separated by spaces, usually after a "~".
bool HasNoFullscreenOptimizations(const std::wstring& layers);
// `layers` without that token, every other one kept in order. Empty when no other setting is left:
// the value should go.
std::wstring WithoutNoFullscreenOptimizations(const std::wstring& layers);

// Where the values live. Tests point these at a scratch key.
struct CompatLayerKeys {
    HKEY           user_hive    = HKEY_CURRENT_USER;
    HKEY           machine_hive = HKEY_LOCAL_MACHINE;
    const wchar_t* user         = L"Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Layers";
    const wchar_t* machine      = L"Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Layers";
};
FullscreenFlag ReadFullscreenFlag(const std::wstring& exe_path, const CompatLayerKeys& keys);
bool           ClearUserFullscreenFlag(const std::wstring& exe_path, const CompatLayerKeys& keys);

}  // namespace ombra
