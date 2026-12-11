#include "ombra/zip_reader.h"

#include "ombra/util.h"
#include "ombra/zip_writer.h"  // Crc32

#include <windows.h>

#include <algorithm>
#include <set>
#include <vector>

extern "C" {
#include "puff.h"
}

namespace ombra {

namespace {

constexpr uint32_t kEndSig     = 0x06054b50;
constexpr uint32_t kCentralSig = 0x02014b50;
constexpr uint32_t kLocalSig   = 0x04034b50;
constexpr size_t   kEndSize = 22, kCentralSize = 46, kLocalSize = 30;
constexpr uint16_t kFlagEncrypted = 0x0001, kFlagStrongEncryption = 0x0040, kFlagUtf8 = 0x0800;
constexpr uint16_t kStored = 0, kDeflated = 8;
constexpr size_t   kMaxNameBytes = 200;

uint16_t U16(std::string_view b, size_t at) {
    return static_cast<uint16_t>(static_cast<uint8_t>(b[at]) | static_cast<uint8_t>(b[at + 1]) << 8);
}
uint32_t U32(std::string_view b, size_t at) { return U16(b, at) | static_cast<uint32_t>(U16(b, at + 2)) << 16; }

struct Central {
    ZipEntry entry;
    uint16_t flags = 0, method = 0;
    uint32_t crc = 0, packed = 0, local = 0;
};

bool ValidUtf8(std::string_view s) {
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0) > 0;
}

bool IsDeviceName(std::string_view part) {
    // Windows reads a device name with any extension ("nul.txt") as the device.
    std::string base(part.substr(0, part.find('.')));
    while (!base.empty() && base.back() == ' ') base.pop_back();
    for (char& c : base) c = static_cast<char>(c >= 'a' && c <= 'z' ? c - 32 : c);
    for (const char* d : {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"})
        if (base == d) return true;
    return base.size() == 4 && (base.starts_with("COM") || base.starts_with("LPT")) && base[3] >= '0' &&
           base[3] <= '9';
}

// The key two names collide under: Windows compares file names case-insensitively.
std::wstring FoldCase(const std::string& name) {
    std::wstring w = WideFromUtf8(name);
    if (!w.empty())
        LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, w.data(), static_cast<int>(w.size()), w.data(),
                      static_cast<int>(w.size()), nullptr, nullptr, 0);
    return w;
}

}  // namespace

bool ZipNameIsSafe(std::string_view name) {
    if (name.empty() || name.size() > kMaxNameBytes || !ValidUtf8(name)) return false;
    size_t start = 0;
    for (;;) {
        const size_t           slash = name.find('/', start);
        const std::string_view part  = name.substr(start, slash == std::string_view::npos ? slash : slash - start);
        if (part.empty() || part == "." || part == "..") return false;
        if (part.back() == '.' || part.back() == ' ') return false;
        for (const char c : part)
            if (static_cast<uint8_t>(c) < 0x20 || std::string_view("<>:\"|?*\\").find(c) != std::string_view::npos)
                return false;
        if (IsDeviceName(part)) return false;
        if (slash == std::string_view::npos) return true;
        start = slash + 1;
    }
}

bool ReadZip(std::string_view zip, const ZipLimits& limits,
             const std::function<bool(const ZipEntry&, std::string_view data)>& sink, std::string* error) {
    const auto fail = [&](const std::string& why) {
        *error = why;
        return false;
    };
    // The end record: the last 22 bytes, or before a comment of up to 64 KB that runs to the end.
    if (zip.size() < kEndSize) return fail("it isn't a zip file");
    size_t     end   = std::string_view::npos;
    const size_t lowest = zip.size() > kEndSize + 0xFFFF ? zip.size() - kEndSize - 0xFFFF : 0;
    for (size_t at = zip.size() - kEndSize + 1; at-- > lowest;) {
        if (U32(zip, at) == kEndSig && at + kEndSize + U16(zip, at + 20) == zip.size()) {
            end = at;
            break;
        }
    }
    if (end == std::string_view::npos) return fail("it isn't a zip file");
    const uint16_t count = U16(zip, end + 10);
    const uint32_t cd_size = U32(zip, end + 12), cd_at = U32(zip, end + 16);
    if (U16(zip, end + 4) != 0 || U16(zip, end + 6) != 0 || U16(zip, end + 8) != count)
        return fail("a zip split over several files isn't supported");
    if (count == 0xFFFF || cd_size == 0xFFFFFFFF || cd_at == 0xFFFFFFFF) return fail("ZIP64 archives aren't supported");
    if (count > limits.max_entries) return fail("the zip has too many files");
    if (static_cast<uint64_t>(cd_at) + cd_size > end) return fail("the zip is damaged");

    // Every entry is checked before any is handed on.
    std::vector<Central>   entries;
    std::set<std::wstring> files, dirs;  // case-folded
    uint64_t               total = 0;
    size_t                 at    = cd_at;
    for (uint16_t i = 0; i < count; ++i) {
        if (at + kCentralSize > static_cast<size_t>(cd_at) + cd_size || U32(zip, at) != kCentralSig)
            return fail("the zip is damaged");
        Central        c;
        const uint8_t  host       = static_cast<uint8_t>(U16(zip, at + 4) >> 8);
        c.flags                   = U16(zip, at + 8);
        c.method                  = U16(zip, at + 10);
        c.crc                     = U32(zip, at + 16);
        c.packed                  = U32(zip, at + 20);
        const uint32_t size       = U32(zip, at + 24);
        const size_t   name_len   = U16(zip, at + 28);
        const size_t   next       = at + kCentralSize + name_len + U16(zip, at + 30) + U16(zip, at + 32);
        const uint32_t attributes = U32(zip, at + 38);
        c.local                   = U32(zip, at + 42);
        if (next > static_cast<size_t>(cd_at) + cd_size) return fail("the zip is damaged");
        std::string name(zip.substr(at + kCentralSize, name_len));
        at = next;

        if (c.flags & (kFlagEncrypted | kFlagStrongEncryption)) return fail("encrypted zips aren't supported");
        if (c.method != kStored && c.method != kDeflated) return fail("the zip uses a compression method Ombra can't read");
        if (c.packed == 0xFFFFFFFF || size == 0xFFFFFFFF) return fail("ZIP64 archives aren't supported");
        // A link: Unix mode S_IFLNK in the high half (host 3), or a reparse point from Windows.
        const bool link = (host == 3 && ((attributes >> 16) & 0170000) == 0120000) ||
                          (attributes & FILE_ATTRIBUTE_REPARSE_POINT);
        if (link) return fail("the zip holds a link, " + name);
        // Without the UTF-8 flag a name is in the archiver's code page: ASCII is the same in all.
        if (!(c.flags & kFlagUtf8))
            for (const char ch : name)
                if (static_cast<uint8_t>(ch) >= 0x80) return fail("a file name in the zip isn't UTF-8");
        c.entry.dir = !name.empty() && name.back() == '/';
        if (c.entry.dir) name.pop_back();
        if (!ZipNameIsSafe(name)) return fail("the zip holds a file name Windows can't take safely: " + name);
        if (c.entry.dir && size != 0) return fail("the zip is damaged");
        if (c.method == kStored && c.packed != size) return fail("the zip is damaged");
        total += size;
        if (total > limits.max_total) return fail("the zip unpacks to more than " + std::to_string(limits.max_total >> 20) + " MB");

        // Two entries with one name, or a file where another entry needs a folder.
        const std::wstring key = FoldCase(name);
        for (size_t slash = key.find(L'/'); slash != std::wstring::npos; slash = key.find(L'/', slash + 1))
            dirs.insert(key.substr(0, slash));
        if (files.contains(key) || (c.entry.dir ? false : dirs.contains(key)))
            return fail("the zip holds " + name + " twice");
        (c.entry.dir ? dirs : files).insert(key);
        c.entry.name = std::move(name);
        c.entry.size = size;
        entries.push_back(std::move(c));
    }
    for (const std::wstring& d : dirs)
        if (files.contains(d)) return fail("the zip holds a file where it needs a folder");

    std::string out;
    for (const Central& c : entries) {
        // The local header must agree with the central one: readers that trust one or the other
        // would otherwise see different archives.
        const uint64_t local = c.local;
        if (local + kLocalSize > cd_at || U32(zip, local) != kLocalSig) return fail("the zip is damaged");
        const size_t   name_len = U16(zip, local + 26);
        const uint64_t data     = local + kLocalSize + name_len + U16(zip, local + 28);
        const std::string_view local_name = zip.substr(local + kLocalSize, std::min<size_t>(name_len, zip.size() - local - kLocalSize));
        const std::string      expected   = c.entry.dir ? c.entry.name + "/" : c.entry.name;
        if (local_name != expected || U16(zip, local + 8) != c.method ||
            (U16(zip, local + 6) & (kFlagEncrypted | kFlagStrongEncryption)) || data + c.packed > cd_at)
            return fail("the zip is damaged");
        const std::string_view packed = zip.substr(static_cast<size_t>(data), c.packed);

        std::string_view content;
        if (c.method == kStored) {
            content = packed;
        } else {
            out.assign(static_cast<size_t>(c.entry.size), '\0');
            unsigned long out_len = static_cast<unsigned long>(c.entry.size);
            unsigned long in_len  = c.packed;
            unsigned char spare   = 0;  // puff reads a null destination as "count only"
            unsigned char* dest   = out.empty() ? &spare : reinterpret_cast<unsigned char*>(out.data());
            if (puff(dest, &out_len, reinterpret_cast<const unsigned char*>(packed.data()), &in_len) != 0 ||
                out_len != c.entry.size)
                return fail("the zip is damaged: " + c.entry.name + " doesn't unpack");
            content = out;
        }
        if (!c.entry.dir && Crc32(content.data(), content.size()) != c.crc)
            return fail("the zip is damaged: " + c.entry.name + " doesn't match its checksum");
        if (!sink(c.entry, c.entry.dir ? std::string_view() : content)) return false;
    }
    return true;
}

bool UnpackZip(std::string_view zip, const std::wstring& dest, const ZipLimits& limits, std::string* error) {
    // Folders are made as names need them: an archive may list a file before its folder, or not
    // list the folder at all. Names were checked, so each part is a plain name under `dest`.
    std::set<std::wstring> made;
    const auto make_dirs = [&](const std::wstring& relative) {
        for (size_t slash = relative.find(L'\\'); ; slash = relative.find(L'\\', slash + 1)) {
            const std::wstring part = relative.substr(0, slash);
            if (made.insert(part).second && !CreateDirectoryW((dest + L"\\" + part).c_str(), nullptr) &&
                GetLastError() != ERROR_ALREADY_EXISTS)
                return false;
            if (slash == std::wstring::npos) return true;
        }
    };
    return ReadZip(zip, limits, [&](const ZipEntry& e, std::string_view data) {
        std::wstring relative = WideFromUtf8(e.name);
        for (wchar_t& c : relative)
            if (c == L'/') c = L'\\';
        const size_t parent = relative.find_last_of(L'\\');
        if (e.dir ? !make_dirs(relative) : parent != std::wstring::npos && !make_dirs(relative.substr(0, parent))) {
            *error = "couldn't make the folder for " + e.name;
            return false;
        }
        if (e.dir) return true;
        HANDLE f = CreateFileW((dest + L"\\" + relative).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) {
            *error = "couldn't write " + e.name;
            return false;
        }
        bool ok = true;
        for (size_t done = 0; ok && done < data.size();) {
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(data.size() - done, 1u << 24));
            DWORD       wrote = 0;
            ok = WriteFile(f, data.data() + done, chunk, &wrote, nullptr) && wrote == chunk;
            done += chunk;
        }
        CloseHandle(f);
        if (!ok) *error = "couldn't write " + e.name;
        return ok;
    }, error);
}

}  // namespace ombra
