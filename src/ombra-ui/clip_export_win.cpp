#include "ombra-ui/clip_export.h"

#include <windows.h>

#include <utility>

namespace ombra_ui {

namespace {

struct Handle {
    HANDLE h = nullptr;
    Handle() = default;
    Handle(Handle&& other) noexcept : h(std::exchange(other.h, nullptr)) {}
    Handle& operator=(Handle&&) = delete;
    ~Handle() { Close(); }
    void Close() {
        if (h) CloseHandle(std::exchange(h, nullptr));
    }
};

// File names hold no quotes, and nothing else said to the export has a space.
std::wstring CommandLine(const std::wstring& program, const std::vector<std::wstring>& args) {
    std::wstring line = L"\"" + program + L"\"";
    for (const std::wstring& arg : args)
        line += arg.find_first_of(L" \t") == std::wstring::npos ? L" " + arg : L" \"" + arg + L"\"";
    return line;
}

std::string LastError(const char* what) { return std::string(what) + " failed (" + std::to_string(GetLastError()) + ")"; }

}  // namespace

struct ClipExportControl::Impl {
    Handle cancel;  // an event: set = stop
};
ClipExportControl::ClipExportControl(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ClipExportControl::~ClipExportControl() = default;
void ClipExportControl::Stop() { SetEvent(impl_->cancel.h); }

struct ClipExportOutput::Impl {
    Handle read, process;
};
ClipExportOutput::ClipExportOutput(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ClipExportOutput::~ClipExportOutput() = default;

size_t ClipExportOutput::Read(char* to, size_t size) {
    DWORD got = 0;
    return ReadFile(impl_->read.h, to, static_cast<DWORD>(size), &got, nullptr) ? got : 0;
}

std::string ClipExportOutput::HowItEnded() {
    // Its output is closed, so it is on its way out.
    if (WaitForSingleObject(impl_->process.h, 5000) != WAIT_OBJECT_0) return "still running";
    DWORD code = 0;
    GetExitCodeProcess(impl_->process.h, &code);
    return "exit code " + std::to_string(code);
}

ClipExportStart StartClipExport(const std::wstring& program, std::vector<std::wstring> args) {
    ClipExportStart     start;
    SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
    Handle              read, write, cancel, overlay, process, thread;
    cancel.h = CreateEventW(&inheritable, TRUE, FALSE, nullptr);
    // This process, so the export can tell that the overlay closed.
    overlay.h = OpenProcess(SYNCHRONIZE, TRUE, GetCurrentProcessId());
    if (!cancel.h || !overlay.h || !CreatePipe(&read.h, &write.h, &inheritable, 0)) {
        start.error = LastError("the pipe to it");
        return start;
    }
    SetHandleInformation(read.h, HANDLE_FLAG_INHERIT, 0);
    for (const auto& [name, handle] : {std::pair{L"--cancel", cancel.h}, std::pair{L"--overlay", overlay.h}}) {
        args.push_back(name);
        args.push_back(std::to_wstring(reinterpret_cast<uintptr_t>(handle)));
    }

    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<uint8_t> attr_buf(attr_size);
    auto*  attrs     = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    HANDLE inherit[] = {write.h, cancel.h, overlay.h};
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size)) {
        start.error = LastError("InitializeProcThreadAttributeList");
        return start;
    }
    STARTUPINFOEXW si{};
    si.StartupInfo.cb         = sizeof(si);
    si.StartupInfo.dwFlags    = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = write.h;
    si.StartupInfo.hStdError  = write.h;
    si.lpAttributeList        = attrs;
    std::wstring        line  = CommandLine(program, args);
    PROCESS_INFORMATION pi{};
    if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr) ||
        !CreateProcessW(program.c_str(), line.data(), nullptr, nullptr, TRUE,
                        EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr,
                        &si.StartupInfo, &pi))
        start.error = LastError("CreateProcessW");
    DeleteProcThreadAttributeList(attrs);
    if (!start.error.empty()) return start;
    process.h = pi.hProcess;
    thread.h  = pi.hThread;
    start.control.reset(new ClipExportControl(
        std::unique_ptr<ClipExportControl::Impl>(new ClipExportControl::Impl{std::move(cancel)})));
    start.output.reset(new ClipExportOutput(
        std::unique_ptr<ClipExportOutput::Impl>(new ClipExportOutput::Impl{std::move(read), std::move(process)})));
    return start;
}

}  // namespace ombra_ui
