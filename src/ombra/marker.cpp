#include "ombra/marker.h"

#include "ombra/i18n.h"
#include "ombra/json.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <utility>

namespace ombra {

namespace {

struct TypeInfo {
    MarkerType  type;
    const char* name;
    const char* title;
};
constexpr TypeInfo kTypes[] = {
    // Titles are English here (files, CLI); the UI translates them where it shows them.
    {MarkerType::kGeneric, "generic", N_("Marker")},       {MarkerType::kKill, "kill", N_("Kill")},
    {MarkerType::kDeath, "death", N_("Death")},            {MarkerType::kAssist, "assist", N_("Assist")},
    {MarkerType::kWin, "win", N_("Win")},                  {MarkerType::kLoss, "loss", N_("Loss")},
    {MarkerType::kObjective, "objective", N_("Objective")}, {MarkerType::kHighlight, "highlight", N_("Highlight")},
    {MarkerType::kRoundStart, "round_start", N_("Round start")}, {MarkerType::kRoundEnd, "round_end", N_("Round end")},
    {MarkerType::kClipSaved, "clip_saved", N_("Clip saved")},   {MarkerType::kGameStart, "game_start", N_("Game start")},
    {MarkerType::kGameEnd, "game_end", N_("Game end")},
};

const TypeInfo& InfoOf(MarkerType type) {
    for (const TypeInfo& t : kTypes)
        if (t.type == type) return t;
    return kTypes[0];
}

}  // namespace

const char* MarkerTypeName(MarkerType type) { return InfoOf(type).name; }

std::optional<MarkerType> ParseMarkerType(std::string_view name) {
    for (const TypeInfo& t : kTypes)
        if (name == t.name && !IsOmbraMarkerType(t.type)) return t.type;
    return std::nullopt;
}

std::optional<std::string> CleanMarkerLabel(std::string_view label) {
    std::string out;
    for (size_t i = 0; i < label.size();) {
        const auto b = static_cast<uint8_t>(label[i]);
        const size_t len = b < 0x80 ? 1 : (b & 0xE0) == 0xC0 ? 2 : (b & 0xF0) == 0xE0 ? 3 : (b & 0xF8) == 0xF0 ? 4 : 0;
        if (len == 0 || i + len > label.size()) return std::nullopt;
        for (size_t k = 1; k < len; ++k)
            if ((static_cast<uint8_t>(label[i + k]) & 0xC0) != 0x80) return std::nullopt;
        if (len == 1 && (b < 0x20 || b == 0x7F)) {  // control characters: a line break in a chapter
            i += 1;
            continue;
        }
        out.append(label.substr(i, len));
        i += len;
    }
    const size_t first = out.find_first_not_of(' ');
    if (first == std::string::npos) return std::string();
    out = out.substr(first, out.find_last_not_of(' ') - first + 1);
    size_t chars = 0;  // code points: every byte that isn't a continuation byte
    for (char c : out)
        if ((static_cast<uint8_t>(c) & 0xC0) != 0x80) ++chars;
    if (chars > kMarkerLabelMaxChars) return std::nullopt;
    return out;
}

std::string MarkerChapterTitle(const Marker& marker) {
    if (IsOmbraMarkerType(marker.type)) {
        std::string title = InfoOf(marker.type).title;
        if (!marker.label.empty()) title += " \xC2\xB7 " + marker.label;
        return title;
    }
    std::string title = marker.label.empty() ? InfoOf(marker.type).title : marker.label;
    if (!marker.owner.empty() && !marker.bundled) title += " \xC2\xB7 " + marker.owner;  // " · "
    return title;
}

// --- FileClock -----------------------------------------------------------------------------------

int64_t FileClock::TickQpc(const Anchor& a, uint64_t tick) const {
    return a.qpc + static_cast<int64_t>((tick - a.tick) * static_cast<uint64_t>(qpc_freq_) / fps_);
}

void FileClock::Add(int64_t qpc, uint64_t tick) {
    // A new anchor where this frame is more than half a frame off where the last anchor's rate
    // puts it: pacer jitter stays inside, a pause or a gap in the timeline doesn't.
    if (anchors_.empty() || tick < anchors_.back().tick ||
        std::llabs(qpc - TickQpc(anchors_.back(), tick)) > qpc_freq_ / fps_ / 2)
        anchors_.push_back({qpc, tick});
    last_qpc_  = qpc;
    last_tick_ = tick;
}

std::optional<uint64_t> FileClock::MsAt(int64_t qpc) const {
    if (anchors_.empty() || qpc < anchors_.front().qpc ||
        qpc > last_qpc_ + static_cast<int64_t>(kMarkerTrailSeconds * static_cast<double>(qpc_freq_)))
        return std::nullopt;
    auto next = std::upper_bound(anchors_.begin(), anchors_.end(), qpc,
                                 [](int64_t q, const Anchor& a) { return q < a.qpc; });
    const Anchor& a = *(next - 1);
    // A millisecond of slack: frames are a whole number of qpc ticks apart, so the Nth frame sits
    // a little before N / fps and would otherwise round down to the frame before it.
    uint64_t tick = a.tick + static_cast<uint64_t>((qpc - a.qpc + qpc_freq_ / 1000) * fps_ / qpc_freq_);
    // Never into the next anchor's span (that frame is after `qpc`) or past the last frame.
    if (next != anchors_.end()) tick = (std::min)(tick, next->tick - 1);
    tick = (std::min)(tick, last_tick_);
    return (tick - anchors_.front().tick) * 1000 / fps_;
}

std::optional<uint64_t> FileClock::MsAtOrFirst(int64_t qpc) const {
    if (!anchors_.empty() && qpc < anchors_.front().qpc &&
        anchors_.front().qpc - qpc <= static_cast<int64_t>(kMarkerTrailSeconds * static_cast<double>(qpc_freq_)))
        return 0;
    return MsAt(qpc);
}

MuxMarkers MarkersForFile(const std::vector<Marker>& markers, const FileClock& clock) {
    MuxMarkers out;
    JsonValue list = JsonValue::MakeArray();
    for (const Marker& m : markers) {
        const std::optional<uint64_t> ms = m.type == MarkerType::kGameStart ? clock.MsAtOrFirst(m.qpc) : clock.MsAt(m.qpc);
        if (!ms) continue;
        out.chapters.push_back({*ms, MarkerChapterTitle(m)});
        JsonValue item = JsonValue::MakeObject();
        item.Set("ms", JsonValue::MakeNum(static_cast<double>(*ms)));
        item.Set("kind", JsonValue::MakeStr(MarkerTypeName(m.type)));
        if (!m.label.empty()) item.Set("label", JsonValue::MakeStr(m.label));
        if (!m.owner.empty()) item.Set("app", JsonValue::MakeStr(m.owner));
        if (m.important) item.Set("important", JsonValue::MakeBool(true));
        if (m.bundled) item.Set("bundled", JsonValue::MakeBool(true));
        list.arr.push_back(std::move(item));
    }
    if (list.arr.empty()) return out;
    JsonValue root = JsonValue::MakeObject();
    root.Set("v", JsonValue::MakeNum(1));
    root.Set("markers", std::move(list));
    out.json = WriteJsonCompact(root);
    return out;
}

namespace {

// The tag's root and its marker list; false for a tag this build can't read (another version,
// malformed).
bool ParseMarkersTag(const std::string& json, JsonValue& root, const JsonValue*& list) {
    if (json.empty()) return false;
    try {
        root = ParseJson(json);
    } catch (const std::string&) {
        return false;
    }
    const JsonValue* v = root.Find("v");
    if (!v || v->type != JsonValue::Type::Number || v->num != 1) return false;
    list = root.Find("markers");
    return list && list->type == JsonValue::Type::Array;
}

// One tag item's type, label, app and flags. A kind this build doesn't know reads as generic.
Marker MarkerFromTagItem(const JsonValue& item) {
    Marker m;
    const auto text = [&](const char* key) {
        const JsonValue* f = item.Find(key);
        if (!f || f->type != JsonValue::Type::String) return std::string();
        return CleanMarkerLabel(f->str).value_or(std::string());
    };
    const std::string kind = text("kind");
    for (const TypeInfo& t : kTypes)
        if (kind == t.name) m.type = t.type;
    m.label = text("label");
    m.owner = text("app");
    const auto flag = [&](const char* key) {
        const JsonValue* f = item.Find(key);
        return f && f->type == JsonValue::Type::Bool && f->b;
    };
    m.important = flag("important");
    m.bundled   = flag("bundled");
    return m;
}

}  // namespace

const char* MarkerTypeTitle(MarkerType type) { return InfoOf(type).title; }

std::vector<FileMarker> ReadFileMarkers(const std::string& json) {
    std::vector<FileMarker> out;
    JsonValue root;
    const JsonValue* list = nullptr;
    if (!ParseMarkersTag(json, root, list)) return out;
    for (const JsonValue& item : list->arr) {
        const JsonValue* ms = item.Find("ms");
        if (!ms || ms->type != JsonValue::Type::Number || !(ms->num >= 0.0) || !std::isfinite(ms->num)) continue;
        Marker m = MarkerFromTagItem(item);
        out.push_back({ms->num / 1000.0, m.type, std::move(m.label), std::move(m.owner), m.important, m.bundled});
    }
    std::stable_sort(out.begin(), out.end(), [](const FileMarker& a, const FileMarker& b) { return a.at_s < b.at_s; });
    return out;
}

MuxMarkers CutFileMarkers(const std::string& json, double start_s, double end_s, uint32_t fps) {
    return CutFileMarkers(json, {{start_s, end_s, 0.0}}, fps);
}

MuxMarkers CutFileMarkers(const std::string& json, const std::vector<MarkerCut>& cuts, uint32_t fps) {
    MuxMarkers out;
    JsonValue root;
    const JsonValue* list = nullptr;
    if (!ParseMarkersTag(json, root, list)) return out;

    const double slack_ms = 500.0 / (fps ? fps : 1);
    JsonValue kept = JsonValue::MakeArray();
    for (const JsonValue& item : list->arr) {
        const JsonValue* ms = item.Find("ms");
        if (!ms || ms->type != JsonValue::Type::Number) continue;
        const auto cut = std::find_if(cuts.begin(), cuts.end(), [&](const MarkerCut& c) {
            return c.end_s > c.start_s && ms->num >= c.start_s * 1000.0 - slack_ms && ms->num < c.end_s * 1000.0 - slack_ms;
        });
        if (cut == cuts.end()) continue;
        const double   at     = (std::max)(0.0, ms->num - cut->start_s * 1000.0) + cut->out_s * 1000.0;
        const uint64_t new_ms = static_cast<uint64_t>(std::llround(at));

        // The chapter as MarkersForFile names it.
        out.chapters.push_back({new_ms, MarkerChapterTitle(MarkerFromTagItem(item))});

        JsonValue moved = item;
        moved.Set("ms", JsonValue::MakeNum(static_cast<double>(new_ms)));
        kept.arr.push_back(std::move(moved));
    }
    if (kept.arr.empty()) return out;
    root.Set("markers", std::move(kept));
    out.json = WriteJsonCompact(root);
    return out;
}

// --- MarkerTimeline ------------------------------------------------------------------------------

MarkerTimeline::Hold& MarkerTimeline::Hold::operator=(Hold&& other) noexcept {
    if (this != &other) {
        Reset();
        timeline_ = std::exchange(other.timeline_, nullptr);
        id_       = std::exchange(other.id_, 0);
    }
    return *this;
}

void MarkerTimeline::Hold::Reset() {
    if (timeline_) timeline_->Release(id_);
    timeline_ = nullptr;
    id_       = 0;
}

MarkerTimeline::AddResult MarkerTimeline::Add(Marker& marker, const std::string& app_key, int64_t oldest_qpc) {
    std::lock_guard<std::mutex> lock(mutex_);
    int64_t keep_from = oldest_qpc;
    for (const HoldRec& h : holds_) keep_from = (std::min)(keep_from, h.from_qpc);
    // The lead too: a file from that first frame on may still collect a marker just before it.
    if (keep_from > (std::numeric_limits<int64_t>::min)() + lead_qpc_) keep_from -= lead_qpc_;
    std::erase_if(entries_, [&](const Entry& e) { return e.marker.qpc < keep_from; });

    const auto mine = std::count_if(entries_.begin(), entries_.end(),
                                    [&](const Entry& e) { return e.app_key == app_key; });
    if (static_cast<size_t>(mine) >= kMarkersPerApp) return AddResult::kAppFull;
    if (entries_.size() >= kMarkersTotal) return AddResult::kFull;
    marker.id = next_id_++;
    // `at` puts a marker in the past, so keep the list in qpc order.
    auto at = std::upper_bound(entries_.begin(), entries_.end(), marker.qpc,
                               [](int64_t q, const Entry& e) { return q < e.marker.qpc; });
    entries_.insert(at, Entry{marker, app_key});
    return AddResult::kAdded;
}

MarkerTimeline::Hold MarkerTimeline::HoldFrom(int64_t from_qpc) {
    std::lock_guard<std::mutex> lock(mutex_);
    Hold hold;
    hold.timeline_ = this;
    hold.id_       = next_hold_++;
    holds_.push_back({hold.id_, from_qpc});
    return hold;
}

void MarkerTimeline::Release(uint64_t hold_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::erase_if(holds_, [&](const HoldRec& h) { return h.id == hold_id; });
}

std::vector<Marker> MarkerTimeline::Between(int64_t from_qpc, int64_t to_qpc) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Marker> out;
    for (const Entry& e : entries_)
        if (e.marker.qpc >= from_qpc && e.marker.qpc <= to_qpc) out.push_back(e.marker);
    return out;
}

std::vector<Marker> MarkerTimeline::ForFile(int64_t first_qpc, int64_t end_qpc, std::string_view file_app) const {
    const int64_t from_qpc = first_qpc - lead_qpc_;
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Marker> out;
    for (const Entry& e : entries_) {
        if (e.marker.qpc < from_qpc || e.marker.qpc > end_qpc) continue;
        const bool everyones = e.app_key == kOmbraMarkerKey || e.app_key == kUserMarkerKey;
        if (!file_app.empty() && !everyones && e.app_key != file_app) continue;  // another app's
        out.push_back(e.marker);
    }
    return out;
}

bool MarkerTimeline::Remove(uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::erase_if(entries_, [&](const Entry& e) { return e.marker.id == id; }) > 0;
}

size_t MarkerTimeline::Size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

// --- GameMarkers ---------------------------------------------------------------------------------

uint64_t GameMarkers::Place(MarkerType type, int64_t qpc, int64_t oldest_qpc) {
    Marker m;
    m.qpc   = qpc;
    m.type  = type;
    m.label = game_;
    m.owner = kOmbraMarkerOwner;
    return timeline_.Add(m, kOmbraMarkerKey, oldest_qpc) == MarkerTimeline::AddResult::kAdded ? m.id : 0;
}

void GameMarkers::End(int64_t qpc, int64_t oldest_qpc) {
    if (qpc - start_qpc_ < Seconds(kGameMarkerMinSeconds)) {
        // Too short to be a session: take its start back, and nothing for it to rejoin.
        if (start_id_) timeline_.Remove(start_id_);
        game_.clear();
        start_id_ = 0;
        return;
    }
    end_id_  = Place(MarkerType::kGameEnd, qpc, oldest_qpc);
    end_qpc_ = qpc;
    ended_   = true;
}

void GameMarkers::Update(const std::string& name, int64_t qpc, int64_t oldest_qpc) {
    if (!game_.empty() && !ended_) {
        if (name == game_) return;  // the same game under another exe (client to match)
        End(qpc, oldest_qpc);
    }
    if (name.empty()) return;
    if (ended_ && name == game_ && qpc - end_qpc_ <= Seconds(kGameMarkerJoinSeconds)) {
        if (end_id_) timeline_.Remove(end_id_);
        ended_  = false;
        end_id_ = 0;
        return;
    }
    game_      = name;
    ended_     = false;
    end_id_    = 0;
    start_qpc_ = qpc;
    start_id_  = Place(MarkerType::kGameStart, qpc, oldest_qpc);
}

}  // namespace ombra
