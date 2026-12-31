#include "ombra/telemetry.h"

#include "ombra/files.h"
#include "ombra/log.h"
#include "ombra/log_platform.h"
#include "ombra/paths.h"
#include "ombra/telemetry_platform.h"

#include <algorithm>
#include <cstdarg>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <vector>

namespace ombra {

using namespace telemetry_detail;

namespace {

constexpr uint64_t kMaxTotalBytes = 50ull * 1024 * 1024;

constexpr const char* kSamplesHeader =
    "time,uptime_s,interval_s,"
    "private_mb,ws_mb,handles,threads,gdi,user,cpu_pct,sampler_cpu_ms,sys_cpu_pct,sys_mem_load_pct,"
    "gpu_3d_pct,gpu_encode_pct,gpu_dedicated_mb,gpu_shared_mb,"
    "ui_processes,ui_private_mb,ui_ws_mb,ui_handles,ui_threads,ui_gdi,ui_user,ui_gpu_3d_pct,"
    "ui_gpu_dedicated_mb,"
    "fg_exe,fg_gpu_3d_pct,armed,game,game_gpu_3d_pct,"
    "pipelines,video_ring_mb,video_ring_committed_mb,video_ring_capacity_mb,audio_sources,audio_ring_mb,"
    "ticks,duplicate_ticks,late_ticks,resyncs,encode_p50_ms,encode_p99_ms,encode_max_ms,"
    "wait_overshoot_p99_ms,rebuilds,resolution_changes,saves,"
    "audio_dropped_ms,audio_late_ms,audio_encoder_errors";

constexpr const char* kEventsHeader = "time,uptime_s,type,detail";

std::atomic<bool> g_enabled{false};

// Deletes the oldest telemetry CSVs until the directory is under kMaxTotalBytes. Names end in
// YYYYMMDD.csv, so sorting on the date part orders both file kinds chronologically together.
void PruneDirectory(const std::wstring& dir, const std::wstring& today_suffix) {
    struct Entry { std::wstring name; std::wstring date; uint64_t size; };
    std::vector<Entry> entries;
    std::error_code    ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::wstring name = PathText(it->path().filename());
        if (!name.ends_with(L".csv")) continue;
        const std::optional<FileFacts> facts = LookAtFile(JoinPath(dir, name));
        if (!facts || facts->folder) continue;
        const size_t dash = name.find(L'-');
        entries.push_back({name, dash == std::wstring::npos ? name : name.substr(dash + 1), facts->bytes});
    }

    std::sort(entries.begin(), entries.end(),
              [](const Entry& a, const Entry& b) { return a.date < b.date; });
    uint64_t total = 0;
    for (const auto& e : entries) total += e.size;
    for (const auto& e : entries) {
        if (total <= kMaxTotalBytes) break;
        if (e.date == today_suffix) continue;
        if (RemoveFile(JoinPath(dir, e.name))) total -= e.size;
    }
}

// One CSV per local day, reopened (with a header when new) on the first write after midnight.
class DailyCsv {
public:
    DailyCsv(const wchar_t* prefix, const char* header) : prefix_(prefix), header_(header) {}
    ~DailyCsv() { Close(); }

    void WriteRow(const std::string& row) {
        const log_detail::LocalTime now = log_detail::LocalNow();
        const int day = static_cast<int>(now.year * 10000 + now.month * 100 + now.day);
        if (!log_detail::IsOpen(file_) || day != day_) Open(day);
        if (log_detail::IsOpen(file_)) log_detail::AppendLine(file_, row + "\n");
    }

    void Close() {
        if (log_detail::IsOpen(file_)) log_detail::Close(file_);
        file_ = OMBRA_NO_LOG_FILE;
    }

private:
    void Open(int day) {
        Close();
        day_ = day;
        const std::wstring dir = Telemetry::Directory();
        if (dir.empty()) return;
        std::error_code ignored;  // shows when the file won't open
        std::filesystem::create_directories(dir, ignored);
        const std::wstring suffix = std::to_wstring(day) + L".csv";
        PruneDirectory(dir, suffix);
        const std::wstring path = JoinPath(dir, prefix_ + (L"-" + suffix));
        SetAsideIfOtherHeader(path, day);
        const std::optional<FileFacts> before = LookAtFile(path);
        file_ = log_detail::OpenAppend(path);  // others may read it while the engine runs
        if (!log_detail::IsOpen(file_)) {
            Log::Warn("telemetry: could not open %ls", path.c_str());
            return;
        }
        if (!before || before->bytes == 0) log_detail::AppendLine(file_, std::string(header_) + "\n");
    }

    // Today's file written by a build with other columns is renamed to <prefix>-<day>-<n>.csv, so
    // one file never mixes two layouts. The '-' sorts it before today's file for pruning.
    void SetAsideIfOtherHeader(const std::wstring& path, int day) {
        const std::string expected = std::string(header_) + "\n";
        std::string       first(expected.size(), '\0');
        {
            std::ifstream file(std::filesystem::path(path), std::ios::binary);
            if (!file) return;
            file.read(first.data(), static_cast<std::streamsize>(first.size()));
            first.resize(static_cast<size_t>(file.gcount()));
        }
        if (first.empty() || first == expected) return;
        for (int n = 1; n < 100; ++n) {
            const std::wstring aside = prefix_ + (L"-" + std::to_wstring(day)) + L"-" + std::to_wstring(n) + L".csv";
            if (RenameNew(path, JoinPath(Telemetry::Directory(), aside)) != Renamed::kTaken) return;
        }
    }

    const wchar_t*         prefix_;
    const char*            header_;
    log_detail::FileHandle file_ = OMBRA_NO_LOG_FILE;
    int                    day_  = 0;
};

std::mutex g_files_mutex;
DailyCsv   g_samples_csv(L"samples", kSamplesHeader);
DailyCsv   g_events_csv(L"events", kEventsHeader);

}  // namespace

namespace telemetry_detail {

std::string Format(const char* fmt, ...) {
    char    buf[256] = {};
    va_list args;
    va_start(args, fmt);
    log_detail::FormatText(buf, sizeof(buf), fmt, args);
    va_end(args);
    return buf;
}

std::string CsvField(const std::string& s) {
    if (s.find_first_of(",\"\r\n") == std::string::npos) return s;
    std::string out = "\"";
    for (char c : s) {
        if (c == '"') out += '"';
        out += (c == '\r' || c == '\n') ? ' ' : c;
    }
    return out + "\"";
}

std::string Timestamp() {
    const log_detail::LocalTime t = log_detail::LocalNow();
    return Format("%04u-%02u-%02u %02u:%02u:%02u", t.year, t.month, t.day, t.hour, t.minute, t.second);
}

void WriteSampleRow(const std::string& row) {
    std::lock_guard<std::mutex> lock(g_files_mutex);
    g_samples_csv.WriteRow(row);
}

}  // namespace telemetry_detail

void Telemetry::SetEnabled(bool enabled) {
    const bool was = g_enabled.exchange(enabled, std::memory_order_acq_rel);
    if (was == enabled) return;
    if (enabled) {
        Event("telemetry_enabled", "%s", "");
    } else {
        std::lock_guard<std::mutex> lock(g_files_mutex);
        g_samples_csv.Close();
        g_events_csv.Close();
    }
}

bool Telemetry::Enabled() { return g_enabled.load(std::memory_order_acquire); }

void Telemetry::Event(const char* type, const char* fmt, ...) {
    char    detail[1024] = {};
    va_list args;
    va_start(args, fmt);
    log_detail::FormatText(detail, sizeof(detail), fmt, args);
    va_end(args);
    // Every event is also a log line, whether or not telemetry is on, so the
    // log tells the whole story from one call site. Before the files mutex: Log takes its own.
    Log::Info("event %s %s", type, detail);
    if (!Enabled()) return;
    const std::string row = Timestamp() + Format(",%.0f,", UptimeSeconds()) + CsvField(type) + "," +
                            CsvField(detail);
    std::lock_guard<std::mutex> lock(g_files_mutex);
    g_events_csv.WriteRow(row);
}

std::wstring Telemetry::Directory() {
    const std::wstring& base = Instance().data_dir;
    return base.empty() ? std::wstring() : JoinPath(base, L"telemetry");
}

}  // namespace ombra
