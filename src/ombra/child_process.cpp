#include "ombra/child_process.h"

#include "ombra/util.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace ombra {

ChildRun RunThisExe(const std::wstring& args, WakeEvent::NativeHandle stop, uint32_t timeout_ms, bool below_normal) {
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
    std::wstring        cmd   = L"\"" + std::wstring(exe) + L"\" " + args;
    PROCESS_INFORMATION pi{};
    const DWORD         priority = below_normal ? BELOW_NORMAL_PRIORITY_CLASS : 0;
    const BOOL created = CreateProcessW(exe, cmd.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | priority, nullptr,
                                        nullptr, &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    CloseHandle(write_end);
    if (!created) {
        CloseHandle(read_end);
        run.error = "couldn't start ombra.exe " + NarrowUtf8(args.substr(0, args.find(L' ')));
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

namespace {
// Serializes the child's lines, and its progress with the deadline's verdict: the watchdog decides
// and writes its last lines with no step slipping in between.
std::mutex g_child_mutex;

void WriteLineLocked(const std::string& line) {
    const std::string text = line + "\n";
    HANDLE            out  = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!out || out == INVALID_HANDLE_VALUE) {
        // Typed in a terminal: main.cpp pointed the C runtime's stdout at it, not this handle.
        std::fputs(text.c_str(), stdout);
        std::fflush(stdout);
        return;
    }
    DWORD written = 0;
    WriteFile(out, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
}

// One child process, one deadline: set by EndChildWhenStuck, moved by ChildStep and ChildProgress.
// Under g_child_mutex.
const ULONGLONG g_child_started = GetTickCount64();
ULONGLONG       g_last_progress = g_child_started;
uint32_t        g_step_frames   = 0;
}  // namespace

bool WaitForSuccess(WakeEvent::NativeHandle process) {
    WaitForSingleObject(process, INFINITE);
    DWORD      exit_code = 1;
    const bool ok = GetExitCodeProcess(process, &exit_code) && exit_code == 0;
    CloseHandle(process);
    return ok;
}

void WriteChildLine(const std::string& line) {
    std::lock_guard<std::mutex> lock(g_child_mutex);
    WriteLineLocked(line);
}

ChildStuck ChildStuckAfter(uint32_t since_start_ms, uint32_t since_progress_ms, uint32_t stall_ms, uint32_t cap_ms) {
    if (since_start_ms >= cap_ms) return ChildStuck::kCap;
    if (since_progress_ms >= stall_ms) return ChildStuck::kStall;
    return ChildStuck::kNo;
}

void EndChildWhenStuck(uint32_t stall_ms, uint32_t cap_ms, std::string line) {
    {
        std::lock_guard<std::mutex> lock(g_child_mutex);
        g_last_progress = GetTickCount64();
    }
    std::thread([stall_ms, cap_ms, line = std::move(line)] {
        for (;;) {
            Sleep(100);
            std::lock_guard<std::mutex> lock(g_child_mutex);
            const ULONGLONG  now   = GetTickCount64();  // after any progress the lock let in
            const ChildStuck stuck = ChildStuckAfter(static_cast<uint32_t>(now - g_child_started),
                                                     static_cast<uint32_t>(now - g_last_progress), stall_ms, cap_ms);
            if (stuck == ChildStuck::kNo) continue;
            WriteLineLocked(stuck == ChildStuck::kCap ? "timeout=cap" : "timeout=stall");
            WriteLineLocked(line);
            TerminateProcess(GetCurrentProcess(), 1);
        }
    }).detach();
}

void ChildStep(const std::string& name) {
    std::lock_guard<std::mutex> lock(g_child_mutex);
    g_last_progress = GetTickCount64();
    g_step_frames   = 0;
    WriteLineLocked("try=" + name);
    WriteLineLocked("step_ms=" + std::to_string(g_last_progress - g_child_started));
}

void ChildProgress() {
    std::lock_guard<std::mutex> lock(g_child_mutex);
    g_last_progress = GetTickCount64();
    WriteLineLocked("frames=" + std::to_string(++g_step_frames));
}

}  // namespace ombra
