#include "ombra-ui/engine_child.h"

#include <windows.h>

namespace ombra_ui {

EngineChildResult RunEngineChild(const std::wstring& program, const std::vector<std::wstring>& args, std::chrono::milliseconds wait) {
    std::wstring line = L"\"" + program + L"\"";
    for (const std::wstring& arg : args) line += L" \"" + arg + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    EngineChildResult   result;
    if (!CreateProcessW(program.c_str(), line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                        nullptr, nullptr, &si, &pi)) {
        result.error = "CreateProcessW failed (" + std::to_string(GetLastError()) + ")";
        return result;
    }
    CloseHandle(pi.hThread);
    DWORD code = 0;
    if (WaitForSingleObject(pi.hProcess, static_cast<DWORD>(wait.count())) != WAIT_OBJECT_0) result.running = true;
    else if (GetExitCodeProcess(pi.hProcess, &code)) result.exit_code = static_cast<int>(code);
    CloseHandle(pi.hProcess);
    return result;
}

}  // namespace ombra_ui
