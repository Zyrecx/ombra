#include "ombra-ui/driver.h"
#include "ombra-ui/driver_system.h"

#include "ombra/util.h"

#include <glib.h>

#include <string>

namespace ombra_ui {

DriverEngine::~DriverEngine() = default;

bool DriverEngine::Start(const std::wstring&, std::string& error) {
    error = "there is no engine for Linux yet";
    return false;
}

unsigned long DriverEngine::Pid() const { return 0; }
std::string   DriverEngine::ExitCode() const { return "none"; }
void          DriverEngine::WaitOrEnd(int) {}

void DrawWithoutGpu() {}  // a frame that is read back never uses it (OverlayWindow::ReadFrame)

std::wstring DriveHomeDir() {
    return ombra::WideFromUtf8(std::string(g_get_user_cache_dir()) + "/ombra-drive/home");
}

}  // namespace ombra_ui
