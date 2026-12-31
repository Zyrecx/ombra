#include "ombra-ui/driver.h"
#include "ombra-ui/driver_system.h"

#include "ombra-ui/overlay_window.h"

#include <windows.h>

#include <cstdio>
#include <filesystem>

namespace ombra_ui {

DriverEngine::~DriverEngine() {
    if (process_) CloseHandle(process_);
}

bool DriverEngine::Start(const std::wstring& program, std::string& error) {
    STARTUPINFOW        si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    std::wstring        cmd = L"\"" + program + L"\"";
    if (!CreateProcessW(program.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        error = "err " + std::to_string(GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    process_ = pi.hProcess;
    return true;
}

unsigned long DriverEngine::Pid() const { return process_ ? GetProcessId(process_) : 0; }

std::string DriverEngine::ExitCode() const {
    DWORD code = 0;
    if (process_) GetExitCodeProcess(process_, &code);
    char text[16];
    std::snprintf(text, sizeof(text), "0x%08lX", code);
    return text;
}

void DriverEngine::WaitOrEnd(int ms) {
    if (process_ && WaitForSingleObject(process_, static_cast<DWORD>(ms)) == WAIT_TIMEOUT) TerminateProcess(process_, 1);
}

void DrawWithoutGpu() { SetSoftwareRendering(true); }

std::wstring DriveHomeDir() {
    return (std::filesystem::temp_directory_path() / L"ombra-drive" / L"home").wstring();
}

}  // namespace ombra_ui
