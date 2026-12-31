// ombra-ui.exe --drive (driver.cpp).
#pragma once

#include <string>

namespace ombra_ui {

// The isolated instance (OMBRA_HOME) every --drive run uses: %TEMP%\ombra-drive\home, on Linux
// ~/.cache/ombra-drive/home (/tmp is shared, and the user's settings and clips get copied here).
std::wstring DriveHomeDir();
int RunDrive(int argc, wchar_t** argv);

}  // namespace ombra_ui
