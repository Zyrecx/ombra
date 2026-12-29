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

ClipCrop FitCrop(ClipCrop c, uint32_t w, uint32_t h) {
    if (c.shape == CropShape::Original || w < kMinCropPx || h < kMinCropPx) return {};
    const uint32_t max_w = w & ~1u, max_h = h & ~1u;
    // The width that gives `side` of height, and the other way round, in the shape.
    const uint32_t num = c.shape == CropShape::Vertical ? 9 : 1, den = c.shape == CropShape::Vertical ? 16 : 1;
    if (c.shape == CropShape::Free) {
        c.w = std::clamp(c.w & ~1u, kMinCropPx, max_w);
        c.h = std::clamp(c.h & ~1u, kMinCropPx, max_h);
    } else {
        const uint32_t most = (std::min)(max_w, static_cast<uint32_t>(uint64_t{max_h} * num / den) & ~1u);
        if (most < kMinCropPx) return {};
        c.w = std::clamp(c.w & ~1u, kMinCropPx, most);
        // The largest one takes the whole height, a pixel or two off the shape, not a strip less.
        c.h = c.w == most && most < max_w ? max_h : (std::min)(max_h, static_cast<uint32_t>((uint64_t{c.w} * den + num / 2) / num) & ~1u);
    }
    c.x = (std::min)(c.x, max_w - c.w) & ~1u;
    c.y = (std::min)(c.y, max_h - c.h) & ~1u;
    return c;
}

ClipCrop CropFor(CropShape shape, uint32_t w, uint32_t h, const ClipCrop& keep) {
    if (shape == CropShape::Free && keep.On()) {
        ClipCrop c = keep;
        c.shape = shape;
        return FitCrop(c, w, h);
    }
    ClipCrop c = FitCrop({shape, 0, 0, w, h}, w, h);
    if (!c.On()) return c;
    const uint32_t cx = keep.On() ? keep.x + keep.w / 2 : w / 2, cy = keep.On() ? keep.y + keep.h / 2 : h / 2;
    c.x = cx > c.w / 2 ? cx - c.w / 2 : 0;
    c.y = cy > c.h / 2 ? cy - c.h / 2 : 0;
    return FitCrop(c, w, h);
}

ClipCrop DragCrop(const ClipCrop& from, int ex, int ey, double dx, double dy, uint32_t w, uint32_t h) {
    if (!from.On()) return from;
    ClipCrop c = from;
    const double left = from.x, top = from.y, right = from.x + from.w, bottom = from.y + from.h, least = kMinCropPx;
    const auto px = [](double v) { return static_cast<uint32_t>(std::lround((std::max)(0.0, v) / 2.0)) * 2; };
    if (!ex && !ey) {
        c.x = px((std::min)(left + dx, double(w) - from.w));
        c.y = px((std::min)(top + dy, double(h) - from.h));
        return FitCrop(c, w, h);
    }
    if (from.shape == CropShape::Free) {
        const double l = ex < 0 ? std::clamp(left + dx, 0.0, right - least) : left, r = ex > 0 ? std::clamp(right + dx, left + least, double(w)) : right;
        const double t = ey < 0 ? std::clamp(top + dy, 0.0, bottom - least) : top, b = ey > 0 ? std::clamp(bottom + dy, top + least, double(h)) : bottom;
        c.x = px(l), c.y = px(t), c.w = px(r) - c.x, c.h = px(b) - c.y;
        return FitCrop(c, w, h);
    }
    if (!ex || !ey) return from;
    const double shape = from.shape == CropShape::Vertical ? 9.0 / 16.0 : 1.0;  // width over height
    const double room = (std::min)(ex > 0 ? w - left : right, (ey > 0 ? h - top : bottom) * shape);
    const double wide = (std::min)((std::max)(from.w + ex * dx, (from.h + ey * dy) * shape), room);
    c.w = px((std::max)(wide, least));
    c.h = px(c.w / shape);
    c.x = ex > 0 ? from.x : px(right - c.w);
    c.y = ey > 0 ? from.y : px(bottom - c.h);
    return FitCrop(c, w, h);
}

void ClipEdit::SetGain(size_t track, float gain) {
    if (track >= gains.size()) gains.resize(track + 1, 1.0f);
    gains[track] = std::clamp(gain, 0.0f, kMaxTrackGain);
    while (!gains.empty() && gains.back() == 1.0f) gains.pop_back();  // so == compares levels, not lengths
}

bool ClipEdit::LevelsChanged() const {
    for (size_t i = 0; i < gains.size(); ++i)
        if (gains[i] != 1.0f && (i >= tracks.size() || tracks[i])) return true;
    return false;
}

size_t ClipEdit::PartAt(double s) const {
    return static_cast<size_t>(std::upper_bound(splits.begin(), splits.end(), s) - splits.begin());
}

ClipRange ClipEdit::Part(size_t part, double duration_s) const {
    return {part == 0 ? 0.0 : splits[part - 1], part < splits.size() ? splits[part] : duration_s};
}

std::vector<ClipRange> ClipEdit::Kept(double duration_s, double min_s) const {
    std::vector<ClipRange> kept;
    for (size_t i = 0; i < Parts(); ++i) {
        if (Removed(i)) continue;
        const ClipRange p = Part(i, duration_s);
        kept.push_back({(std::max)(p.start_s, in), (std::min)(p.end_s, out)});
    }
    return CleanRanges(std::move(kept), duration_s, min_s);
}

bool ClipEdit::SplitAt(double s, double min_s) {
    if (!(s >= in + min_s && s <= out - min_s)) return false;
    for (double at : splits)
        if (std::abs(at - s) < min_s) return false;
    const size_t part = PartAt(s);
    removed.resize(Parts(), false);
    removed.insert(removed.begin() + static_cast<ptrdiff_t>(part), Removed(part));  // both halves as the whole was
    splits.insert(splits.begin() + static_cast<ptrdiff_t>(part), s);
    return true;
}

bool ClipEdit::SetRemoved(size_t part, bool remove, double duration_s, double min_s) {
    if (part >= Parts() || Removed(part) == remove) return false;
    ClipEdit to = *this;
    to.removed.resize(Parts(), false);
    to.removed[part] = remove;
    if (remove && to.Kept(duration_s, min_s).empty()) return false;
    *this = std::move(to);
    return true;
}

std::wstring ClipEditsPath() {
    const std::wstring& base = Instance().data_dir;
    return base.empty() ? std::wstring() : base + L"\\clip-edits.json";
}

static std::wstring LeftClipPath() {
    const std::wstring& base = Instance().data_dir;
    return base.empty() ? std::wstring() : base + L"\\clip-left.json";
}

void KeepLeftClip(const LeftClip& clip, uint64_t now_ms) {
    const std::wstring path = LeftClipPath();
    if (path.empty() || clip.path.empty()) return;
    JsonValue o = JsonValue::MakeObject();
    o.Set("path", JsonValue::MakeStr(NarrowUtf8(clip.path)));
    o.Set("at", JsonValue::MakeNum(clip.at_s));
    o.Set("size", JsonValue::MakeNum(clip.size));
    o.Set("left_ms", JsonValue::MakeNum(static_cast<double>(now_ms)));
    std::ofstream out(fs::path(path), std::ios::binary | std::ios::trunc);
    out << WriteJsonCompactExact(o) << '\n';
    if (!out) Log::Warn("clips: couldn't save %ls", path.c_str());
}

std::optional<LeftClip> TakeLeftClip(uint64_t now_ms) {
    const std::wstring path = LeftClipPath();
    if (path.empty()) return std::nullopt;
    std::string text;
    {
        std::ifstream in(fs::path(path), std::ios::binary);
        if (!in) return std::nullopt;
        text.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    if (!DeleteFileW(path.c_str())) return std::nullopt;  // it would come back every time
    JsonValue root;
    try {
        root = ParseJson(text);
    } catch (const std::string&) {
        return std::nullopt;
    }
    const auto num = [&](const char* key) {
        const JsonValue* v = root.Find(key);
        return v && v->type == JsonValue::Type::Number && std::isfinite(v->num) ? v->num : -1.0;
    };
    const JsonValue* p = root.Find("path");
    const double left = num("left_ms"), now = static_cast<double>(now_ms);
    if (!p || p->type != JsonValue::Type::String || left < 0 || now < left || now - left > kLeftClipMs) return std::nullopt;
    LeftClip clip{WideFromUtf8(p->str), (std::max)(0.0, num("at")), static_cast<int>(std::clamp(num("size"), 0.0, 2.0))};
    if (!FileBytes(clip.path)) return std::nullopt;
    return clip;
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
    size_ = {};
    if (const JsonValue* mb = root.Find("size_mb"); mb && mb->type == JsonValue::Type::Number && mb->num >= 1 && mb->num <= 100000)
        size_.mb = static_cast<uint32_t>(mb->num);
    if (const JsonValue* codec = root.Find("size_codec"); codec && codec->type == JsonValue::Type::String) {
        if (codec->str == "h264") size_.codec = VideoCodec::H264;
        if (codec->str == "av1") size_.codec = VideoCodec::AV1;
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
        // Absent in an edit without cuts. Anything out of order drops the cuts, not the edit.
        const JsonValue *splits = e.Find("splits"), *removed = e.Find("removed");
        if (splits && splits->type == T::Array && removed && removed->type == T::Array &&
            removed->arr.size() == splits->arr.size() + 1) {
            bool ok = true;
            for (const JsonValue& s : splits->arr) {
                ok = ok && s.type == T::Number && std::isfinite(s.num) && s.num > (n.edit.splits.empty() ? 0.0 : n.edit.splits.back());
                n.edit.splits.push_back(s.num);
            }
            for (const JsonValue& r : removed->arr) n.edit.removed.push_back(r.type == T::Bool && r.b);
            if (!ok || n.edit.splits.empty()) n.edit.splits.clear(), n.edit.removed.clear();
        }
        // Absent at the recorded levels and for the whole picture.
        if (const JsonValue* gains = e.Find("gains"); gains && gains->type == T::Array)
            for (size_t i = 0; i < gains->arr.size() && i < 64; ++i)
                if (gains->arr[i].type == T::Number && std::isfinite(gains->arr[i].num)) n.edit.SetGain(i, static_cast<float>(gains->arr[i].num));
        if (const JsonValue* crop = e.Find("crop"); crop && crop->type == T::Array && crop->arr.size() == 5) {
            uint32_t v[5] = {};
            bool ok = true;
            for (size_t i = 0; i < 5; ++i) {
                const JsonValue& c = crop->arr[i];
                ok = ok && c.type == T::Number && c.num >= 0 && c.num <= 65536;
                if (ok) v[i] = static_cast<uint32_t>(c.num);
            }
            if (ok && v[0] >= 1 && v[0] <= 3) n.edit.crop = {static_cast<CropShape>(v[0]), v[1], v[2], v[3], v[4]};
        }
        entries_.push_back(std::move(n));
    }
}

std::optional<ClipEdit> ClipEdits::Find(const std::wstring& path) const {
    for (const Entry& e : entries_)
        if (SamePath(e.path, path)) return FileBytes(path) == e.bytes ? std::optional(e.edit) : std::nullopt;
    return std::nullopt;
}

bool ClipEdits::Has(const std::wstring& path, uint64_t bytes) const {
    return std::any_of(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.bytes == bytes && SamePath(e.path, path); });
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

void ClipEdits::SetSize(const SizeChoice& size) {
    Reload();
    if (size_ == size) return;
    size_ = size;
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
        if (!e.edit.splits.empty()) {
            JsonValue splits = JsonValue::MakeArray(), removed = JsonValue::MakeArray();
            for (double s : e.edit.splits) splits.arr.push_back(JsonValue::MakeNum(s));
            for (size_t i = 0; i < e.edit.Parts(); ++i) removed.arr.push_back(JsonValue::MakeBool(e.edit.Removed(i)));
            o.Set("splits", std::move(splits));
            o.Set("removed", std::move(removed));
        }
        if (!e.edit.gains.empty()) {
            JsonValue gains = JsonValue::MakeArray();
            for (float g : e.edit.gains) gains.arr.push_back(JsonValue::MakeNum(g));
            o.Set("gains", std::move(gains));
        }
        if (const ClipCrop& c = e.edit.crop; c.On()) {
            JsonValue crop = JsonValue::MakeArray();
            for (uint32_t v : {static_cast<uint32_t>(c.shape), c.x, c.y, c.w, c.h}) crop.arr.push_back(JsonValue::MakeNum(v));
            o.Set("crop", std::move(crop));
        }
        list.arr.push_back(std::move(o));
    }
    JsonValue root = JsonValue::MakeObject();
    root.Set("edits", std::move(list));
    if (size_.mb != SizeChoice{}.mb) root.Set("size_mb", JsonValue::MakeNum(size_.mb));
    if (size_.codec) root.Set("size_codec", JsonValue::MakeStr(*size_.codec == VideoCodec::AV1 ? "av1" : "h264"));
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
