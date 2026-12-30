#include "ombra/addon_path.h"

#include "ombra/paths.h"
#include "ombra/util.h"

#include <algorithm>
#include <cctype>
#include <utility>

namespace ombra {

namespace {
constexpr size_t kEntryMaxChars = 200;
constexpr char   kSeparator     = static_cast<char>(kPathSeparator);
}

std::optional<std::string> AddonFilePath(std::string entry, std::string_view type) {
    if (entry.empty() || entry.size() > kEntryMaxChars) return std::nullopt;
    for (char& c : entry) {
        if (c == '/' || c == '\\') c = kSeparator;
        if (c < 0x20 || c > 0x7e) return std::nullopt;
        if (std::string_view(":*?\"<>|").find(c) != std::string_view::npos) return std::nullopt;
    }
    size_t start = 0;
    for (;;) {
        const size_t end  = entry.find(kSeparator, start);
        const std::string part = entry.substr(start, end == std::string::npos ? std::string::npos : end - start);
        // Windows drops trailing dots and spaces from names, so "x." would reach another file.
        if (part.empty() || part == "." || part == ".." || part.back() == '.' || part.back() == ' ' ||
            part.front() == ' ')
            return std::nullopt;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    if (entry.size() <= type.size()) return std::nullopt;
    std::string ext = entry.substr(entry.size() - type.size());
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext != type) return std::nullopt;
    return entry;
}

static bool CheckPng(const std::string& name, bool square, const std::string& head, uint64_t size, std::string& error) {
    if (size > kAddonIconMaxBytes) {
        error = name + " is over " + std::to_string(kAddonIconMaxBytes / 1024) + " KB";
        return false;
    }
    // The signature, then the header chunk (its length is always 13): width and height, big-endian.
    constexpr std::string_view kStart("\x89PNG\r\n\x1a\n\0\0\0\x0dIHDR", 16);
    if (head.size() < kAddonIconHeadBytes || head.compare(0, kStart.size(), kStart) != 0) {
        error = name + " isn't a PNG";
        return false;
    }
    const auto number = [&](size_t at) {
        uint32_t n = 0;
        for (size_t i = 0; i < 4; ++i) n = n << 8 | static_cast<uint8_t>(head[at + i]);
        return n;
    };
    const uint32_t w = number(16), h = number(20);
    if (w == 0 || h == 0) {
        error = name + " is empty";
        return false;
    }
    if (square && w != h) {
        error = name + " isn't square";
        return false;
    }
    if (w > kAddonIconMaxPx || h > kAddonIconMaxPx) {
        error = name + " is over " + std::to_string(kAddonIconMaxPx) + " pixels a side";
        return false;
    }
    return true;
}

bool CheckAddonIcon(const std::string& head, uint64_t size, std::string& error) {
    return CheckPng("\"icon\"", true, head, size, error);
}

bool CheckAddonPicture(const std::string& head, uint64_t size, std::string& error) {
    return CheckPng("\"picture\"", false, head, size, error);
}

// A JPEG's width and height, from the frame header that comes before its pixels; null when there is none.
static std::optional<std::pair<uint32_t, uint32_t>> JpegSize(const std::string& s) {
    const auto byte = [&](size_t at) { return static_cast<uint32_t>(static_cast<uint8_t>(s[at])); };
    if (s.size() < 4 || byte(0) != 0xff || byte(1) != 0xd8) return std::nullopt;
    for (size_t at = 2; at + 4 <= s.size();) {
        if (byte(at) != 0xff) return std::nullopt;
        const uint32_t marker = byte(at + 1);
        if (marker == 0xff) {  // padding
            ++at;
            continue;
        }
        const size_t length = byte(at + 2) << 8 | byte(at + 3);  // its own two bytes included
        if (marker >= 0xc0 && marker <= 0xc2) {                  // baseline, extended, progressive
            if (length < 8 || at + 9 > s.size()) return std::nullopt;
            return std::pair{byte(at + 7) << 8 | byte(at + 8), byte(at + 5) << 8 | byte(at + 6)};
        }
        // The pixels, the end, or a marker that has no length: too early for any of them.
        if (marker < 0xc0 || (marker >= 0xd0 && marker <= 0xda) || length < 2) return std::nullopt;
        at += 2 + length;
    }
    return std::nullopt;
}

bool CheckGivenPicture(const std::string& bytes, std::string& error) {
    if (bytes.size() > kGivenPictureMaxBytes) {
        error = "\"image\" is over " + std::to_string(kGivenPictureMaxBytes / 1024) + " KB";
        return false;
    }
    if (bytes.starts_with("\x89PNG")) return CheckPng("\"image\"", false, bytes.substr(0, kAddonIconHeadBytes), bytes.size(), error);
    const auto size = JpegSize(bytes);
    if (!size || size->first == 0 || size->second == 0) {
        error = "\"image\" isn't a PNG or a JPEG";
        return false;
    }
    if (size->first > kAddonIconMaxPx || size->second > kAddonIconMaxPx) {
        error = "\"image\" is over " + std::to_string(kAddonIconMaxPx) + " pixels a side";
        return false;
    }
    return true;
}

std::wstring AddonPicturesDir() {
    const std::wstring& data = Instance().data_dir;
    return data.empty() ? std::wstring() : JoinPath(data, L"addon-pictures");
}

std::wstring GivenPicturePath(const std::wstring& dir, const std::string& name) {
    return JoinPath(dir, WideFromUtf8(name.substr(1)) + L".img");
}

std::wstring PanelPicturePath(const std::wstring& folder, const std::string& picture) {
    return !picture.empty() && picture[0] == '@' ? GivenPicturePath(AddonPicturesDir(), picture) : JoinPath(folder, WideFromUtf8(picture));
}

}  // namespace ombra
