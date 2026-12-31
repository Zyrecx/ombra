#include "ombra/diagnostics.h"
#include "ombra/diagnostics_system.h"
#include "ombra/util.h"

#include <windows.h>
#include <dxgi.h>
#include <lmcons.h>
#include <shlobj.h>

#include <algorithm>
#include <cstdio>

namespace ombra {

namespace {

std::wstring EnvOr(const wchar_t* name) {
    wchar_t buf[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(name, buf, MAX_PATH);
    return n > 0 && n < MAX_PATH ? std::wstring(buf, n) : std::wstring();
}

std::string OsBuild() {
    wchar_t build[32] = L"?";
    DWORD   size      = sizeof(build);
    RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"CurrentBuildNumber",
                 RRF_RT_REG_SZ, nullptr, build, &size);
    DWORD ubr = 0, ubr_size = sizeof(ubr);
    RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"UBR", RRF_RT_REG_DWORD,
                 nullptr, &ubr, &ubr_size);
    return NarrowUtf8(build) + "." + std::to_string(ubr);
}

}  // namespace

std::string ReadWhileWritten(const std::wstring& path) {
    // Share everything: the engine holds today's log open for append and may prune it.
    const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    std::string data(static_cast<size_t>(std::min<LONGLONG>(size.QuadPart, 256ll * 1024 * 1024)), '\0');
    DWORD       got = 0;
    if (!data.empty() && !ReadFile(f, data.data(), static_cast<DWORD>(data.size()), &got, nullptr)) got = 0;
    CloseHandle(f);
    data.resize(got);
    return data;
}

std::wstring DownloadsFolder() {
    std::wstring dir;
    PWSTR        downloads = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, KF_FLAG_CREATE, nullptr, &downloads))) dir = downloads;
    CoTaskMemFree(downloads);
    return dir;
}

std::tm LocalTimeNow() {
    const std::time_t now = std::time(nullptr);
    std::tm           t{};
    localtime_s(&t, &now);
    return t;
}

ScrubContext MachineScrubContext() {
    ScrubContext ctx;
    wchar_t      user[UNLEN + 1];
    DWORD        n = UNLEN + 1;
    if (GetUserNameW(user, &n)) ctx.names.push_back({NarrowUtf8(user), "<user>"});
    const std::wstring profile = EnvOr(L"USERPROFILE");
    const size_t       slash   = profile.find_last_of(L"\\/");
    if (slash != std::wstring::npos) ctx.names.push_back({NarrowUtf8(profile.substr(slash + 1)), "<user>"});
    wchar_t computer[MAX_COMPUTERNAME_LENGTH + 1];
    n = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameW(computer, &n)) ctx.names.push_back({NarrowUtf8(computer), "<computer>"});
    return ctx;
}

std::string MachineInfo() {
    std::string s = "Windows build " + OsBuild() + "\n";
    IDXGIFactory1* factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        IDXGIAdapter1* adapter = nullptr;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 d{};
            adapter->GetDesc1(&d);
            LARGE_INTEGER umd{};
            char          driver[48] = "?";
            if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd)))
                std::snprintf(driver, sizeof(driver), "%u.%u.%u.%u", HIWORD(umd.HighPart), LOWORD(umd.HighPart),
                              HIWORD(umd.LowPart), LOWORD(umd.LowPart));
            char line[400];
            std::snprintf(line, sizeof(line), "GPU %u: %s  vendor 0x%04X  driver %s  %llu MB\n", i,
                          NarrowUtf8(d.Description).c_str(), d.VendorId, driver,
                          static_cast<unsigned long long>(d.DedicatedVideoMemory / (1024 * 1024)));
            s += line;
            adapter->Release();
        }
        factory->Release();
    }
    return s;
}

}  // namespace ombra
