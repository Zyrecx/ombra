// The launchers that keep their installs in the Windows registry.
#pragma once

#include "ombra/games.h"

#include <windows.h>

#include <vector>

namespace ombra {

// GOG Galaxy installs are Inno Setup uninstall entries ("<id>_is1", Publisher "GOG.com"); Ubisoft Connect
// writes Launcher\Installs\<id>\InstallDir. Both take the hive and key path so a test can use a scratch key.
std::vector<GameEntry> ScanGog(HKEY hive, const wchar_t* uninstall_key);
std::vector<GameEntry> ScanUbisoft(HKEY hive, const wchar_t* installs_key);

}  // namespace ombra
