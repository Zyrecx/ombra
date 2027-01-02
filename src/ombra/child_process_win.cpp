#include "ombra/child_process.h"
#include "ombra/child_process_platform.h"

#include "ombra/util.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

namespace ombra {

namespace child_process_detail {

std::wstring CommandLineOf(const std::vector<std::wstring>& args) {
    std::wstring line;
    for (const std::wstring& arg : args) {
        if (!line.empty()) line += L' ';
        line += L'"';
        size_t backslashes = 0;  // they only escape when a quote follows, and then count double
        for (const wchar_t c : arg) {
            if (c == L'"') line.append(backslashes + 1, L'\\');
            backslashes = c == L'\\' ? backslashes + 1 : 0;
            line += c;
        }
        line.append(backslashes, L'\\');
        line += L'"';
    }
    return line;
}

void WriteToStdout(const std::string& text) {
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!out || out == INVALID_HANDLE_VALUE) {
        // Typed in a terminal: main.cpp pointed the C runtime's stdout at it, not this handle.
        std::fputs(text.c_str(), stdout);
        std::fflush(stdout);
        return;
    }
    DWORD written = 0;
    WriteFile(out, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
}

void EndThisProcess(int exit_code) {
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(exit_code));
    std::abort();  // never reached: the call above doesn't return for the own process
}

}  // namespace child_process_detail

ChildRun RunThisExe(const std::vector<std::wstring>& args, WakeEvent::NativeHandle stop, uint32_t timeout_ms, bool below_normal) {
    ChildRun    run;
    const DWORD started = GetTickCount();
    wchar_t     exe[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) {
        run.error = "GetModuleFileNameW failed";
        return run;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE              read_end = nullptr, write_end = nullptr;
    if (!CreatePipe(&read_end, &write_end, &sa, 1 << 16)) {
        run.error = "CreatePipe failed";
        return run;
    }
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);
    // Hand the child exactly one handle, its output, not whatever else happens to be inheritable.
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<uint8_t> attr_buf(attr_size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size);
    UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &write_end, sizeof(write_end),
                              nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb         = sizeof(si);
    si.StartupInfo.dwFlags    = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = write_end;
    si.StartupInfo.hStdError  = write_end;
    si.lpAttributeList        = attrs;
    std::vector<std::wstring> all{exe};
    all.insert(all.end(), args.begin(), args.end());
    std::wstring        cmd = child_process_detail::CommandLineOf(all);
    PROCESS_INFORMATION pi{};
    const DWORD         priority = below_normal ? BELOW_NORMAL_PRIORITY_CLASS : 0;
    const BOOL created = CreateProcessW(exe, cmd.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | priority, nullptr,
                                        nullptr, &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    CloseHandle(write_end);
    if (!created) {
        CloseHandle(read_end);
        run.error = "couldn't start ombra.exe " + (args.empty() ? std::string() : NarrowUtf8(args.front()));
        return run;
    }
    // Read while the child runs: its output can pass the pipe's buffer, and a child blocked on a
    // full pipe would never exit. The read ends when the child's end closes (it exited or was
    // terminated); the output is capped, past which the rest is drained and dropped.
    std::atomic<bool> give_up{false}, read_done{false};
    std::thread reader([&] {
        while (!give_up.load()) {
            char  buf[4096];
            DWORD got = 0;
            if (!ReadFile(read_end, buf, sizeof(buf), &got, nullptr) || got == 0) break;
            if (run.output.size() < (256u << 10)) run.output.append(buf, got);
        }
        read_done = true;
    });
    HANDLE      waits[2] = {pi.hProcess, stop};
    const DWORD w        = WaitForMultipleObjects(stop ? 2 : 1, waits, FALSE, timeout_ms);
    if (w != WAIT_OBJECT_0) {
        run.stopped   = w == WAIT_OBJECT_0 + 1;
        run.timed_out = !run.stopped;
        TerminateProcess(pi.hProcess, 1);
        run.lingering = WaitForSingleObject(pi.hProcess, 5000) != WAIT_OBJECT_0;
    }
    DWORD exit_code = 0;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    run.exit_code = exit_code;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (run.lingering) {
        // A process stuck in a driver call keeps its end of the pipe open, so the read would never
        // end: cancel it rather than block the caller (a supervisor's watchdog) with it.
        give_up = true;
        while (!read_done.load()) {
            CancelSynchronousIo(reader.native_handle());
            Sleep(10);
        }
    }
    reader.join();
    CloseHandle(read_end);
    run.elapsed_ms = GetTickCount() - started;
    return run;
}

bool WaitForSuccess(WakeEvent::NativeHandle process) {
    WaitForSingleObject(process, INFINITE);
    DWORD      exit_code = 1;
    const bool ok = GetExitCodeProcess(process, &exit_code) && exit_code == 0;
    CloseHandle(process);
    return ok;
}

}  // namespace ombra
