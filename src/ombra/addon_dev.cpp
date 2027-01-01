#include "ombra/addon_dev.h"
#include "ombra/addon_dev_platform.h"

#include "ombra/addon_manifest.h"
#include "ombra/files.h"
#include "ombra/json.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <system_error>
#include <thread>

namespace ombra {

namespace {

namespace fs = std::filesystem;

constexpr uintmax_t kLinksMaxBytes = 256 * 1024;

std::mutex g_links_mutex;

std::wstring LinksPath() {
    const std::wstring root = AddonDevRoot();
    return root.empty() ? std::wstring() : JoinPath(root, L"links.json");
}

}  // namespace

namespace addon_dev_detail {

const char* LogTag(AddonFolderSource source) {
    switch (source) {
        case AddonFolderSource::kDeveloper: return "addons: dev:";
        case AddonFolderSource::kInstall:   return "addons: install:";
        case AddonFolderSource::kBundled:   break;
    }
    return "addons: bundled:";
}

bool WithinCaps(size_t items, uint64_t bytes, AddonFolderSource source, std::string& error) {
    if (items <= kAddonDevCopyMaxFiles && bytes <= kAddonDevCopyMaxBytes) return true;
    error = "the add-on's folder holds more than " + std::to_string(kAddonDevCopyMaxFiles) + " files or " +
            std::to_string(kAddonDevCopyMaxBytes >> 20) + " MB" +
            (source == AddonFolderSource::kDeveloper ? ": link the folder your build outputs the add-on to" : "");
    return false;
}

std::string LinkRefused(const std::filesystem::path& rel) {
    return NarrowUtf8(PathText(rel)) + " is a link to something else: an add-on's folder can only hold its own files";
}

std::string LinkBroken(const std::filesystem::path& rel) {
    return NarrowUtf8(PathText(rel)) + " is a link to a file that can't be found";
}

}  // namespace addon_dev_detail

std::wstring AddonDevRoot() {
    const std::wstring& data = Instance().data_dir;
    return data.empty() ? std::wstring() : JoinPath(data, L"addon-dev");
}

std::wstring AddonDevSlot(const std::string& id) {
    const std::wstring root = AddonDevRoot();
    return root.empty() ? std::wstring() : JoinPath(JoinPath(root, L"run"), WideFromUtf8(id));
}

std::vector<AddonDevLink> LoadAddonDevLinks() {
    std::lock_guard<std::mutex> lock(g_links_mutex);
    std::vector<AddonDevLink>   out;
    const std::wstring          path = LinksPath();
    std::error_code             ec;
    const uintmax_t             size = path.empty() ? 0 : fs::file_size(path, ec);
    if (path.empty() || ec || size > kLinksMaxBytes) return out;
    std::ifstream     in(fs::path(path), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    JsonValue         root;
    try {
        root = ParseJson(text);
    } catch (const std::string& e) {
        Log::Warn("addons: %ls is unreadable (%s)", path.c_str(), e.c_str());
        return out;
    }
    const JsonValue* list = root.Find("links");
    if (!list || list->type != JsonValue::Type::Array) return out;
    for (const JsonValue& entry : list->arr) {
        const JsonValue* id     = entry.Find("id");
        const JsonValue* folder = entry.Find("folder");
        if (!id || id->type != JsonValue::Type::String || !ValidAddonId(id->str) || !folder ||
            folder->type != JsonValue::Type::String || folder->str.empty())
            continue;
        out.push_back({id->str, WideFromUtf8(folder->str)});
        if (out.size() == kAddonDevLinksMax) break;
    }
    return out;
}

bool SaveAddonDevLinks(const std::vector<AddonDevLink>& links) {
    std::lock_guard<std::mutex> lock(g_links_mutex);
    const std::wstring          path = LinksPath();
    if (path.empty() || !EnsureParentDir(path)) return false;
    JsonValue list = JsonValue::MakeArray();
    for (const AddonDevLink& l : links) {
        JsonValue entry = JsonValue::MakeObject();
        entry.Set("id", JsonValue::MakeStr(l.id));
        entry.Set("folder", JsonValue::MakeStr(NarrowUtf8(l.folder)));
        list.arr.push_back(std::move(entry));
    }
    JsonValue root = JsonValue::MakeObject();
    root.Set("links", std::move(list));
    const std::wstring tmp = path + L".tmp";
    {
        std::ofstream out(fs::path(tmp), std::ios::binary | std::ios::trunc);
        WriteJson(out, root);
        out << '\n';
        out.close();  // a full disk may only show now
        if (!out) {
            Log::Warn("addons: couldn't write %ls", tmp.c_str());
            return false;
        }
    }
    if (!RenameOver(tmp, path, true)) {
        Log::Warn("addons: couldn't save %ls (%d)", path.c_str(), LastFileError());
        return false;
    }
    return true;
}

bool CopyAddonFolder(const std::wstring& from, const std::wstring& slot, AddonFolderSource source, std::string& error) {
    using namespace addon_dev_detail;
    std::vector<CopyItem> items;
    uint64_t              bytes = 0;
    if (!ListFolder(from, source, items, bytes, error)) return false;

    std::error_code ec;
    fs::create_directories(slot, ec);
    if (!fs::is_directory(slot, ec)) {
        error = "couldn't make the folder the add-on runs from";
        return false;
    }
    // The last run's copy, listed before anything is removed. Nothing in it is a link (linked
    // folders aren't copied, linked files are copied as files), so this stays inside.
    std::vector<fs::path> old_items;
    for (fs::directory_iterator it(slot, ec), end; !ec && it != end; it.increment(ec)) old_items.push_back(it->path());
    if (ec) {
        error = "couldn't read the add-on's last copy";
        Log::Warn("%s can't list %ls (%s)", LogTag(source), slot.c_str(), ec.message().c_str());
        return false;
    }
    for (const fs::path& old : old_items) {
        // A run that just ended may hold its files a moment longer (a tool it started, a scanner).
        std::error_code rm;
        for (int tries = 0; tries < 20; ++tries) {
            if (tries) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            rm.clear();
            fs::remove_all(old, rm);
            if (!rm) break;
        }
        if (rm) {
            error = "the add-on's last copy is still in use";
            Log::Warn("%s can't clear %ls (%s)", LogTag(source), PathText(old).c_str(), rm.message().c_str());
            return false;
        }
    }
    if (!CopyItems(from, slot, source, items, error)) return false;
    Log::Info("%s copied %zu items (%llu KB) from %ls", LogTag(source), items.size(),
              static_cast<unsigned long long>(bytes >> 10), from.c_str());
    return true;
}

}  // namespace ombra
