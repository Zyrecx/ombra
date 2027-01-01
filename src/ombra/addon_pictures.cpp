#include "ombra/addon_pictures.h"

#include "ombra/addon_path.h"
#include "ombra/files.h"
#include "ombra/log.h"
#include "ombra/sha256.h"
#include "ombra/util.h"

#include <algorithm>
#include <filesystem>

namespace ombra {

std::optional<std::string> FromBase64(std::string_view text) {
    if (text.size() % 4 != 0) return std::nullopt;
    std::string out;
    out.reserve(text.size() / 4 * 3);
    for (size_t at = 0; at < text.size(); at += 4) {
        const bool last = at + 4 == text.size();
        const int  pad  = !last ? 0 : text[at + 2] == '=' ? 2 : text[at + 3] == '=' ? 1 : 0;
        uint32_t   bits = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = text[at + static_cast<size_t>(i)];
            int        v = 0;
            if (i >= 4 - pad) {
                if (c != '=') return std::nullopt;
            } else if (c >= 'A' && c <= 'Z') v = c - 'A';
            else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
            else if (c >= '0' && c <= '9') v = c - '0' + 52;
            else if (c == '+') v = 62;
            else if (c == '/') v = 63;
            else return std::nullopt;
            bits = bits << 6 | static_cast<uint32_t>(v);
        }
        for (int i = 0; i < 3 - pad; ++i) out += static_cast<char>(bits >> (16 - 8 * i) & 0xff);
    }
    return out;
}

std::optional<GivenPicture> ReadGivenPicture(std::string_view base64, std::string& error) {
    if (base64.size() > (kGivenPictureMaxBytes + 2) / 3 * 4) {
        error = "\"image\" is over " + std::to_string(kGivenPictureMaxBytes / 1024) + " KB";
        return std::nullopt;
    }
    std::optional<std::string> bytes = FromBase64(base64);
    if (!bytes) {
        error = "\"image\" must be a PNG or JPEG file in base64";
        return std::nullopt;
    }
    if (!CheckGivenPicture(*bytes, error)) return std::nullopt;
    std::string hash = Sha256Hex(*bytes).substr(0, 16);
    return GivenPicture{std::move(*bytes), std::move(hash)};
}

std::optional<std::string> AddonPictures::Add(uint64_t run_id, const GivenPicture& picture, const std::vector<std::string>& in_use,
                                              std::string& error) {
    const std::string& bytes = picture.bytes;
    const std::string  name  = "@" + std::to_string(run_id) + "-" + picture.hash;
    if (const auto it = std::find_if(given_.begin(), given_.end(), [&](const Given& g) { return g.name == name; }); it != given_.end()) {
        std::rotate(it, it + 1, given_.end());  // the newest again
        return name;
    }
    const std::wstring path = GivenPicturePath(dir_, name);
    bool               ok   = !dir_.empty() && EnsureParentDir(path);
    if (ok) {
        DiskFile file(path, DiskFile::Mode::kCreate);
        ok = file.IsOpen() && file.Write(bytes.data(), bytes.size());
        if (!ok) Log::Warn("addons: keeping a panel's picture at %ls failed (%d)", path.c_str(), LastFileError());
    }
    if (!ok) {
        RemoveFile(path);
        error = "Ombra couldn't keep the picture";
        return std::nullopt;
    }
    if (std::count_if(given_.begin(), given_.end(), [&](const Given& g) { return g.run_id == run_id; }) >= static_cast<ptrdiff_t>(kGivenPicturesMax)) {
        const auto old = std::find_if(given_.begin(), given_.end(), [&](const Given& g) { return g.run_id == run_id && std::find(in_use.begin(), in_use.end(), g.name) == in_use.end(); });
        if (old != given_.end()) {
            RemoveFile(GivenPicturePath(dir_, old->name));
            given_.erase(old);
        }
    }
    given_.push_back({run_id, name});
    return name;
}

bool AddonPictures::Has(uint64_t run_id, const std::string& name) const {
    return std::any_of(given_.begin(), given_.end(), [&](const Given& g) { return g.run_id == run_id && g.name == name; });
}

void AddonPictures::Drop(uint64_t run_id) {
    std::erase_if(given_, [&](const Given& g) {
        if (g.run_id != run_id) return false;
        RemoveFile(GivenPicturePath(dir_, g.name));
        return true;
    });
}

void AddonPictures::Clear() {
    given_.clear();
    std::error_code ec;
    if (!dir_.empty()) std::filesystem::remove_all(dir_, ec);
}

}  // namespace ombra
