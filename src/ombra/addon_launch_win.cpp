#include "ombra/addon_launch.h"

#include "ombra/files.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/sha256.h"
#include "ombra/util.h"

#include <windows.h>
#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>
#include <userenv.h>

#include <atomic>
#include <cwchar>
#include <cwctype>
#include <mutex>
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

// The desktop confined add-ons run on: Ombra's own, on a window station with no screen. On the
// user's desktop an AppContainer can copy the whole screen (GDI), which neither its missing
// capabilities nor the job's UI limits stop; and from a second desktop on the user's own window
// station it can switch back.
//
// Confined add-ons share it, and each is let in by its own SID when it starts. They see each other's
// windows there, but Windows delivers no message from one container's process to another's window.
struct HiddenDesktop {
    std::mutex   mutex;
    bool         tried   = false;    // tried once only: a retry would switch stations under running threads
    HDESK        desktop = nullptr;  // once made; it and its station stay open for the process's life
    std::wstring path;               // "station\desktop"
};
HiddenDesktop& TheHiddenDesktop() {
    static HiddenDesktop d;
    return d;
}

// Adds `access` for `sid` to the DACL of a window station or desktop; 0 takes away what it had.
bool LetIn(HANDLE object, PSID sid, ACCESS_MASK access) {
    PACL                 dacl = nullptr, updated = nullptr;
    PSECURITY_DESCRIPTOR sd   = nullptr;
    DWORD rc = GetSecurityInfo(object, SE_WINDOW_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr,
                               &sd);
    if (rc == ERROR_SUCCESS && dacl) {  // no DACL: everyone is let in already
        EXPLICIT_ACCESSW grant{};
        grant.grfAccessPermissions = access;
        grant.grfAccessMode        = access ? GRANT_ACCESS : REVOKE_ACCESS;
        grant.grfInheritance       = NO_INHERITANCE;
        grant.Trustee.TrusteeForm  = TRUSTEE_IS_SID;
        grant.Trustee.TrusteeType  = TRUSTEE_IS_WELL_KNOWN_GROUP;
        grant.Trustee.ptstrName    = static_cast<LPWSTR>(sid);
        rc = SetEntriesInAclW(1, &grant, dacl, &updated);
        if (rc == ERROR_SUCCESS)
            rc = SetSecurityInfo(object, SE_WINDOW_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, updated,
                                 nullptr);
    }
    if (updated) LocalFree(updated);
    if (sd) LocalFree(sd);
    if (rc != ERROR_SUCCESS) Log::Warn("addons: changing who may use the add-ons' desktop failed (%lu)", rc);
    SetLastError(rc);
    return rc == ERROR_SUCCESS;
}

// Lets every AppContainer attach to `station`; which of them get onto the desktop there is the
// desktop's to say. Windows keeps one unnamed station per logon session, so another program may have
// made it: its DACL is added to, never replaced.
bool LetContainersIn(HWINSTA station) {
    PSID containers = nullptr;  // ALL APPLICATION PACKAGES
    if (!ConvertStringSidToSidW(L"S-1-15-2-1", &containers)) return false;
    const bool ok = LetIn(station, containers,
                          WINSTA_ENUMDESKTOPS | WINSTA_READATTRIBUTES | WINSTA_ACCESSGLOBALATOMS | READ_CONTROL);
    LocalFree(containers);
    return ok;
}

// The hidden desktop's path, making it the first time; empty when that failed. `hidden.mutex` is held.
std::wstring HiddenDesktopPath(HiddenDesktop& hidden) {
    if (hidden.tried) return hidden.path;
    hidden.tried = true;
    const HWINSTA home    = GetProcessWindowStation();
    const HWINSTA station = CreateWindowStationW(nullptr, 0, WINSTA_ALL_ACCESS | READ_CONTROL | WRITE_DAC, nullptr);
    if (!station) {
        Log::Warn("addons: CreateWindowStationW failed (%lu)", GetLastError());
        return {};
    }
    wchar_t station_name[128] = L"";
    DWORD   needed            = 0;
    // No add-on is let in yet (HiddenDesktopFor does that); the low label lets their threads attach.
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!GetUserObjectInformationW(station, UOI_NAME, station_name, sizeof(station_name), &needed) ||
        !LetContainersIn(station) ||
        !ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GA;;;OW)(A;;GA;;;SY)S:(ML;;NW;;;LW)",
                                                              SDDL_REVISION_1, &sd, nullptr)) {
        Log::Warn("addons: preparing the add-ons' window station failed (%lu)", GetLastError());
        CloseWindowStation(station);
        return {};
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    const std::wstring  name    = L"OmbraAddons-" + std::to_wstring(GetCurrentProcessId());
    HDESK               desktop = nullptr;
    DWORD               failure = ERROR_SUCCESS;
    // CreateDesktopW makes it on the process's current station, so that is switched for the moment.
    if (SetProcessWindowStation(station)) {
        desktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, &sa);
        failure = desktop ? ERROR_SUCCESS : GetLastError();
        if (!SetProcessWindowStation(home))
            Log::Error("addons: going back to the user's window station failed (%lu)", GetLastError());
    } else {
        failure = GetLastError();
    }
    LocalFree(sd);
    if (!desktop) {
        Log::Warn("addons: making the add-ons' desktop failed (%lu)", failure);
        CloseWindowStation(station);
        return {};
    }
    hidden.desktop = desktop;
    hidden.path    = std::wstring(station_name) + L"\\" + name;
    return hidden.path;
}

// The hidden desktop's path, with the container `sid` let onto it; empty when either failed.
std::wstring HiddenDesktopFor(PSID sid) {
    // It may use the desktop, but not hook or switch it, or change who may.
    constexpr ACCESS_MASK kUse = DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_ENUMERATE |
                                 DESKTOP_CREATEWINDOW | DESKTOP_CREATEMENU | READ_CONTROL;
    HiddenDesktop&              hidden = TheHiddenDesktop();
    std::lock_guard<std::mutex> lock(hidden.mutex);
    const std::wstring          path = HiddenDesktopPath(hidden);
    return !path.empty() && LetIn(hidden.desktop, sid, kUse) ? path : std::wstring();
}

// Keeps the container `sid` off the hidden desktop: an update may have moved its add-on to the user's.
bool KeepOffHiddenDesktop(PSID sid) {
    HiddenDesktop&              hidden = TheHiddenDesktop();
    std::lock_guard<std::mutex> lock(hidden.mutex);
    return !hidden.desktop || LetIn(hidden.desktop, sid, 0);
}

// The environment a confined add-on starts with: what Windows and the C runtime look for, nothing
// else the user keeps in theirs (tokens, keys).
std::wstring ConfinedEnvironment() {
    // Sorted, as a block must be; PATH is Windows' own folders.
    static constexpr const wchar_t* kNames[] = {
        L"ALLUSERSPROFILE", L"APPDATA", L"CommonProgramFiles", L"CommonProgramFiles(x86)", L"CommonProgramW6432",
        L"ComSpec", L"LOCALAPPDATA", L"NUMBER_OF_PROCESSORS", L"OS", L"PATH", L"PROCESSOR_ARCHITECTURE",
        L"PROCESSOR_IDENTIFIER", L"PROCESSOR_LEVEL", L"PROCESSOR_REVISION", L"ProgramData", L"ProgramFiles",
        L"ProgramFiles(x86)", L"ProgramW6432", L"PUBLIC", L"SystemDrive", L"SystemRoot", L"TEMP", L"TMP",
        L"USERPROFILE", L"windir"};
    const auto value_of = [](const wchar_t* name) {
        std::wstring value(GetEnvironmentVariableW(name, nullptr, 0), L'\0');
        if (!value.empty())
            value.resize(GetEnvironmentVariableW(name, value.data(), static_cast<DWORD>(value.size())));
        return value;
    };
    const std::wstring root = value_of(L"SystemRoot");
    std::wstring       block;
    for (const wchar_t* name : kNames) {
        const std::wstring value =
            std::wcscmp(name, L"PATH") == 0 ? root + L"\\System32;" + root : value_of(name);
        if (!value.empty()) block += std::wstring(name) + L"=" + value + L'\0';
    }
    block += L'\0';
    return block;
}

// The SID of a capability by its name in an app package's manifest, into SECURITY_MAX_SID_SIZE bytes.
bool CapabilitySid(const wchar_t* name, BYTE* to) {
    // In no import library of the desktop SDK.
    static const auto derive = reinterpret_cast<BOOL(WINAPI*)(LPCWSTR, PSID**, DWORD*, PSID**, DWORD*)>(
        GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "DeriveCapabilitySidsFromName"));
    PSID *groups = nullptr, *sids = nullptr;
    DWORD group_count = 0, count = 0;
    if (!derive || !derive(name, &groups, &group_count, &sids, &count)) return false;
    const bool ok = count > 0 && CopySid(SECURITY_MAX_SID_SIZE, to, sids[0]);
    for (DWORD i = 0; i < group_count; ++i) LocalFree(groups[i]);
    for (DWORD i = 0; i < count; ++i) LocalFree(sids[i]);
    LocalFree(groups);
    LocalFree(sids);
    return ok;
}

}  // namespace

bool PrepareAddonDesktop() {
    HiddenDesktop&              hidden = TheHiddenDesktop();
    std::lock_guard<std::mutex> lock(hidden.mutex);
    return !HiddenDesktopPath(hidden).empty();
}

bool MakeAddonConnection(HANDLE& server, HANDLE& client, std::string& error) {
    Handle s, c;
    if (!MakeConnection(s, c, error)) return false;
    server = s.release();
    client = c.release();
    return true;
}

bool AddonInbox::Open(const AddonProcess& process) {
    if (DuplicateHandle(GetCurrentProcess(), process.process(), GetCurrentProcess(), &process_, PROCESS_DUP_HANDLE, FALSE, 0))
        return true;
    Log::Warn("addons: couldn't open process %u to hand it files (%lu)", process.pid(), GetLastError());
    process_ = nullptr;
    return false;
}

void AddonInbox::Close() {
    if (process_) CloseHandle(std::exchange(process_, nullptr));
}

HANDLE OpenToGive(const std::wstring& path) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file != INVALID_HANDLE_VALUE) return file;
    Log::Warn("addons: couldn't open %ls to hand it over (%lu)", path.c_str(), GetLastError());
    return nullptr;
}

uint64_t AddonInbox::Give(HANDLE local, bool read_only) const {
    HANDLE remote = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), local, process_, &remote, read_only ? FILE_GENERIC_READ : 0, FALSE,
                         DUPLICATE_CLOSE_SOURCE | (read_only ? 0 : DUPLICATE_SAME_ACCESS))) {
        Log::Warn("addons: couldn't hand a file over (%lu)", GetLastError());
        return 0;
    }
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(remote));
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

void AddonProcess::Terminate(uint32_t exit_code) const {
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

bool CanLaunchAddons(std::string&) { return true; }

bool AddonNeedsFolderCopy(const InstalledAddon& addon) {
    const AddonManifest& m = addon.manifest;
    if (m.access != AddonAccess::kConfined) return false;
    if (!KeepsPermissions(addon.dir)) return true;
    LocalSid    sid;
    std::string ignored;
    return ContainerSid(m.id, m.name, sid, ignored) && !GrantFolder(addon.dir, sid.sid, ignored);
}

std::optional<AddonProcess> LaunchAddon(const InstalledAddon& addon, const std::string& entry_sha256,
                                        std::string& error, bool* changed) {
    const AddonManifest& m = addon.manifest;
    const bool confined   = m.access == AddonAccess::kConfined;

    // Hashed through a handle that shares read only and stays open until the process exists, so
    // the file that starts is the one hashed (the image section opens under that sharing). The
    // DLLs beside it aren't covered: approval is keyed by the entry alone.
    Handle entry;
    if (!entry_sha256.empty()) {
        entry.reset(CreateFileW(addon.entry_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        DWORD             read_error = entry.h ? ERROR_SUCCESS : GetLastError();
        const std::string sha256     = entry.h ? Sha256OfFile(DiskFile(entry.h)) : std::string();
        if (entry.h && sha256.empty()) read_error = GetLastError();
        if (sha256.empty()) {  // held open by another program, say: not a changed one
            error = "couldn't start the add-on";
            Log::Warn("addons: %s: reading %ls failed (%lu)", m.id.c_str(), addon.entry_path.c_str(), read_error);
            return std::nullopt;
        }
        if (sha256 != entry_sha256) {
            error = "the add-on changed since it was allowed";
            if (changed) *changed = true;
            Log::Warn("addons: %s: the entry %ls isn't the one approved", m.id.c_str(), addon.entry_path.c_str());
            return std::nullopt;
        }
    }

    LocalSid sid;
    if (confined && (!ContainerSid(m.id, m.name, sid, error) || !GrantFolder(addon.dir, sid.sid, error))) {
        Log::Warn("addons: %s not started: %s", m.id.c_str(), error.c_str());
        return std::nullopt;
    }

    // Off the user's desktop unless it may show windows there, and never on it for want of the other.
    std::wstring desktop, environment;
    if (confined) {
        environment = ConfinedEnvironment();
        if (HasScope(m.scopes, AddonScope::kWindow) ? !KeepOffHiddenDesktop(sid.sid)
                                                    : (desktop = HiddenDesktopFor(sid.sid)).empty()) {
            error = "couldn't create the add-on's sandbox";
            return std::nullopt;
        }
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
    BYTE               capability_sids[2][SECURITY_MAX_SID_SIZE];
    SID_AND_ATTRIBUTES capabilities[2]{};
    if (confined) {
        for (const auto& [scope, name] : {std::pair{AddonScope::kInternet, L"internetClient"}, std::pair{AddonScope::kMedia, L"globalMediaControl"}}) {
            if (!HasScope(m.scopes, scope)) continue;
            BYTE* const to = capability_sids[caps.CapabilityCount];
            if (!CapabilitySid(name, to)) {
                error = "couldn't create the add-on's sandbox";
                Log::Warn("addons: the SID of capability %ls failed (%lu)", name, GetLastError());
                return std::nullopt;
            }
            capabilities[caps.CapabilityCount++] = {to, SE_GROUP_ENABLED};
        }
        if (caps.CapabilityCount) caps.Capabilities = capabilities;  // with none, an array fails the launch
    }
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
    if (!desktop.empty()) si.StartupInfo.lpDesktop = desktop.data();

    std::wstring cmd = L"\"" + addon.entry_path + L"\" --ombra-pipe=" +
                       std::to_wstring(reinterpret_cast<uintptr_t>(client.h));
    PROCESS_INFORMATION pi{};
    const BOOL created =
        CreateProcessW(addon.entry_path.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                       CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | BELOW_NORMAL_PRIORITY_CLASS |
                           CREATE_UNICODE_ENVIRONMENT,
                       confined ? environment.data() : nullptr, addon.dir.c_str(), &si.StartupInfo, &pi);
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
