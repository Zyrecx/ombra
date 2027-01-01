#include "ombra/sha256.h"

#include "ombra/files.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

namespace ombra {

std::string Sha256Hex(std::string_view data) {
    Sha256 hash;
    hash.Update(data.data(), data.size());
    return hash.Finish();
}

std::string Sha256File(const std::wstring& path) {
    const DiskFile file(path, DiskFile::Mode::kRead);
    return file.IsOpen() ? Sha256OfFile(file) : std::string();
}

std::string Sha256OfFile(const DiskFile& file) {
    const std::optional<uint64_t> size = file.Size();
    if (!size) return {};
    Sha256               hash;
    std::vector<uint8_t> part(1 << 16);
    for (uint64_t at = 0; at < *size;) {
        const size_t want = static_cast<size_t>(std::min<uint64_t>(part.size(), *size - at));
        if (!file.ReadAt(at, part.data(), want)) return {};
        hash.Update(part.data(), want);
        at += want;
    }
    return hash.Finish();
}

}  // namespace ombra
