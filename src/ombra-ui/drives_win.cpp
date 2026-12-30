#include "ombra-ui/drives.h"

#include "ombra/brand.h"

#include <windows.h>
#include <winioctl.h>

namespace ombra_ui {

// Needs no admin rights: a zero-access handle may ask this.
static std::optional<bool> IsSpinning(wchar_t letter) {
    const wchar_t path[] = {L'\\', L'\\', L'.', L'\\', letter, L':', 0};
    HANDLE h = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    STORAGE_PROPERTY_QUERY query{};
    query.PropertyId = StorageDeviceSeekPenaltyProperty;
    query.QueryType = PropertyStandardQuery;
    DEVICE_SEEK_PENALTY_DESCRIPTOR seek{};
    DWORD got = 0;
    const BOOL ok = DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &seek, sizeof(seek), &got, nullptr);
    CloseHandle(h);
    if (!ok) return std::nullopt;
    return seek.IncursSeekPenalty != 0;
}

DriveList ListDrives() {
    DriveList   list;
    const DWORD mask = GetLogicalDrives();
    for (wchar_t c = L'C'; c <= L'Z'; ++c) {
        if (!(mask & (1u << (c - L'A')))) continue;
        const std::wstring root = std::wstring(1, c) + L":\\";
        if (GetDriveTypeW(root.c_str()) != DRIVE_FIXED) continue;
        ULARGE_INTEGER avail{};
        if (!GetDiskFreeSpaceExW(root.c_str(), &avail, nullptr, nullptr)) {
            list.more = true;  // locked by BitLocker, or not formatted
            continue;
        }
        // In a folder at its root, which the engine creates.
        list.drives.push_back({root + L"" OMBRA_PRODUCT_NAME L"\\ring.dat", avail.QuadPart, IsSpinning(c)});
    }
    return list;
}

std::wstring DriveName(const std::wstring& folder) {
    wchar_t volume[MAX_PATH];
    if (!GetVolumePathNameW(folder.c_str(), volume, MAX_PATH)) return L"";
    std::wstring name = volume;
    while (!name.empty() && (name.back() == L'\\' || name.back() == L'/')) name.pop_back();
    return name;
}

}  // namespace ombra_ui
