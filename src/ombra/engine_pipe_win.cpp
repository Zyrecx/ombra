#include "ombra/engine_pipe_system.h"

#include "ombra/brand.h"
#include "ombra/capture_picker.h"
#include "ombra/child_process.h"
#include "ombra/engine_pipe.h"
#include "ombra/log.h"
#include "ombra/util.h"

#include <windows.h>

#include <tlhelp32.h>

#include <algorithm>
#include <cwctype>
#include <set>
#include <string_view>

namespace ombra {

std::vector<std::pair<std::string, std::string>> ListRunningProcessesUtf8() {
    std::vector<std::pair<std::string, std::string>> out;  // {name, full path}

    std::set<std::wstring> windowed_names_lower;
    for (const WindowInfo& w : EnumerateCapturableWindows()) {
        if (w.process.empty()) continue;
        std::wstring name_lower = WideFromUtf8(w.process);
        for (auto& c : name_lower) c = static_cast<wchar_t>(towlower(c));
        windowed_names_lower.insert(std::move(name_lower));
    }

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;

    std::set<std::wstring> seen_lower;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID == 0 || pe.th32ProcessID == 4) continue;  // System Idle / System
            std::wstring name = pe.szExeFile;
            std::wstring name_lower = name;
            for (auto& c : name_lower) c = static_cast<wchar_t>(towlower(c));
            if (name_lower == L"" OMBRA_ENGINE_EXE || name_lower == L"" OMBRA_UI_EXE) continue;
            if (!windowed_names_lower.count(name_lower)) continue;
            if (!seen_lower.insert(name_lower).second) continue;

            out.emplace_back(NarrowUtf8(name), NarrowUtf8(ProcessImagePath(pe.th32ProcessID)));
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    std::sort(out.begin(), out.end());
    return out;
}

std::wstring EnvironmentWith(const EnvironmentValues& values) {
    std::wstring env;
    if (wchar_t* block = GetEnvironmentStringsW()) {
        for (const wchar_t* var = block; *var; var += wcslen(var) + 1) {
            const std::wstring_view v        = var;
            const auto              replaces = [&](const auto& value) {
                const std::wstring& key = value.first;
                return v.size() > key.size() && v[key.size()] == L'=' &&
                       CompareStringOrdinal(v.data(), int(key.size()), key.data(), int(key.size()), TRUE) == CSTR_EQUAL;
            };
            if (std::none_of(values.begin(), values.end(), replaces)) env.append(v).push_back(L'\0');
        }
        FreeEnvironmentStringsW(block);
    }
    for (const auto& [name, value] : values) env.append(name).append(L"=").append(value).push_back(L'\0');
    env.push_back(L'\0');
    return env;
}

bool StartSuccessorEngine(EnvironmentValues handed_over) {
    wchar_t exe_path[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) == 0) {
        Log::Warn("self-restart: GetModuleFileNameW failed (%lu) -- not restarting", GetLastError());
        return false;
    }
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    // The successor's own copy of the environment carries our pid, so no other child spawned
    // meanwhile sees it.
    handed_over.emplace_back(kSelfRestartEnv, std::to_wstring(GetCurrentProcessId()));
    std::wstring env = EnvironmentWith(handed_over);
    const BOOL spawned = CreateProcessW(exe_path, nullptr, nullptr, nullptr, FALSE,
                                        CREATE_NEW_CONSOLE | CREATE_UNICODE_ENVIRONMENT, env.data(), nullptr, &si, &pi);
    const DWORD spawn_error = GetLastError();
    if (spawned) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        Log::Warn("self-restart: CreateProcessW failed (%lu) -- not restarting", spawn_error);
        return false;
    }
    return true;
}

std::function<bool()> StartCapturebench() {
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    wchar_t cmd[] = L"" OMBRA_ENGINE_EXE " capturebench";
    if (!CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE, nullptr, nullptr, &si, &pi)) return {};
    CloseHandle(pi.hThread);
    // Without this, capturebench.cpp's own SetForegroundWindow(window.Hwnd()) call
    // (after its countdown) is a different, unrelated process from Windows' point of
    // view -- this engine process is a headless background service that was never
    // itself the foreground window, so it has no foreground-setting right of its own to
    // implicitly hand to a child it spawns. Confirmed live: closing
    // the Settings overlay before firing "run" (screens.cpp) was necessary but not
    // sufficient -- capturebench still logged frames=0 aborted_focus=1, instantly, even
    // with the overlay gone. AllowSetForegroundWindow explicitly grants capturebench's
    // PID the right regardless of which process currently owns the foreground, which is
    // the standard fix for exactly this "spawned helper needs to grab focus itself"
    // pattern.
    AllowSetForegroundWindow(pi.dwProcessId);
    return [process = pi.hProcess] { return WaitForSuccess(process); };
}

std::optional<SystemMemory> ReadSystemMemory() {
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (!GlobalMemoryStatusEx(&mem)) return std::nullopt;
    return SystemMemory{static_cast<double>(mem.ullTotalPhys) / (1024.0 * 1024.0), static_cast<double>(mem.dwMemoryLoad)};
}

}  // namespace ombra
