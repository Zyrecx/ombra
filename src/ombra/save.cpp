#include "ombra/save.h"


#include "ombra/controller.h"
#include "ombra/crash_upload.h"
#include "ombra/events.h"
#include "ombra/log.h"
#include "ombra/marker.h"
#include "ombra/mux.h"
#include "ombra/ring.h"
#include "ombra/supervisor.h"
#include "ombra/telemetry.h"
#include "ombra/util.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace ombra {

SYSTEMTIME LocalTimeAtQpc(int64_t qpc) {
    const int64_t now_qpc = QpcNow();
    const int64_t freq    = QpcFrequency();
    FILETIME ft{};
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER t{};
    t.LowPart  = ft.dwLowDateTime;
    t.HighPart = ft.dwHighDateTime;
    const int64_t ago_ticks = now_qpc - qpc;
    if (ago_ticks >= 0 && ago_ticks <= 600 * freq)
        t.QuadPart -= static_cast<uint64_t>(ago_ticks * 10000000 / freq);
    FILETIME utc{t.LowPart, t.HighPart};
    SYSTEMTIME st_utc{}, st{};
    FileTimeToSystemTime(&utc, &st_utc);
    SystemTimeToTzSpecificLocalTime(nullptr, &st_utc, &st);
    return st;
}

namespace {

// Filled in by DoSaveImpl and folded into DoSave's telemetry event, so a real save leaves numbers
// behind instead of a guess about where its time and memory go. Summed over a save's parts.
struct SaveTiming {
    int64_t audio_ms             = 0;  // collecting the hub's encoded frames (and the last few ms)
    int64_t mux_ms               = 0;  // ring -> file, one AU at a time: a large mux_ms with a
                                         // small output_mb points at the disk
    int64_t pin_ms               = 0;  // Pin to Unpin: how long eviction was held back
    double  output_mb            = 0;
    bool    have_output_mb       = false;
    double  private_mb_delta_mux = 0;  // private bytes halfway through the mux minus before it; the largest growth
    const char* codec            = "";  // the newest part's, i.e. what the file holds
};

// How soon a user saves again after a failed save, at the latest: a file whose footage is gone from
// the window by then isn't worth offering.
constexpr double kRetryPressSeconds = 10.0;

// Footage without a break: one segment of the ring.
struct Stretch {
    RingPin  pin;             // Aus() stays readable after it lets go
    uint64_t first_tick = 0;  // its first frame's tick in the file (each segment counts from its own start)
    uint64_t TickOf(const AuDescriptor& d) const { return first_tick + (d.index - pin.front().index); }
};

// What a save writes as its own file: one stretch, or several of the same format, with the last
// frame held over the break between two.
struct SavePiece {
    std::vector<Stretch>                 stretches;
    std::shared_ptr<const SegmentParams> segment;
    uint32_t                             fps     = 0;
    int64_t                              end_qpc = 0;  // where its audio stops
    int64_t                              markers_end_qpc = 0;  // the same, or the press for the last piece
    size_t                               bytes   = 0;
    double                               seconds = 0;  // the file's length
    double                               footage = 0;  // seconds of it recorded, without the breaks
    std::vector<MuxAudioTrack>           audio;
    int64_t StartQpc() const { return stretches.front().pin.front().qpc; }
};

// One video track has one set of decoder parameters, so only equal ones share a file.
bool SameFormat(const SegmentParams& a, const SegmentParams& b) {
    return a.codec == b.codec && a.codec_header == b.codec_header && a.width == b.width && a.height == b.height &&
           a.picture_width == b.picture_width && a.picture_height == b.picture_height;
}

// The footage of [t_start_min, t_end) still in the ring, oldest first: one piece, or several when an
// interruption (BarrierKind::kInterruption) changed the stream's format, as another GPU's encoder
// does. A piece with under kMinClipSeconds of footage is left out.
std::vector<SavePiece> TakePieces(SaveContext* ctx, int64_t t_start_min, int64_t t_end) {
    // Nothing before Instant Replay's floor (ApplyReplayReach): from the first keyframe after it.
    const int64_t replay_floor = ctx->replay_floor_qpc.load(std::memory_order_acquire);
    const bool    floored      = replay_floor > t_start_min;
    std::vector<RingPin> pins = ctx->ring->PinSegments(floored ? replay_floor : t_start_min, t_end,
                                                       /*covering=*/!floored, TruncateFloor::kRespect);
    std::vector<SavePiece> pieces;
    for (RingPin& pin : pins) {
        std::shared_ptr<const SegmentParams> segment = pin.Params();
        if (!segment) {
            auto live = ctx->supervisor->CurrentParams();
            auto fallback = std::make_shared<SegmentParams>();
            fallback->codec_header = std::move(live.codec_header);
            fallback->codec        = live.codec;
            fallback->width   = live.width;
            fallback->height  = live.height;
            segment = fallback;
        }
        // The pinned footage's rate, not the live one: a frame-rate change with Instant Replay off keeps
        // the old footage, which at the new rate would play at the wrong speed and lose its audio sync.
        const uint32_t fps = segment->fps ? segment->fps : ctx->fps.load();
        // A short stay in another format is left out, so what's on either side of it can share a file.
        while (!pieces.empty() && pieces.back().footage < kMinClipSeconds &&
               !(pieces.back().fps == fps && SameFormat(*pieces.back().segment, *segment)))
            pieces.pop_back();
        uint64_t first_tick = 0;
        if (!pieces.empty() && pieces.back().fps == fps && SameFormat(*pieces.back().segment, *segment)) {
            // As many ticks on as the break lasted: the picture holds, the sound goes on in time.
            const Stretch&      before = pieces.back().stretches.back();
            const AuDescriptor& last   = before.pin.back();
            const int64_t       gap    = (pin.front().qpc - last.qpc) * fps + QpcFrequency() / 2;
            first_tick = before.TickOf(last) + static_cast<uint64_t>((std::max)(gap / QpcFrequency(), int64_t{1}));
        } else {
            pieces.emplace_back();
            pieces.back().segment = segment;
            pieces.back().fps     = fps;
        }
        SavePiece& piece = pieces.back();
        // Its sound stops with its picture, not at the cut (when a fault was noticed, seconds after the
        // last frame) nor at the press, which can come while recording is down.
        piece.end_qpc = piece.markers_end_qpc = (std::min)(t_end, pin.back().qpc + QpcFrequency() / fps);
        for (const AuDescriptor& d : pin) piece.bytes += d.length;
        piece.stretches.push_back({std::move(pin), first_tick});
        // By ticks, not samples: an overloaded encoder's skipped ticks are held frames, so 40 samples can
        // span 2 s at 60 fps.
        const Stretch& newest = piece.stretches.back();
        const uint64_t end_tick = newest.TickOf(newest.pin.back()) + 1;
        piece.seconds = static_cast<double>(end_tick) / fps;
        piece.footage += static_cast<double>(end_tick - newest.first_tick) / fps;
    }
    std::erase_if(pieces, [](const SavePiece& p) { return p.footage < kMinClipSeconds; });
    // A marker placed just before the press runs ahead of the newest frame: FileClock puts it on that
    // frame, or leaves it out when the footage stopped long before.
    if (!pieces.empty()) pieces.back().markers_end_qpc = t_end;
    return pieces;
}

// `part` 1 on: "<name> part N.mp4", as a cut recording's files are named.
std::wstring PartPath(const std::wstring& path, size_t part) {
    const std::filesystem::path file(path);
    const std::wstring name =
        file.stem().wstring() + L" part " + std::to_wstring(part) + file.extension().wstring();
    return (file.parent_path() / name).wstring();
}

// Muxes one piece to `path` and lets go of its footage. Adds to `timing`.
bool WritePiece(SaveContext* ctx, SavePiece& piece, const std::wstring& path, SaveTiming& timing, bool& footage_gone) {
    const SegmentParams& segment = *piece.segment;
    size_t count = 0;
    for (const Stretch& s : piece.stretches) count += s.pin.size();

    // Each AU is read out of the pinned ring and written before the next one is read, and the pin
    // is released behind the writer (RingPin::ReleaseThrough), so a save holds one AU in memory and
    // holds back eviction only by as much as the disk lags the encoder. A disk that stalls past
    // the ring's headroom breaks the pin and fails this save, never the engine (Ring::Append).
    uint32_t keyframes = 0;
    std::vector<MuxVideoSample> samples;
    samples.reserve(count);
    FileClock clock(QpcFrequency(), piece.fps);
    for (const Stretch& s : piece.stretches) {
        for (const AuDescriptor& d : s.pin) {
            samples.push_back({d.is_keyframe, s.TickOf(d)});
            clock.Add(d.qpc, s.TickOf(d));
            if (d.is_keyframe) ++keyframes;
        }
    }

    double private_mb_before_mux = 0, private_mb_mid_mux = 0, ws_mb_unused = 0;
    GetProcessRssMb(ws_mb_unused, private_mb_before_mux);
    bool pin_broken = false;
    size_t stretch = 0, stretch_start = 0;  // where sample `i` is; the mux reads them in order
    auto read = [&](size_t i, std::vector<uint8_t>& out) {
        if (i - stretch_start == piece.stretches[stretch].pin.size()) {
            piece.stretches[stretch].pin.Unpin();
            stretch_start = i;
            ++stretch;
        }
        RingPin&     pin = piece.stretches[stretch].pin;
        const size_t k   = i - stretch_start;
        if (k > 0) pin.ReleaseThrough(pin[k - 1]);
        if (!pin.ReadInto(pin[k], out)) {
            pin_broken = true;
            return false;
        }
        // The last AU is copied out: the mux's finalize must not hold back eviction.
        if (i + 1 == count) pin.ReleaseThrough(pin[k]);
        if (i == count / 2) GetProcessRssMb(ws_mb_unused, private_mb_mid_mux);
        return true;
    };

    const auto mux_started = std::chrono::steady_clock::now();
    timing.codec = VideoCodecName(segment.codec);
    // Still in the timeline: DoSaveImpl holds the window's. A replay save is the user's: every app's.
    const MuxMarkers markers =
        ctx->markers ? MarkersForFile(ctx->markers->ForFile(piece.StartQpc(), piece.markers_end_qpc), clock) : MuxMarkers{};
    const bool ok = MuxWriteMp4(path, segment.codec_header, segment.width, segment.height, piece.fps,
                                samples, read, piece.audio, segment.codec, 1,
                                {segment.picture_width, segment.picture_height}, markers);
    const auto mux_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - mux_started).count();
    for (Stretch& s : piece.stretches) s.pin.Unpin();
    footage_gone |= pin_broken;
    if (pin_broken)
        Log::Error("save: the footage this save was writing is gone: the disk fell behind the encoder by more "
                   "than the ring's headroom, or the buffer's drive was removed (after writing for %lld ms)",
                   static_cast<long long>(mux_ms));

    WIN32_FILE_ATTRIBUTE_DATA file_info{};
    const bool have_file_size = ok && GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &file_info);
    const double output_mb = have_file_size
        ? static_cast<double>((static_cast<uint64_t>(file_info.nFileSizeHigh) << 32) | file_info.nFileSizeLow) /
              (1024.0 * 1024.0)
        : 0.0;

    std::printf("  access units     %zu  (target ~%.0f for a %.1fs buffer)\n", count,
                ctx->buffer_seconds * piece.fps, ctx->buffer_seconds);
    std::printf("  bytes            %.2f MB (Annex-B, pre-mux)\n",
                static_cast<double>(piece.bytes) / (1024.0 * 1024.0));
    std::printf("  keyframes        %u\n", keyframes);
    std::printf("  segment          %ux%u  (%zu-byte SPS/PPS from the pinned segment)\n",
                segment.width, segment.height, segment.codec_header.size());
    std::printf("  audio frames     %zu%s\n", piece.audio.empty() ? size_t{0} : piece.audio[0].frames.size(),
                piece.audio.empty() ? " (no audio track written)" : "");
    std::printf("  mux+write        %lld ms%s\n", static_cast<long long>(mux_ms),
                have_file_size ? "" : " (output size unavailable)");
    if (have_file_size) std::printf("  output size      %.2f MB\n", output_mb);
    std::printf("  private bytes    %.1f MB before mux, %+.1f MB halfway through\n",
                private_mb_before_mux, private_mb_mid_mux - private_mb_before_mux);
    std::printf("  mux              %s\n", ok           ? "ok"
                                             : pin_broken ? "FAILED — the ring overwrote the footage"
                                                          : "FAILED — could not write output file");
    std::wprintf(L"  output           %s\n\n", path.c_str());

    timing.mux_ms += mux_ms;
    timing.output_mb += output_mb;
    timing.have_output_mb |= have_file_size;
    timing.private_mb_delta_mux = (std::max)(timing.private_mb_delta_mux, private_mb_mid_mux - private_mb_before_mux);
    if (!ok)
        crash_upload::ReportError(crash_upload::ErrorKind::Save, pin_broken ? "footage_evicted" : "write_failed", "",
                                  pin_broken ? "footage gone before the save finished" : "couldn't write the clip");
    return ok;
}

// `group_folder_name`, when non-null, names a subfolder (already fully formatted -- game/date/time,
// no extension) that this save's files belong inside, alongside every other monitor's from the
// same action. SaveReplay formats it once so workers scheduled across a second boundary still
// write into the same folder.
ReplaySaveResult DoSaveImpl(SaveContext* ctx, int64_t t_end, const std::wstring* group_folder_name,
                            SaveTiming& timing) {
    ComInit com;
    ReplaySaveResult result;
    const auto pinned_at = std::chrono::steady_clock::now();
    const int64_t window_start = t_end - static_cast<int64_t>(ctx->buffer_seconds * QpcFrequency());
    std::vector<SavePiece> pieces = TakePieces(ctx, window_start, t_end);
    // Before the truncate cut below: a skipped save must not cut the next one short.
    if (pieces.empty()) {
        std::printf("\n  save            skipped — under %.1f s of footage\n", kMinClipSeconds);
        result.outcome = SaveOutcome::kNothingNew;
        return result;
    }
    result.parts = static_cast<uint32_t>(pieces.size());
    size_t breaks = 0;
    for (const SavePiece& piece : pieces) breaks += piece.stretches.size() - 1;
    if (breaks || pieces.size() > 1)
        Log::Info("save: recording was interrupted: files=%zu breaks_held=%zu", pieces.size(), breaks);

    // The pins keep the ring's reach, not the timeline's: a marker added during the disk checks
    // below prunes by the reach of every ring, so hold ours until they're collected.
    MarkerTimeline::Hold marker_hold =
        ctx->markers ? ctx->markers->HoldFrom(pieces.front().StartQpc()) : MarkerTimeline::Hold{};

    // Finished AAC frames from the hub (audio_tracks.h), trimmed to each piece. Starts at its first
    // video frame so audio and video share time zero. All of it before the first mux: the hub
    // doesn't wait for a slow disk.
    const auto audio_started = std::chrono::steady_clock::now();
    size_t     total_bytes   = 0;
    for (SavePiece& piece : pieces) {
        if (ctx->audio) piece.audio = ctx->audio->Collect(piece.StartQpc(), piece.end_qpc);
        total_bytes += piece.bytes;
    }
    timing.audio_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - audio_started).count();

    ctx->save_count.fetch_add(1);
    std::string overlap_policy;
    {
        std::lock_guard<std::mutex> lock(LiveConfigMutex());
        overlap_policy = ctx->save_overlap_policy;
    }

    // Decided here, before the mux: past this point the pin has let go of what it wrote, so a retry
    // elsewhere couldn't be whole. One folder for every part, with room for them all.
    const ClipDestination dest = PickClipPath(ctx, t_end, group_folder_name, L"", ClipRoomNeeded(total_bytes), "save");
    if (dest.path.empty()) {
        Log::Error("save: not saved, the footage stays in the buffer for a retry");
        ReportNoRoom(dest, "no_room", "save folder can't take the clip");
        result.outcome     = SaveOutcome::kFailed;
        result.retry_helps = false;  // still no room then
        return result;
    }
    result.fell_back   = dest.fell_back;
    result.last_resort = dest.last_resort;

    // A part that fails doesn't stop the next one: its footage is still whole.
    for (size_t i = 0; i < pieces.size(); ++i) {
        std::wstring          path = dest.path;
        std::shared_ptr<void> reservation;
        if (pieces.size() > 1) {
            path = PartPath(dest.path, i + 1);
            // A fixed name reserves nothing and is overwritten. By the count: the token holds no pointer.
            if (dest.reservation.use_count() > 0) reservation = ReserveClipName(path, L".mp4");
        }
        bool footage_gone = false;
        if (!WritePiece(ctx, pieces[i], path, timing, footage_gone)) {
            // A second press reaches back as far from its own time: a part about to leave isn't in it.
            const int64_t left = pieces[i].end_qpc - window_start;
            if (footage_gone || left < static_cast<int64_t>(kRetryPressSeconds * QpcFrequency())) result.retry_helps = false;
            continue;
        }
        result.seconds += pieces[i].seconds;
        result.paths.push_back(std::move(path));
    }
    timing.pin_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - pinned_at).count();

    const bool ok  = result.paths.size() == pieces.size();
    result.outcome = ok ? SaveOutcome::kSaved : SaveOutcome::kFailed;
    // Only a save written whole cuts the next one short: after a failure (a full disk) the footage is
    // still in the ring for a retry.
    if (ok && overlap_policy == "truncate") {
        // Where the last part ends, not t_end: newer footage too short for a part is the next save's.
        const int64_t cut = pieces.back().end_qpc;
        ctx->ring->Truncate(cut);  // audio follows the video floor, so it needs no cut
        Log::Info("save.overlap_policy=truncate: cut at %lld", static_cast<long long>(cut));
    }
    if (!result.paths.empty()) {
        result.path = result.paths.front();
        std::lock_guard<std::mutex> lock(ctx->last_save_mutex);
        ctx->last_save_path = result.paths.back();
        ctx->last_save_qpc  = t_end;
    }
    return result;
}

// Names a save or clip has picked but may not have created yet: a clip's file only appears when its
// thread opens it, so a second clip or a hotkey save in the same second would pick the same name.
std::mutex& ReservedNamesMutex() {
    static std::mutex m;
    return m;
}
std::vector<std::wstring>& ReservedNames() {
    static std::vector<std::wstring> names;
    return names;
}

bool SamePath(const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) == 0; }

// Moves `full` (ending in `ext`) to the first name neither on disk nor reserved, `_001` on, and
// reserves it until the returned token is destroyed.
std::shared_ptr<void> ReserveFreeName(std::wstring& full, const std::wstring& ext) {
    std::lock_guard<std::mutex> lock(ReservedNamesMutex());
    auto& names = ReservedNames();
    const auto taken = [&](const std::wstring& p) {
        return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES ||
               std::any_of(names.begin(), names.end(), [&](const std::wstring& n) { return SamePath(n, p); });
    };
    if (taken(full)) {
        const std::wstring base = full.substr(0, full.size() - ext.size());
        for (int i = 1;; ++i) {
            wchar_t suffix[16];
            swprintf_s(suffix, L"_%03d", i);
            std::wstring candidate = base + suffix + ext;
            if (!taken(candidate)) {
                full = std::move(candidate);
                break;
            }
        }
    }
    names.push_back(full);
    return std::shared_ptr<void>(nullptr, [name = full](void*) {
        std::lock_guard<std::mutex> lock(ReservedNamesMutex());
        auto& names = ReservedNames();
        const auto it = std::find_if(names.begin(), names.end(), [&](const std::wstring& n) { return SamePath(n, name); });
        if (it != names.end()) names.erase(it);
    });
}

}  // namespace

std::shared_ptr<void> ReserveClipName(std::wstring& full, const std::wstring& ext) {
    return ReserveFreeName(full, ext);
}

std::wstring ClipTitleForName(const std::wstring& title) {
    std::wstring name = SanitizeFileName(title);
    if (name.size() > 64) {
        name.resize(64);
        if (IS_HIGH_SURROGATE(name.back())) name.pop_back();  // never half an emoji
    }
    while (!name.empty() && (name.back() == L' ' || name.back() == L'.')) name.pop_back();
    return name;
}

void RetitleClips(std::vector<std::wstring>& paths, bool folder, const std::wstring& from, const std::wstring& to) {
    const std::wstring old_title = ClipTitleForName(from), new_title = ClipTitleForName(to);
    if (new_title.empty() || new_title == old_title) return;
    const std::wstring old_suffix = old_title.empty() ? L"" : L" - " + old_title;
    // `name` without its old title (and the `_001` that kept that name free), with the new one.
    const auto retitled = [&](std::wstring name) {
        if (!old_suffix.empty()) {
            const size_t at = name.rfind(old_suffix);
            if (at != std::wstring::npos) name.resize(at);
        }
        return name + L" - " + new_title;
    };
    const std::wstring ext = folder ? L"" : L".mp4";
    std::vector<bool>  done(paths.size());
    for (size_t i = 0; i < paths.size(); ++i) {
        if (done[i]) continue;
        const size_t slash = paths[i].find_last_of(L"\\/");
        if (slash == std::wstring::npos) continue;
        const std::wstring from_path = folder ? paths[i].substr(0, slash) : paths[i];
        const size_t       parent    = from_path.find_last_of(L"\\/");
        if (parent == std::wstring::npos) continue;
        const std::wstring stem = from_path.substr(parent + 1, from_path.size() - ext.size() - parent - 1);
        std::wstring       to_path = from_path.substr(0, parent + 1) + retitled(stem) + ext;
        // Only the case differs: the name is taken by the clip itself.
        const bool same     = SamePath(from_path, to_path);
        const auto reserved = same ? nullptr : ReserveClipName(to_path, ext);
        // The clips this move takes along: every one in the folder, or the one file.
        std::vector<size_t> own;
        for (size_t k = i; k < paths.size(); ++k)
            if (k == i || (folder && paths[k].find_last_of(L"\\/") == from_path.size() &&
                           SamePath(paths[k].substr(0, from_path.size()), from_path)))
                own.push_back(k);
        for (const size_t k : own) done[k] = true;
        const auto new_path = [&](size_t k) { return to_path + paths[k].substr(from_path.size()); };
        DWORD error = 0;
        if (!folder || same) {
            if (!MoveFileW(from_path.c_str(), to_path.c_str())) error = GetLastError();
        } else if (!CreateDirectoryW(to_path.c_str(), nullptr)) {
            error = GetLastError();
        } else {
            // File by file: a save of the same second may share the old folder, and stays there.
            size_t moved = 0;
            while (moved < own.size() && MoveFileW(paths[own[moved]].c_str(), new_path(own[moved]).c_str())) ++moved;
            if (moved < own.size()) {
                error = GetLastError();
                while (moved-- > 0)
                    if (!MoveFileW(new_path(own[moved]).c_str(), paths[own[moved]].c_str())) paths[own[moved]] = new_path(own[moved]);
            }
            RemoveDirectoryW((error ? to_path : from_path).c_str());  // only when empty
        }
        if (error) {
            Log::Warn("save: \"%ls\" keeps its name, renaming it to \"%ls\" failed (err=%lu)", from_path.c_str(),
                      to_path.c_str(), error);
            continue;
        }
        for (const size_t k : own) paths[k] = folder ? new_path(k) : to_path;
    }
}

static std::string FreeMb(const FolderCheck& check) {
    return check.free_bytes == UINT64_MAX ? "unknown" : std::to_string(check.free_bytes >> 20);
}

ClipDestination PickClipPath(SaveContext* ctx, int64_t t_end, const std::wstring* group_folder_name,
                             const std::wstring& title, uint64_t room_needed, const char* log_tag) {
    // Copied once: a settings Save can replace these while a save runs on its own thread.
    std::string output_root, output_filename;
    bool per_game_folders = false;
    {
        std::lock_guard<std::mutex> lock(LiveConfigMutex());
        output_root = ctx->output_root;
        output_filename = ctx->output_filename;
        per_game_folders = ctx->per_game_folders;
    }
    const bool templated = (ctx->out_path == L"out\\ombra.mp4");
    // Always .mp4, whether or not the filename template already ends in it.
    const std::wstring ext = L".mp4";
    // The clip's full path under `root_dir`, reserved in `reservation`. A templated name never
    // overwrites an earlier clip: the check runs on the final name (it used to run before the
    // extension, so a save overwrote its predecessor) and takes the first free suffix, so suffixes
    // left by an earlier run are skipped.
    auto templated_path = [&](std::wstring root_dir, std::shared_ptr<void>& reservation) {
        std::wstring game_name = (ctx->controller) ? ctx->controller->CurrentGameFolder() : L"";
        if (per_game_folders && !game_name.empty()) {
            root_dir += L"\\" + game_name;
        }

        std::wstring fn;
        if (group_folder_name && !group_folder_name->empty()) {
            // N>1 monitors: one subfolder per save event (named like a normal single-monitor
            // save filename would be, minus the extension), each monitor's file inside named by
            // its label ("DISPLAY1.mp4", "Primary.mp4", ...) instead of a flat filename with
            // {monitor_suffix} appended -- easier to browse "one save, N files" as a unit than N
            // look-alike filenames sharing one folder.
            root_dir += L"\\" + *group_folder_name;
            fn = (ctx->monitor_label.empty() ? L"capture" : ctx->monitor_label) + L".mp4";
        } else {
            const SYSTEMTIME pressed = LocalTimeAtQpc(t_end);
            fn = SanitizeFileName(FormatFilename(
                output_filename.empty() ? "{game} {date} {time}{monitor_suffix}" : output_filename,
                game_name, ctx->monitor_suffix, &pressed));
            const std::wstring titled = ClipTitleForName(title);
            if (!titled.empty()) {
                // The template may already end in the extension: the title goes before it.
                if (fn.size() >= ext.size() && _wcsicmp(fn.c_str() + fn.size() - ext.size(), ext.c_str()) == 0)
                    fn.resize(fn.size() - ext.size());
                fn += L" - " + titled;
            }
        }
        std::wstring full = WithContainerExtension(root_dir + L"\\" + fn, ext);
        reservation = ReserveFreeName(full, ext);
        return full;
    };
    const std::wstring root = ResolveOutputRoot(output_root);
    ClipDestination dest;
    dest.path = templated ? templated_path(root, dest.reservation) : WithContainerExtension(ctx->out_path, ext);
    const FolderCheck main = CheckFolder(dest.path, room_needed);
    if (main.refusal.empty()) return dest;

    const bool has_fallback     = templated && !ctx->fallback_root.empty();
    const bool fallback_is_main = has_fallback && _wcsicmp(ctx->fallback_root.c_str(), root.c_str()) == 0;
    const bool can_fall_back    = has_fallback && !fallback_is_main;
    std::wstring elsewhere;
    std::shared_ptr<void> elsewhere_reservation;
    FolderCheck           fallback;
    if (can_fall_back) {
        elsewhere = templated_path(ctx->fallback_root, elsewhere_reservation);
        fallback  = CheckFolder(elsewhere, room_needed);
        if (!fallback.refusal.empty()) elsewhere.clear();
    }
    const bool refused = elsewhere.empty();
    if (refused) {
        dest.main             = main;
        dest.fallback         = fallback;
        dest.fallback_is_main = fallback_is_main;
        dest.needed_bytes     = room_needed;
        Log::Error("%s: \"%ls\" can't take this clip (%s %lu, %s MB free, %llu MB needed; fallback: %s)", log_tag,
                   dest.path.c_str(), main.refusal.c_str(), main.error, FreeMb(main).c_str(),
                   static_cast<unsigned long long>(room_needed >> 20),
                   can_fall_back ? fallback.refusal.c_str() : fallback_is_main ? "same folder" : "none");
        if (templated && ctx->last_resorts) {
            for (const std::wstring& dir : ctx->last_resorts(room_needed)) {
                if (_wcsicmp(dir.c_str(), root.c_str()) == 0 || _wcsicmp(dir.c_str(), ctx->fallback_root.c_str()) == 0)
                    continue;  // it has just refused
                std::wstring path = templated_path(dir, elsewhere_reservation);
                if (!CheckFolder(path, room_needed).refusal.empty()) continue;
                elsewhere        = std::move(path);
                dest.last_resort = {dir, RefusalOf(main)};
                RememberLastResortDir(dir);
                break;
            }
        }
        if (elsewhere.empty()) {
            dest.path.clear();
            dest.reservation.reset();
            return dest;
        }
    }
    Log::Warn("%s: \"%ls\" can't take this clip (drive missing, disk full or read-only); writing \"%ls\"",
              log_tag, dest.path.c_str(), elsewhere.c_str());
    dest.path        = std::move(elsewhere);
    dest.reservation = std::move(elsewhere_reservation);
    dest.fell_back   = true;
    // The clip is safe, but both usual folders refusing it is still a fault to hear about.
    if (refused && RefusalOf(can_fall_back ? fallback : main) != FolderRefusal::kFull)
        ReportNoRoom(dest, "last_resort", "clip folders refused, saved to a drive's root");
    return dest;
}

void ReportNoRoom(const ClipDestination& dest, const char* code, const char* detail) {
    // Sizes in whole MB: enough to tell a full disk from a missing or read-only folder.
    crash_upload::ErrorContext context = {{"refusal", dest.main.refusal},
                                          {"free_mb", FreeMb(dest.main)},
                                          {"needed_mb", std::to_string(dest.needed_bytes >> 20)}};
    if (dest.main.error) context.push_back({"error", std::to_string(dest.main.error)});
    for (auto& pair : FolderRefusalContext(dest.main)) context.push_back(std::move(pair));
    if (dest.fallback.refusal.empty()) {
        context.push_back({"fallback", dest.fallback_is_main ? "same_folder" : "none"});
    } else {
        context.push_back({"fallback", dest.fallback.refusal});
        context.push_back({"fallback_free_mb", FreeMb(dest.fallback)});
        if (dest.fallback.error) context.push_back({"fallback_error", std::to_string(dest.fallback.error)});
    }
    crash_upload::ReportError(crash_upload::ErrorKind::Save, code, "", detail, std::nullopt, context);
}

std::wstring WithContainerExtension(const std::wstring& path, const std::wstring& ext) {
    const size_t name_start = path.find_last_of(L"\\/") == std::wstring::npos ? 0 : path.find_last_of(L"\\/") + 1;
    if (path.size() >= name_start + 4) {
        std::wstring tail = path.substr(path.size() - 4);
        for (auto& c : tail) c = static_cast<wchar_t>(towlower(c));
        if (tail == L".mp4") return path.substr(0, path.size() - 4) + ext;
    }
    return path + ext;
}

std::wstring SanitizeFileName(std::wstring name) {
    for (auto& c : name) {
        if (c < 0x20 || wcschr(L"<>:\"/\\|?*", c)) c = L'_';
    }
    return name;
}

const char* SaveOutcomeName(SaveOutcome outcome) {
    switch (outcome) {
        case SaveOutcome::kSaved:      return "saved";
        case SaveOutcome::kNothingNew: return "nothing_new";
        case SaveOutcome::kFailed:     return "failed";
        case SaveOutcome::kBusy:       return "busy";
    }
    return "failed";
}

// Every save goes through here so each one leaves a telemetry event with its duration and result.
ReplaySaveResult DoSave(SaveContext* ctx, int64_t t_end, const std::wstring* group_folder_name) {
    struct ReleaseFlight {
        SaveContext* ctx;
        ~ReleaseFlight() { ctx->save_in_flight.store(false, std::memory_order_release); }
    } release{ctx};
    const auto        started = std::chrono::steady_clock::now();
    SaveTiming         timing;
    ReplaySaveResult   result  = DoSaveImpl(ctx, t_end, group_folder_name, timing);
    const SaveOutcome  outcome = result.outcome;
    if (Telemetry::Enabled()) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - started).count();
        const char* event = outcome == SaveOutcome::kSaved      ? "save"
                            : outcome == SaveOutcome::kNothingNew ? "save_skipped"
                                                                  : "save_failed";
        Telemetry::Event(event,
                         "duration_ms=%lld audio_ms=%lld mux_ms=%lld pin_ms=%lld output_mb=%.2f "
                         "private_mb_delta_mux=%+.1f monitor=%s codec=%s buffer_s=%.0f clip_s=%.1f files=%zu fell_back=%d path=%s",
                         static_cast<long long>(ms), static_cast<long long>(timing.audio_ms),
                         static_cast<long long>(timing.mux_ms), static_cast<long long>(timing.pin_ms),
                         // -1.00 means the output size lookup failed (e.g. the save itself failed),
                         // not a zero-byte file.
                         timing.have_output_mb ? timing.output_mb : -1.0,
                         timing.private_mb_delta_mux,
                         NarrowUtf8(ctx->monitor_label).c_str(), timing.codec,
                         ctx->buffer_seconds, result.seconds, result.paths.size(), result.fell_back ? 1 : 0,
                         NarrowUtf8(result.path).c_str());
    }
    return result;
}

RecordingDown RecordingDownNow(const std::vector<SaveContext*>& contexts) {
    std::vector<DisplayState> displays;
    std::string primary;  // the main display's device, asked for only once one is down
    for (const SaveContext* ctx : contexts) {
        if (!ctx->supervisor) continue;
        DisplayState d;
        d.waiting = ctx->supervisor->WaitingForTarget();
        d.outage  = ctx->supervisor->CurrentOutage();
        if (d.outage) {
            if (primary.empty()) {
                MONITORINFOEXW info{};
                info.cbSize = sizeof(info);
                if (GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &info))
                    primary = NarrowUtf8(info.szDevice);
            }
            const std::string& device = ctx->monitor_device;
            constexpr std::string_view kPrefix = "\\\\.\\DISPLAY";
            d.primary = device == "primary" || device == primary;
            if (device.starts_with(kPrefix))
                d.number = static_cast<uint32_t>(std::strtoul(device.c_str() + kPrefix.size(), nullptr, 10));
        }
        displays.push_back(std::move(d));
    }
    return JudgeDisplays(displays, std::chrono::steady_clock::now());
}

DisplaysDown SomeDisplaysDown(const std::vector<SaveContext*>& contexts) {
    const DisplaysDown displays = RecordingDownNow(contexts).displays;
    return displays.Partial() ? displays : DisplaysDown{};
}

void NoteOutage(ReplaySaveResults& results, const std::vector<SaveContext*>& contexts) {
    if (results.outcome != SaveOutcome::kNothingNew) return;
    // Every display: one that still records can have nothing new right after another save.
    if (const RecordingDown down = RecordingDownNow(contexts); down.displays.All()) results.down_seconds = down.Seconds();
}

PartlySaved PartlySavedOf(const ReplaySaveResults& r) {
    if (r.outcome != SaveOutcome::kFailed) return {};
    PartlySaved p;
    p.retry = r.can_repeat;
    size_t displays = 0;
    for (const ReplaySaveResult& m : r.monitors) {
        if (m.outcome == SaveOutcome::kNothingNew) continue;
        const uint32_t saved = static_cast<uint32_t>(m.paths.size());
        p.saved += saved;
        // A display that failed before its footage was looked at (or was busy) had one file to write.
        p.of += (std::max)({m.parts, saved, 1u});
        p.retry &= m.retry_helps;
        ++displays;
    }
    p.displays = displays > 1;
    return p.Any() ? p : PartlySaved{};
}

const wchar_t* SaveResultToast(const ReplaySaveResults& r) {
    if (r.outcome == SaveOutcome::kBusy) return nullptr;
    if (r.outcome == SaveOutcome::kNothingNew) return r.down_seconds > 0 ? L"save_recording_down" : L"save_nothing_new";
    if (r.outcome == SaveOutcome::kFailed) return PartlySavedOf(r).Any() ? L"save_partly" : L"save_failed";
    for (const auto& m : r.monitors)
        if (m.fell_back) return L"save_elsewhere";
    return L"save_ok";
}

std::future<ReplaySaveResults> SaveReplay(const std::vector<SaveContext*>& contexts,
                                        const StartSaveFeedback& feedback) {
    struct Operation {
        std::promise<ReplaySaveResults> promise;
        ReplaySaveResults result{SaveOutcome::kBusy, {}, {}};
        std::atomic<size_t> remaining{0};
        SaveFeedback feedback;
        std::vector<SaveContext*> contexts;  // the engine's: exit waits out saves_finishing
    };
    auto op = std::make_shared<Operation>();
    auto future = op->promise.get_future();
    // With the switch off, footage ends where it went off: a recording may still be capturing.
    int64_t t_end = QpcNow();
    if (!contexts.empty())
        if (const int64_t off = contexts.front()->replay_off_qpc.load(std::memory_order_acquire)) t_end = (std::min)(t_end, off);
    op->contexts = contexts;
    op->result.can_repeat = true;
    if (!contexts.empty() && contexts.front()->controller)
        op->result.game = contexts.front()->controller->CurrentGameFolder();
    op->result.displays_down = SomeDisplaysDown(contexts);
    std::wstring folder;
    if (contexts.size() > 1) folder = FormatFilename("{game} {date} {time}", op->result.game, L"");
    op->result.monitors.resize(contexts.size());
    std::vector<size_t> claimed;
    for (size_t i = 0; i < contexts.size(); ++i) {
        bool expected = false;
        if (contexts[i]->save_in_flight.compare_exchange_strong(expected, true)) claimed.push_back(i);
    }
    if (claimed.empty()) {
        op->promise.set_value(std::move(op->result));
        return future;  // retain the existing in-progress toast
    }
    // Before any worker can release its save_in_flight: exit takes every one of those first.
    for (SaveContext* ctx : contexts) ctx->saves_finishing.fetch_add(1, std::memory_order_relaxed);
    op->remaining = claimed.size();  // fixed before any worker can finish
    if (feedback) op->feedback = feedback();
    for (size_t i : claimed) {
        std::thread([op, ctx = contexts[i], i, t_end, folder] {
            Log::SetThreadName("save");
            op->result.monitors[i] = DoSave(ctx, t_end, folder.empty() ? nullptr : &folder);
            if (op->remaining.fetch_sub(1) != 1) return;
            bool saved = false, incomplete = false;
            for (const auto& monitor : op->result.monitors) {
                saved |= !monitor.paths.empty();
                incomplete |= monitor.outcome == SaveOutcome::kFailed || monitor.outcome == SaveOutcome::kBusy;
            }
            op->result.outcome = incomplete ? SaveOutcome::kFailed
                                 : saved ? SaveOutcome::kSaved : SaveOutcome::kNothingNew;
            NoteOutage(op->result, op->contexts);
            if (saved) {
                PlaceClipSavedMarker(op->contexts, t_end, {});
                PublishClipSaved(op->contexts, op->result, {}, 0);
            }
            if (op->feedback) op->feedback(op->result);
            // The last use of each context: exit may destroy them all once the last count drops.
            for (SaveContext* c : op->contexts) c->saves_finishing.fetch_sub(1, std::memory_order_release);
            op->promise.set_value(std::move(op->result));
        }).detach();
    }
    return future;
}

MarkerReach MarkerReachAt(const std::vector<SaveContext*>& contexts, int64_t qpc) {
    MarkerReach reach{(std::numeric_limits<int64_t>::max)(), false};
    const int64_t freq = QpcFrequency();
    for (const SaveContext* ctx : contexts) {
        const std::optional<Ring::Span> span = ctx->ring ? ctx->ring->HeldSpan() : std::nullopt;
        if (!span) continue;
        reach.oldest_qpc = (std::min)(reach.oldest_qpc, span->oldest_qpc);
        const int64_t frame = freq / (std::max)(1u, ctx->fps.load());
        const bool    live  = ctx->supervisor && ctx->supervisor->Armed();
        const int64_t trail = live ? static_cast<int64_t>(kMarkerTrailSeconds * static_cast<double>(freq)) : frame;
        reach.covered |= span->oldest_qpc <= qpc && qpc <= span->newest_qpc + trail;
    }
    return reach;
}

void PlaceClipSavedMarker(const std::vector<SaveContext*>& contexts, int64_t qpc, const std::string& app) {
    if (contexts.empty() || !contexts.front()->markers) return;
    Marker m;
    m.qpc   = qpc;
    m.type  = MarkerType::kClipSaved;
    m.label = app;
    m.owner = kOmbraMarkerOwner;
    if (contexts.front()->markers->Add(m, kOmbraMarkerKey, MarkerReachAt(contexts, qpc).oldest_qpc) !=
        MarkerTimeline::AddResult::kAdded)
        Log::Info("markers: no room for Ombra's clip-saved marker");
}

BookmarkResult PlaceBookmark(const std::vector<SaveContext*>& contexts, int64_t qpc) {
    if (contexts.empty() || !contexts.front()->markers) return BookmarkResult::kNoFootage;
    const MarkerReach reach = MarkerReachAt(contexts, qpc);
    if (!reach.covered) return BookmarkResult::kNoFootage;
    Marker m;
    m.qpc   = qpc;
    m.type  = MarkerType::kGeneric;
    m.label = kBookmarkLabel;  // the chapter's name: the user's own, so no owner after it
    if (contexts.front()->markers->Add(m, kUserMarkerKey, reach.oldest_qpc) != MarkerTimeline::AddResult::kAdded) {
        Log::Info("markers: no room for the user's bookmark");
        return BookmarkResult::kFull;
    }
    return BookmarkResult::kAdded;
}

void PublishClipSaved(const std::vector<SaveContext*>& contexts, const ReplaySaveResults& results,
                      const std::string& app, uint64_t clip_id, bool from_saved_run) {
    if (contexts.empty()) return;
    if (contexts.front()->on_clip_saved && !from_saved_run) {
        std::vector<std::wstring> files;
        for (const ReplaySaveResult& m : results.monitors) files.insert(files.end(), m.paths.begin(), m.paths.end());
        contexts.front()->on_clip_saved(files);
    }
    if (!contexts.front()->events) return;
    contexts.front()->events->PublishIfActive("clip_saved", [&](JsonValue& fields, JsonValue& private_fields) {
        double seconds = 0;
        JsonValue paths = JsonValue::MakeArray();
        for (const ReplaySaveResult& m : results.monitors) {
            if (m.paths.empty()) continue;
            seconds = (std::max)(seconds, m.seconds);
            for (const std::wstring& path : m.paths) paths.arr.push_back(JsonValue::MakeStr(NarrowUtf8(path)));
        }
        fields.Set("app", app.empty() ? JsonValue{} : JsonValue::MakeStr(app));
        if (clip_id) fields.Set("clip", JsonValue::MakeNum(static_cast<double>(clip_id)));
        fields.Set("seconds", JsonValue::MakeNum(std::round(seconds * 100) / 100));
        private_fields.Set("paths", std::move(paths));
    });
}

}  // namespace ombra
