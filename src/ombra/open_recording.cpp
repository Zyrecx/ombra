#include "ombra/open_recording.h"

#include "ombra/crash_upload.h"
#include "ombra/files.h"
#include "ombra/json.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <optional>

namespace ombra {

namespace {

bool ReadText(const std::wstring& path, std::string& out) {
    const DiskFile file(path, DiskFile::Mode::kRead);
    const std::optional<uint64_t> size = file.IsOpen() ? file.Size() : std::nullopt;
    if (!size || *size >= (1u << 20)) return false;
    out.resize(static_cast<size_t>(*size));
    return file.ReadAt(0, out.data(), out.size());
}

// On the disk whole or not at all: a temporary file, synced, renamed over the record.
bool WriteDurably(const std::wstring& path, const std::string& text) {
    const std::wstring tmp = path + L".tmp";
    DiskFile           file(tmp, DiskFile::Mode::kCreate);
    if (!file.IsOpen()) return false;
    const bool ok = file.Write(text.data(), text.size()) && file.Sync();
    file.Close();
    if (ok && RenameOver(tmp, path, /*to_disk=*/true)) return true;
    RemoveFile(tmp);
    return false;
}

bool SameMarkers(const MuxMarkers& a, const MuxMarkers& b) {
    if (a.json != b.json || a.chapters.size() != b.chapters.size()) return false;
    for (size_t i = 0; i < a.chapters.size(); ++i)
        if (a.chapters[i].ms != b.chapters[i].ms || a.chapters[i].title != b.chapters[i].title) return false;
    return true;
}

// This engine run, unique across reboots (the wall clock at first use, then the pid): with a
// Recordings id it names one recording, whose files share it.
std::string RunToken() {
    static const std::string token = [] {
        char text[48];
        snprintf(text, sizeof(text), "%llx-%lu",
                 static_cast<unsigned long long>(std::chrono::system_clock::now().time_since_epoch().count()),
                 static_cast<unsigned long>(OwnProcessId()));
        return std::string(text);
    }();
    return token;
}

// This engine's record names: its run, then a count.
std::wstring NextRecordName() {
    static std::atomic<unsigned> count{0};
    return WideFromUtf8(RunToken() + "-" + std::to_string(++count) + ".json");
}

}  // namespace

std::wstring OpenRecordingsDir() {
    const std::wstring& data = Instance().data_dir;
    return data.empty() ? std::wstring{} : JoinPath(JoinPath(data, L"recordings"), L"open");
}

std::string WriteOpenRecordingJson(const OpenRecordingInfo& info) {
    JsonValue root = JsonValue::MakeObject();
    root.Set("v", JsonValue::MakeNum(1));
    root.Set("path", JsonValue::MakeStr(NarrowUtf8(info.path)));
    root.Set("file_id", JsonValue::MakeStr(info.file_id));
    if (info.clip) root.Set("kind", JsonValue::MakeStr("clip"));  // absent: a recording
    root.Set("app", JsonValue::MakeStr(info.app));
    root.Set("owner", JsonValue::MakeStr(info.owner));
    root.Set("recording", JsonValue::MakeStr(info.recording));
    root.Set("monitor", JsonValue::MakeStr(info.monitor));
    root.Set("title", JsonValue::MakeStr(info.title));
    root.Set("tries", JsonValue::MakeNum(info.tries));
    JsonValue chapters = JsonValue::MakeArray();
    for (const MuxChapter& c : info.markers.chapters) {
        JsonValue chapter = JsonValue::MakeObject();
        chapter.Set("ms", JsonValue::MakeNum(static_cast<double>(c.ms)));
        chapter.Set("title", JsonValue::MakeStr(c.title));
        chapters.arr.push_back(std::move(chapter));
    }
    root.Set("chapters", std::move(chapters));
    root.Set("markers", JsonValue::MakeStr(info.markers.json));
    return WriteJsonCompact(root);
}

bool ParseOpenRecordingJson(const std::string& text, OpenRecordingInfo& out) {
    JsonValue root;
    try {
        root = ParseJson(text);
    } catch (const std::string&) {
        return false;
    }
    const auto str = [&](const char* key) -> const std::string* {
        const JsonValue* v = root.Find(key);
        return v && v->type == JsonValue::Type::String ? &v->str : nullptr;
    };
    const JsonValue* v     = root.Find("v");
    const std::string* path = str("path");
    if (!v || v->type != JsonValue::Type::Number || v->num != 1 || !path || path->empty()) return false;
    out      = {};
    out.path = WideFromUtf8(*path);
    if (const std::string* s = str("file_id")) out.file_id = *s;
    if (const std::string* s = str("kind")) out.clip = *s == "clip";
    if (const std::string* s = str("app")) out.app = *s;
    if (const std::string* s = str("owner")) out.owner = *s;
    if (const std::string* s = str("recording")) out.recording = *s;
    if (const std::string* s = str("monitor")) out.monitor = *s;
    if (const std::string* s = str("title")) out.title = *s;
    if (const std::string* s = str("markers")) out.markers.json = *s;
    if (const JsonValue* t = root.Find("tries"); t && t->type == JsonValue::Type::Number)
        out.tries = static_cast<int>(t->num);
    if (const JsonValue* c = root.Find("chapters"); c && c->type == JsonValue::Type::Array) {
        for (const JsonValue& e : c->arr) {
            const JsonValue* ms    = e.Find("ms");
            const JsonValue* title = e.Find("title");
            if (!ms || ms->type != JsonValue::Type::Number || ms->num < 0 || !title ||
                title->type != JsonValue::Type::String)
                continue;
            out.markers.chapters.push_back({static_cast<uint64_t>(ms->num), title->str});
        }
    }
    return true;
}

bool OpenRecording::Begin(const std::wstring& dir, const std::wstring& path, const std::string& app,
                          const std::string& owner, uint64_t id, const std::string& monitor,
                          const std::string& title, bool clip) {
    record_.clear();  // a part whose Finish failed leaves its record for the next start
    if (dir.empty()) return false;
    info_           = {};
    info_.path      = path;
    info_.clip      = clip;
    info_.app       = app;
    info_.owner     = owner;
    info_.recording = RunToken() + "-" + std::to_string(id);
    info_.monitor   = monitor;
    info_.title     = title;
    record_         = JoinPath(dir, NextRecordName());
    if (!EnsureParentDir(record_) || !Write()) {
        Log::Warn("recording: can't write its crash record \"%ls\"; a crash would leave it fragmented",
                  record_.c_str());
        record_.clear();
        return false;
    }
    return true;
}

void OpenRecording::Opened() {
    if (!Active()) return;
    info_.file_id = FileIdAt(info_.path);
    Write();
}

void OpenRecording::Moved(const std::wstring& path) {
    if (!Active()) return;
    info_.path = path;
    Write();
}

void OpenRecording::SetMarkers(const MuxMarkers& markers) {
    if (!Active() || SameMarkers(markers, info_.markers)) return;
    info_.markers = markers;
    Write();
}

void OpenRecording::End() {
    if (!Active()) return;
    if (!RemoveFile(record_)) {
        const int error = LastFileError();
        if (LookAtFile(record_))
            Log::Warn("recording: can't delete its crash record \"%ls\" (error %d)", record_.c_str(), error);
    }
    record_.clear();
}

bool OpenRecording::Write() {
    if (WriteDurably(record_, WriteOpenRecordingJson(info_))) return true;
    Log::Warn("recording: can't update its crash record \"%ls\" (error %d)", record_.c_str(), LastFileError());
    return false;
}

std::vector<LeftRecording> ListLeftRecordings(const std::wstring& dir) {
    std::vector<LeftRecording> left;
    if (dir.empty()) return left;
    std::vector<std::wstring> records;
    std::error_code           ec;
    for (std::filesystem::directory_iterator it(std::filesystem::path(dir), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code unknown;
        if (!it->is_directory(unknown)) records.push_back(JoinPath(dir, PathText(it->path().filename())));
    }
    std::sort(records.begin(), records.end());  // Linux lists them in no order
    for (const std::wstring& record : records) {
        const bool json = record.size() > 5 && SameIgnoringCase(record.substr(record.size() - 5), L".json");
        if (!json) {
            RemoveFile(record);  // a .tmp a crash left mid-write
            continue;
        }
        LeftRecording r;
        r.record = record;
        std::string text;
        if (!ReadText(record, text) || !ParseOpenRecordingJson(text, r.info)) {
            Log::Warn("recording: crash record \"%ls\" doesn't read; dropped", record.c_str());
            RemoveFile(record);
            continue;
        }
        left.push_back(std::move(r));
    }
    return left;
}

std::vector<RecoveredRecording> RecoverLeftRecordings(const std::vector<LeftRecording>& left,
                                                      const std::stop_token& stop) {
    using Recovery = Mp4FragmentedWriter::Recovery;
    std::vector<RecoveredRecording> done;
    for (const LeftRecording& l : left) {
        if (stop.stop_requested()) break;  // the engine is exiting: the rest wait for the next start
        const auto drop = [&] { RemoveFile(l.record); };
        OpenRecordingInfo info = l.info;
        if (info.tries >= kMaxRecoverTries) {
            // Each start failed, or began on it and never got to the end (Recover itself crashed).
            Log::Error("recording: gave up making \"%ls\" plain after %d tries; it stays fragmented",
                       info.path.c_str(), info.tries);
            crash_upload::ReportError(crash_upload::ErrorKind::Save, "recording_recover_gave_up", "",
                                      "a crashed recording couldn't be made plain");
            drop();
            continue;
        }
        // The file the record names: by its id, never another file now at its path.
        std::wstring path = info.path;
        if (!info.file_id.empty() && FileIdAt(path) != info.file_id) {
            const std::optional<std::wstring> found = PathOfFileId(info.path, info.file_id);
            if (!found) {
                // Perhaps on a drive that isn't there yet, so a few starts look; most often it was deleted.
                if (++info.tries >= kMaxRecoverTries) {
                    Log::Info("recording: \"%ls\" not found in %d starts; its crash record dropped",
                              info.path.c_str(), info.tries);
                    drop();
                } else {
                    Log::Info("recording: \"%ls\" not found; its crash record waits for the next start",
                              info.path.c_str());
                    WriteDurably(l.record, WriteOpenRecordingJson(info));
                }
                continue;
            }
            path = *found;
            if (path.empty()) {
                Log::Info("recording: \"%ls\" is gone; its crash record dropped", info.path.c_str());
                drop();
                continue;
            }
            Log::Info("recording: \"%ls\" moved to \"%ls\"", info.path.c_str(), path.c_str());
        }
        info.path = path;
        ++info.tries;
        if (!WriteDurably(l.record, WriteOpenRecordingJson(info))) {
            Log::Warn("recording: can't update the crash record of \"%ls\"; it waits for the next start",
                      path.c_str());
            continue;
        }

        const Mp4FragmentedWriter::Recovered r = Mp4FragmentedWriter::Recover(path, info.markers);
        Log::Info("recording: recover \"%ls\": %s (%s), %.1f s, %llu bytes cut", path.c_str(),
                  Mp4FragmentedWriter::RecoveryName(r.result), r.detail.c_str(), r.video_ms / 1000.0,
                  static_cast<unsigned long long>(r.cut_bytes));
        switch (r.result) {
            case Recovery::kRecovered:
                done.push_back({path, r.video_ms / 1000.0, info.app, info.owner, info.recording, info.monitor,
                                info.clip, info.title});
                drop();
                break;
            case Recovery::kInUse:
                --info.tries;  // not tried: the next start does
                WriteDurably(l.record, WriteOpenRecordingJson(info));
                break;
            case Recovery::kFailed:
                // Perhaps for now only (a full disk, a file it can't open): the record stays, and
                // the next start tries again until kMaxRecoverTries.
                break;
            case Recovery::kAlreadyPlain:
            case Recovery::kNoVideo:
            case Recovery::kNotOurs:
            case Recovery::kMissing:
                drop();
                break;
        }
    }
    return done;
}

}  // namespace ombra
