#include "ombra/clip_edits.h"

#include "ombra/json.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace fs = std::filesystem;

namespace ombra {

namespace {

// Past this the oldest edit goes. A clip deleted outside Ombra leaves its entry behind, and a
// missing file may only be on a drive that isn't plugged in, so entries aren't dropped for that.
constexpr size_t kMaxEdits = 200;

bool SamePath(const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) == 0; }

std::optional<uint64_t> FileBytes(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return std::nullopt;
    return (uint64_t{a.nFileSizeHigh} << 32) | a.nFileSizeLow;
}

}  // namespace

std::wstring ClipEditsPath() {
    const std::wstring& base = Instance().data_dir;
    return base.empty() ? std::wstring() : base + L"\\clip-edits.json";
}

void ClipEdits::Load() {
    entries_.clear();
    unread_ = false;
    const std::wstring path = ClipEditsPath();
    if (path.empty()) return;
    std::ifstream in(fs::path(path), std::ios::binary);
    if (!in) {
        unread_ = GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;  // else none yet
        if (unread_) Log::Warn("clips: couldn't open %ls", path.c_str());
        return;
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    JsonValue root;
    try {
        root = ParseJson(text);
    } catch (const std::string& e) {
        Log::Warn("clips: %ls is malformed (%s), starting over", path.c_str(), e.c_str());
        in.close();
        MoveFileExW(path.c_str(), (path + L".bad").c_str(), MOVEFILE_REPLACE_EXISTING);
        return;
    }
    const JsonValue* list = root.Find("edits");
    if (!list || list->type != JsonValue::Type::Array) return;
    using T = JsonValue::Type;
    for (const JsonValue& e : list->arr) {
        const JsonValue *p = e.Find("path"), *bytes = e.Find("bytes"), *a = e.Find("in"), *b = e.Find("out"),
                        *tracks = e.Find("tracks");
        if (!p || p->type != T::String || !bytes || bytes->type != T::Number || !a || a->type != T::Number || !b ||
            b->type != T::Number || !tracks || tracks->type != T::Array)
            continue;
        // 2^53: past it a double isn't a file size, and the cast could overflow.
        if (!(bytes->num >= 0 && bytes->num <= 9007199254740992.0) || !std::isfinite(a->num) || !std::isfinite(b->num)) continue;
        Entry n;
        n.path = WideFromUtf8(p->str);
        n.bytes = static_cast<uint64_t>(bytes->num);
        n.edit.in = a->num;
        n.edit.out = b->num;
        for (const JsonValue& t : tracks->arr) n.edit.tracks.push_back(t.type != T::Bool || t.b);
        entries_.push_back(std::move(n));
    }
}

std::optional<ClipEdit> ClipEdits::Find(const std::wstring& path) const {
    for (const Entry& e : entries_)
        if (SamePath(e.path, path)) return FileBytes(path) == e.bytes ? std::optional(e.edit) : std::nullopt;
    return std::nullopt;
}

void ClipEdits::Reload() {
    if (unread_) Load();
}

void ClipEdits::Keep(const std::wstring& path, const ClipEdit& edit) {
    Reload();
    if (Find(path) == edit) return;
    const std::optional<uint64_t> bytes = FileBytes(path);
    if (!bytes) return;
    Erase(path);
    entries_.push_back({path, *bytes, edit});
    if (entries_.size() > kMaxEdits) entries_.erase(entries_.begin());
    Write();
}

void ClipEdits::Drop(const std::wstring& path) {
    Reload();
    if (Erase(path)) Write();
}

void ClipEdits::Move(const std::wstring& from, const std::wstring& to) {
    Reload();
    const auto it = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& e) { return SamePath(e.path, from); });
    if (it == entries_.end()) return;
    Entry moved = *it;
    moved.path = to;
    Erase(from);
    Erase(to);  // an earlier file of that name
    entries_.push_back(std::move(moved));
    Write();
}

bool ClipEdits::Erase(const std::wstring& path) {
    return std::erase_if(entries_, [&](const Entry& e) { return SamePath(e.path, path); }) > 0;
}

void ClipEdits::Write() const {
    const std::wstring path = ClipEditsPath();
    if (path.empty() || unread_) return;
    JsonValue list = JsonValue::MakeArray();
    for (const Entry& e : entries_) {
        JsonValue tracks = JsonValue::MakeArray();
        for (bool on : e.edit.tracks) tracks.arr.push_back(JsonValue::MakeBool(on));
        JsonValue o = JsonValue::MakeObject();
        o.Set("path", JsonValue::MakeStr(NarrowUtf8(e.path)));
        o.Set("bytes", JsonValue::MakeNum(static_cast<double>(e.bytes)));
        o.Set("in", JsonValue::MakeNum(e.edit.in));
        o.Set("out", JsonValue::MakeNum(e.edit.out));
        o.Set("tracks", std::move(tracks));
        list.arr.push_back(std::move(o));
    }
    JsonValue root = JsonValue::MakeObject();
    root.Set("edits", std::move(list));
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    const std::wstring tmp = path + L".tmp";
    std::ofstream out(fs::path(tmp), std::ios::binary | std::ios::trunc);
    // Exact: a start rounded to six digits is off its frame, or off the keyframe it was put on.
    out << WriteJsonCompactExact(root) << '\n';
    out.close();
    if (!out || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        Log::Warn("clips: couldn't save %ls", path.c_str());
        DeleteFileW(tmp.c_str());
    }
}

}  // namespace ombra
