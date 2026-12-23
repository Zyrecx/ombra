#include "ombra/addon_launch.h"

#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/update.h"
#include "ombra/util.h"

#include <windows.h>
#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>
#include <userenv.h>

#include <atomic>
#include <cwctype>
#include <utility>
#include <vector>

namespace ombra {

namespace {

constexpr wchar_t kContainerPrefix[] = L"Ombra.Addon.";
constexpr DWORD   kPipeBufferBytes   = 64 * 1024;

// FNV-1a over the instance's pipe name, which already differs per OMBRA_HOME folder.
uint32_t InstanceTag() {
    uint32_t h = 2166136261u;
    for (wchar_t c : Instance().pipe_name) {
        const uint16_t u = static_cast<uint16_t>(std::towlower(c));
        h = (h ^ (u & 0xFF)) * 16777619u;
        h = (h ^ (u >> 8)) * 16777619u;
    }
    return h;
}

struct LocalSid {
    PSID sid = nullptr;
    ~LocalSid() { if (sid) FreeSid(sid); }
};

// The container's SID, creating its profile the first time.
bool ContainerSid(const std::string& id, const std::string& display_name, LocalSid& out, std::string& error) {
    const std::wstring name    = AddonContainerName(id);
    const std::wstring display = WideFromUtf8(display_name);
    HRESULT hr = CreateAppContainerProfile(name.c_str(), display.c_str(), display.c_str(), nullptr, 0, &out.sid);
    if (hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS))
        hr = DeriveAppContainerSidFromAppContainerName(name.c_str(), &out.sid);
    if (FAILED(hr)) {
        Log::Warn("addons: %s: no AppContainer profile %ls (hr=0x%08lx)", id.c_str(), name.c_str(),
                  static_cast<unsigned long>(hr));
        error = "couldn't create the add-on's sandbox";
        return false;
    }
    return true;
}

// True when `dacl` already has an allow ACE for `sid` that carries `mask` and is inherited by
// files and folders below: the grant was made before, and rewriting the folder's ACL (which
// walks every file under it) is skipped.
bool DaclAlreadyGrants(PACL dacl, PSID sid, ACCESS_MASK mask) {
    if (!dacl) return false;
    for (DWORD i = 0; i < dacl->AceCount; ++i) {
        void* raw = nullptr;
        if (!GetAce(dacl, i, &raw)) continue;
        const auto* header = static_cast<const ACE_HEADER*>(raw);
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) continue;
        const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(raw);
        const BYTE inherit = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE;
        if ((header->AceFlags & inherit) == inherit && (ace->Mask & mask) == mask &&
            EqualSid(const_cast<DWORD*>(&ace->SidStart), sid))
            return true;
    }
    return false;
}

// False when the drive `dir` is on keeps no permissions (exFAT, FAT32); true when that can't be told.
bool KeepsPermissions(const std::wstring& dir) {
    std::vector<wchar_t> volume(dir.size() + MAX_PATH);
    DWORD                flags = 0;
    if (!GetVolumePathNameW(dir.c_str(), volume.data(), static_cast<DWORD>(volume.size())) ||
        !GetVolumeInformationW(volume.data(), nullptr, 0, nullptr, nullptr, &flags, nullptr, 0))
        return true;
    return (flags & FILE_PERSISTENT_ACLS) != 0;
}

// Lets the container read and run what is in the add-on's folder (its DLLs, tools). Without it
// the exe starts but a DLL beside it fails to load.
bool GrantFolder(const std::wstring& dir, PSID sid, std::string& error) {
    PACL                 dacl = nullptr;
    PSECURITY_DESCRIPTOR sd   = nullptr;
    DWORD rc = GetNamedSecurityInfoW(dir.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                     &dacl, nullptr, &sd);
    if (rc != ERROR_SUCCESS) {
        error = "couldn't read the add-on folder's permissions";
        Log::Info("addons: GetNamedSecurityInfoW(%ls) failed (%lu)", dir.c_str(), rc);
        return false;
    }
    constexpr ACCESS_MASK kReadExecute = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
    if (DaclAlreadyGrants(dacl, sid, kReadExecute)) {
        LocalFree(sd);
        return true;
    }
    EXPLICIT_ACCESSW grant{};
    grant.grfAccessPermissions = kReadExecute;
    grant.grfAccessMode        = GRANT_ACCESS;
    grant.grfInheritance       = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
    grant.Trustee.TrusteeForm  = TRUSTEE_IS_SID;
    grant.Trustee.TrusteeType  = TRUSTEE_IS_WELL_KNOWN_GROUP;
    grant.Trustee.ptstrName    = static_cast<LPWSTR>(sid);
    PACL updated = nullptr;
    rc = SetEntriesInAclW(1, &grant, dacl, &updated);
    LocalFree(sd);
    if (rc == ERROR_SUCCESS)
        rc = SetNamedSecurityInfoW(const_cast<LPWSTR>(dir.c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                   nullptr, nullptr, updated, nullptr);
    if (updated) LocalFree(updated);
    if (rc != ERROR_SUCCESS) {
        error = "couldn't let the add-on's sandbox read its own folder";
        Log::Info("addons: granting %ls to its container failed (%lu)", dir.c_str(), rc);
        return false;
    }
    return true;
}

struct Handle {
    HANDLE h = nullptr;
    Handle() = default;
    explicit Handle(HANDLE v) { reset(v); }
    ~Handle() { reset(nullptr); }
    Handle(const Handle&)            = delete;
    Handle& operator=(const Handle&) = delete;
    void reset(HANDLE v) {
        if (h) CloseHandle(h);
        h = v == INVALID_HANDLE_VALUE ? nullptr : v;
    }
    HANDLE release() { return std::exchange(h, nullptr); }
};

// A connected pipe pair nobody else can reach: a fresh random name, one instance, owner-only, and
// the client end opened here. `server` is overlapped for PipeServer; `client` is synchronous and
// inheritable, for the child.
bool MakeConnection(Handle& server, Handle& client, std::string& error) {
    static std::atomic<uint32_t> sequence{0};
    uint64_t random = 0;
    if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&random), sizeof(random),
                                        BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
        error = "couldn't name the add-on's connection";
        return false;
    }
    wchar_t name[96];
    swprintf_s(name, L"\\\\.\\pipe\\OmbraAddon-%lu-%u-%016llx", GetCurrentProcessId(), sequence.fetch_add(1),
               static_cast<unsigned long long>(random));

    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GA;;;OW)(A;;GA;;;SY)", SDDL_REVISION_1, &sd,
                                                              nullptr)) {
        error = "couldn't secure the add-on's connection";
        return false;
    }
    SECURITY_ATTRIBUTES no_inherit{sizeof(no_inherit), sd, FALSE};
    server.reset(CreateNamedPipeW(
        name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, kPipeBufferBytes,
        kPipeBufferBytes, 0, &no_inherit));
    LocalFree(sd);
    if (!server.h) {
        error = "couldn't open the add-on's connection";
        Log::Warn("addons: CreateNamedPipeW failed (%lu)", GetLastError());
        return false;
    }
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    client.reset(CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, &inherit, OPEN_EXISTING,
                                SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr));
    if (!client.h) {
        error = "couldn't open the add-on's connection";
        Log::Warn("addons: opening the add-on pipe failed (%lu)", GetLastError());
        return false;
    }
    // The client is already there: ConnectNamedPipe on an overlapped handle reports it as
    // ERROR_PIPE_CONNECTED without waiting.
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    const BOOL connected = ConnectNamedPipe(server.h, &ov);
    const DWORD err      = GetLastError();
    CloseHandle(ov.hEvent);
    if (!connected && err != ERROR_PIPE_CONNECTED) {
        error = "couldn't open the add-on's connection";
        Log::Warn("addons: ConnectNamedPipe on the add-on pipe failed (%lu)", err);
        return false;
    }
    return true;
}

}  // namespace

bool MakeAddonConnection(HANDLE& server, HANDLE& client, std::string& error) {
    Handle s, c;
    if (!MakeConnection(s, c, error)) return false;
    server = s.release();
    client = c.release();
    return true;
}

AddonProcess& AddonProcess::operator=(AddonProcess&& o) noexcept {
    if (this != &o) {
        Close();
        process_ = std::exchange(o.process_, nullptr);
        pid_     = std::exchange(o.pid_, 0);
        job_     = std::exchange(o.job_, nullptr);
        pipe_    = std::exchange(o.pipe_, nullptr);
    }
    return *this;
}

HANDLE AddonProcess::TakePipe() { return std::exchange(pipe_, nullptr); }

void AddonProcess::Terminate(UINT exit_code) const {
    if (job_) TerminateJobObject(job_, exit_code);
}

void AddonProcess::Close() {
    if (job_) {
        TerminateJobObject(job_, ERROR_PROCESS_ABORTED);
        CloseHandle(std::exchange(job_, nullptr));
    }
    if (pipe_) CloseHandle(std::exchange(pipe_, nullptr));
    if (process_) CloseHandle(std::exchange(process_, nullptr));
    pid_ = 0;
}

std::wstring AddonContainerName(const std::string& id) {
    std::wstring name = kContainerPrefix + WideFromUtf8(id);
    if (Instance().isolated) {
        wchar_t tag[16];
        swprintf_s(tag, L".%08x", InstanceTag());
        name += tag;
    }
    return name;
}

bool AddonNeedsFolderCopy(const InstalledAddon& addon) {
    const AddonManifest& m = addon.manifest;
    if (m.access != AddonAccess::kConfined) return false;
    if (!KeepsPermissions(addon.dir)) return true;
    LocalSid    sid;
    std::string ignored;
    return ContainerSid(m.id, m.name, sid, ignored) && !GrantFolder(addon.dir, sid.sid, ignored);
}

std::optional<AddonProcess> LaunchAddon(const InstalledAddon& addon, const std::string& entry_sha256,
                                        std::string& error) {
    const AddonManifest& m = addon.manifest;
    const bool confined    = m.access == AddonAccess::kConfined;

    // Hashed through a handle that shares read only and stays open until the process exists, so
    // the file that starts is the one hashed (the image section opens under that sharing). The
    // DLLs beside it aren't covered: approval is keyed by the entry alone.
    Handle entry;
    if (!entry_sha256.empty()) {
        entry.reset(CreateFileW(addon.entry_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (!entry.h || Sha256OfFile(entry.h) != entry_sha256) {
            error = "the add-on changed since it was allowed";
            Log::Warn("addons: %s: the entry %ls isn't the one approved", m.id.c_str(), addon.entry_path.c_str());
            return std::nullopt;
        }
    }

    LocalSid sid;
    if (confined && (!ContainerSid(m.id, m.name, sid, error) || !GrantFolder(addon.dir, sid.sid, error))) {
        Log::Warn("addons: %s not started: %s", m.id.c_str(), error.c_str());
        return std::nullopt;
    }

    Handle server, client;
    if (!MakeConnection(server, client, error)) return std::nullopt;

    Handle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    if (!job.h || !SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        error = "couldn't set up the add-on's process";
        Log::Warn("addons: job object setup failed (%lu)", GetLastError());
        return std::nullopt;
    }

    // Exactly one inherited handle (the connection), the job from the first instruction on, and
    // the container's identity when confined.
    SECURITY_CAPABILITIES caps{};
    caps.AppContainerSid = sid.sid;
    const DWORD attr_count = confined ? 3 : 2;
    SIZE_T      attr_size  = 0;
    InitializeProcThreadAttributeList(nullptr, attr_count, 0, &attr_size);
    std::vector<uint8_t> attr_buf(attr_size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (!InitializeProcThreadAttributeList(attrs, attr_count, 0, &attr_size) ||
        !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &client.h, sizeof(client.h), nullptr,
                                   nullptr) ||
        !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job.h, sizeof(job.h), nullptr,
                                   nullptr) ||
        (confined && !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &caps,
                                                sizeof(caps), nullptr, nullptr))) {
        error = "couldn't set up the add-on's process";
        Log::Warn("addons: process attributes failed (%lu)", GetLastError());
        return std::nullopt;
    }

    STARTUPINFOEXW si{};
    si.StartupInfo.cb          = sizeof(si);
    // A window it opens later starts without taking focus; no busy cursor meanwhile.
    si.StartupInfo.dwFlags     = STARTF_USESHOWWINDOW | STARTF_FORCEOFFFEEDBACK;
    si.StartupInfo.wShowWindow = SW_SHOWNOACTIVATE;
    si.lpAttributeList         = attrs;

    std::wstring cmd = L"\"" + addon.entry_path + L"\" --ombra-pipe=" +
                       std::to_wstring(reinterpret_cast<uintptr_t>(client.h));
    PROCESS_INFORMATION pi{};
    const BOOL created =
        CreateProcessW(addon.entry_path.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                       CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | BELOW_NORMAL_PRIORITY_CLASS,
                       nullptr, addon.dir.c_str(), &si.StartupInfo, &pi);
    const DWORD spawn_error = GetLastError();
    DeleteProcThreadAttributeList(attrs);
    if (!created) {
        error = "couldn't start the add-on";
        Log::Warn("addons: %s: CreateProcessW(%ls) failed (%lu)", m.id.c_str(), addon.entry_path.c_str(),
                  spawn_error);
        return std::nullopt;
    }
    CloseHandle(pi.hThread);
    Log::Info("addons: started %s %s (pid %lu, %s)", m.id.c_str(), AddonVersionText(m.version).c_str(),
              pi.dwProcessId, confined ? "confined" : "full access");
    // `client` closes here: the child holds its own copy, so the server sees a broken pipe when the
    // child exits.
    return AddonProcess(pi.hProcess, pi.dwProcessId, job.release(), server.release());
}

bool DeleteAddonContainer(const std::string& id) {
    const HRESULT hr = DeleteAppContainerProfile(AddonContainerName(id).c_str());
    return SUCCEEDED(hr) || hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) ||
           hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
}

}  // namespace ombra
