#include "ombra/reconfig.h"

#include "ombra/brand.h"
#include "ombra/paths.h"
#include "ombra/update.h"

#include <windows.h>

namespace ombra {

bool SetAutostart(bool enable) {
    // An isolated instance (OMBRA_HOME, i.e. a test) must not rewrite the real install's Run key.
    if (Instance().isolated) return true;
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      0, KEY_SET_VALUE, &key) != ERROR_SUCCESS) {
        return false;
    }
    if (enable) {
        wchar_t self_path[MAX_PATH];
        DWORD n = GetModuleFileNameW(nullptr, self_path, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            std::wstring val = L"\"" + ScoopStablePath(self_path) + L"\"";
            RegSetValueExW(key, L"" OMBRA_INSTALL_ID, 0, REG_SZ,
                            reinterpret_cast<const BYTE*>(val.c_str()),
                            static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
        }
    } else {
        RegDeleteValueW(key, L"" OMBRA_INSTALL_ID);
    }
    RegCloseKey(key);
    return true;
}

}  // namespace ombra
