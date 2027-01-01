// The helpers that are the same everywhere; util_win.cpp and util_linux.cpp hold the rest.
#include "ombra/util.h"

namespace ombra {

uint64_t NowMs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

std::string HexOf(const void* data, size_t size) {
    static constexpr char kDigits[] = "0123456789abcdef";
    const uint8_t*        bytes     = static_cast<const uint8_t*>(data);
    std::string           out;
    out.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) {
        out += kDigits[bytes[i] >> 4];
        out += kDigits[bytes[i] & 15];
    }
    return out;
}

std::string RandomHex(size_t bytes) {
    std::string raw(bytes, '\0');
    return RandomBytes(raw.data(), raw.size()) ? HexOf(raw.data(), raw.size()) : std::string();
}

bool FolderTakesFile(const std::wstring& path, uint64_t bytes) { return CheckFolder(path, bytes).refusal.empty(); }

std::wstring PickWritablePath(const std::wstring& path, const std::wstring& fallback, uint64_t bytes) {
    if (FolderTakesFile(path, bytes)) return path;
    if (!fallback.empty() && FolderTakesFile(fallback, bytes)) return fallback;
    return {};
}

}  // namespace ombra
