// A file's identity on Windows: NTFS and ReFS number every file, and open one by its number.
#include "ombra/open_recording.h"

#include <windows.h>

#include <cwctype>
#include <iterator>

namespace ombra {

namespace {

std::string Hex(const uint8_t* p, size_t n) {
    static const char kDigits[] = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) {
        s += kDigits[p[i] >> 4];
        s += kDigits[p[i] & 15];
    }
    return s;
}

bool Unhex(const std::string& s, uint8_t* out, size_t n) {
    if (s.size() != n * 2) return false;
    const auto digit = [](char c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
    };
    for (size_t i = 0; i < n; ++i) {
        const int hi = digit(s[2 * i]), lo = digit(s[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>(hi << 4 | lo);
    }
    return true;
}

// "<volume serial, 16 hex>:<file id, 32 hex>"
std::string FileIdOf(HANDLE h) {
    FILE_ID_INFO id{};
    if (!GetFileInformationByHandleEx(h, FileIdInfo, &id, sizeof id)) return {};
    uint8_t serial[8];
    for (int i = 0; i < 8; ++i) serial[i] = static_cast<uint8_t>(id.VolumeSerialNumber >> (56 - 8 * i));
    return Hex(serial, 8) + ":" + Hex(id.FileId.Identifier, sizeof id.FileId.Identifier);
}

bool ParseFileId(const std::string& s, uint64_t& serial, FILE_ID_128& id) {
    uint8_t b[8];
    if (s.size() != 16 + 1 + 32 || s[16] != ':' || !Unhex(s.substr(0, 16), b, 8) ||
        !Unhex(s.substr(17), id.Identifier, sizeof id.Identifier))
        return false;
    serial = 0;
    for (uint8_t c : b) serial = serial << 8 | c;
    return true;
}

// Attributes only: works beside a writer that shares nothing but reads.
HANDLE OpenForId(const std::wstring& path) {
    return CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
}

}  // namespace

std::string FileIdAt(const std::wstring& path) {
    const HANDLE h = OpenForId(path);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::string id = FileIdOf(h);
    CloseHandle(h);
    return id;
}

std::optional<std::wstring> PathOfFileId(const std::wstring& near_path, const std::string& file_id) {
    uint64_t    serial = 0;
    FILE_ID_128 id{};
    if (!ParseFileId(file_id, serial, id)) return std::wstring{};
    wchar_t root[MAX_PATH];
    if (!GetVolumePathNameW(near_path.c_str(), root, MAX_PATH)) return std::nullopt;
    const HANDLE volume = OpenForId(root);
    if (volume == INVALID_HANDLE_VALUE) return std::nullopt;
    FILE_ID_INFO there{};
    if (!GetFileInformationByHandleEx(volume, FileIdInfo, &there, sizeof there) || there.VolumeSerialNumber != serial) {
        CloseHandle(volume);
        return std::nullopt;  // another drive has its letter now
    }
    FILE_ID_DESCRIPTOR d{};
    d.dwSize         = sizeof d;
    d.Type           = ExtendedFileIdType;
    d.ExtendedFileId = id;
    const HANDLE h = OpenFileById(volume, &d, FILE_READ_ATTRIBUTES,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, 0);
    CloseHandle(volume);
    if (h == INVALID_HANDLE_VALUE) return std::wstring{};
    std::wstring path;
    if (FileIdOf(h) == file_id) {
        wchar_t     buf[32768];
        const DWORD n = GetFinalPathNameByHandleW(h, buf, static_cast<DWORD>(std::size(buf)),
                                                  FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (n > 0 && n < std::size(buf)) path.assign(buf, n);
    }
    CloseHandle(h);
    if (path.rfind(L"\\\\?\\UNC\\", 0) == 0) path = L"\\\\" + path.substr(8);
    else if (path.rfind(L"\\\\?\\", 0) == 0) path = path.substr(4);
    std::wstring lower = path;
    for (wchar_t& c : lower) c = static_cast<wchar_t>(towlower(c));
    // Deleted: in the Recycle Bin, or still held open by someone after a POSIX delete, which moves
    // it into \$Extend\$Deleted until the last handle closes. Leave it be.
    if (lower.find(L"\\$recycle.bin\\") != std::wstring::npos || lower.find(L"\\$extend\\") != std::wstring::npos)
        return std::wstring{};
    return path;
}

}  // namespace ombra
