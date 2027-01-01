#include "ombra/frame_pass_export.h"

#include "ombra/addon_launch.h"
#include "ombra/log.h"

#include <windows.h>

#include <utility>
#include <vector>

namespace ombra {

std::shared_ptr<FramePassExport> FramePassExport::Start(const Ask& ask, HANDLE writer, HANDLE addon,
                                                        uint64_t& connection, std::string& error) {
    // Handles the export inherits, and the ones that stay here; all closed on the way out.
    struct Owned {
        HANDLE h = nullptr;
        ~Owned() { if (h) CloseHandle(h); }
    } writer_own{writer}, writer_inherit, pipe_addon, pipe_export, pipe_export_inherit, addon_inherit, job;
    const auto fail = [&](const char* message) {
        error = message;
        return nullptr;
    };
    constexpr char kSetup[] = "the frame pass couldn't be set up";
    if (!DuplicateHandle(GetCurrentProcess(), writer, GetCurrentProcess(), &writer_inherit.h, 0, TRUE,
                         DUPLICATE_SAME_ACCESS) ||
        !DuplicateHandle(GetCurrentProcess(), addon, GetCurrentProcess(), &addon_inherit.h, 0, TRUE,
                         DUPLICATE_SAME_ACCESS) ||
        // The export's end is the overlapped one: it waits for the add-on's answers with a deadline.
        !MakeAddonConnection(pipe_export.h, pipe_addon.h, error) ||
        !DuplicateHandle(GetCurrentProcess(), pipe_export.h, GetCurrentProcess(), &pipe_export_inherit.h, 0, TRUE,
                         DUPLICATE_SAME_ACCESS)) {
        Log::Warn("addons: %s: frame pass handles failed (%lu)", ask.id.c_str(), GetLastError());
        return fail(kSetup);
    }

    job.h = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job.h || !SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        return fail(kSetup);
    HANDLE inherited[] = {writer_inherit.h, addon_inherit.h, pipe_export_inherit.h};
    SIZE_T attr_size   = 0;
    InitializeProcThreadAttributeList(nullptr, 2, 0, &attr_size);
    std::vector<uint8_t> attr_buf(attr_size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (!InitializeProcThreadAttributeList(attrs, 2, 0, &attr_size)) return fail(kSetup);
    const bool attrs_set =
        UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr,
                                  nullptr) &&
        UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job.h, sizeof(job.h), nullptr, nullptr);
    const auto   number = [](HANDLE h) { return std::to_wstring(reinterpret_cast<uintptr_t>(h)); };
    std::wstring cmd    = L"\"" + ask.exe + L"\" export \"" + ask.clip + L"\" \"" + ask.out + L"\" 0 " +
                       std::to_wstring(ask.end_s) + L" --frame-pass " + number(pipe_export_inherit.h) +
                       L" --frame-addon " + number(addon_inherit.h) + L" --frame-fps " + std::to_wstring(ask.fps) +
                       L" --output " + number(writer_inherit.h);
    if (ask.patient) cmd += L" --frame-patient";
    STARTUPINFOEXW si{};
    si.StartupInfo.cb  = sizeof(si);
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    const BOOL created = attrs_set && CreateProcessW(ask.exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                                     CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT |
                                                         BELOW_NORMAL_PRIORITY_CLASS,
                                                     nullptr, nullptr, &si.StartupInfo, &pi);
    const DWORD spawn_error = GetLastError();
    DeleteProcThreadAttributeList(attrs);
    if (!created) {
        Log::Warn("addons: %s: starting the frame pass (%ls) failed (%lu)", ask.id.c_str(), ask.exe.c_str(), spawn_error);
        return fail("the frame pass couldn't start");
    }
    CloseHandle(pi.hThread);
    std::shared_ptr<FramePassExport> started(new FramePassExport(pi.hProcess, std::exchange(job.h, nullptr)));
    connection = GiveToAddon(std::exchange(pipe_addon.h, nullptr), addon, /*read_only=*/false);
    if (!connection) {
        started->Kill();
        return fail("the frame pass couldn't be handed over");
    }
    Log::Info("addons: %s started a frame pass at %u fps (export pid %lu)", ask.id.c_str(), ask.fps, pi.dwProcessId);
    return started;
}

FramePassExport::~FramePassExport() {
    CloseHandle(job_);
    CloseHandle(process_);
}

bool FramePassExport::Wait(uint32_t timeout_ms) const { return WaitForSingleObject(process_, timeout_ms) == WAIT_OBJECT_0; }

uint32_t FramePassExport::ExitCode() const {
    DWORD code = 1;
    GetExitCodeProcess(process_, &code);
    return code;
}

void FramePassExport::Kill() {
    TerminateJobObject(job_, ERROR_PROCESS_ABORTED);
    WaitForSingleObject(process_, 5000);
}

}  // namespace ombra
