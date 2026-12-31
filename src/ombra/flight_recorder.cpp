#include "ombra/flight_recorder.h"
#include "ombra/files.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>

namespace ombra {

namespace {

constexpr size_t                  kMaxRecorders = 8;  // one per monitor pipeline
std::atomic<FlightRecorder*>      g_registry[kMaxRecorders];

// OMBRA_FLIGHT_DIR as a full path, empty when unset.
std::wstring CsvDir() {
    const std::wstring dir = EnvVar("OMBRA_FLIGHT_DIR");
    if (dir.empty()) return dir;
    std::error_code ec;
    return PathText(std::filesystem::absolute(dir, ec));
}

// The letters both the summary and the CSV use. `out` holds at least 7 chars.
void FormatMarks(uint8_t flags, char* out) {
    if (flags & FlightRecord::kFirst) *out++ = 'F';
    if (flags & FlightRecord::kLate) *out++ = 'L';
    if (flags & FlightRecord::kDuplicate) *out++ = 'D';
    if (flags & FlightRecord::kResync) *out++ = 'R';
    if (flags & FlightRecord::kKeyframe) *out++ = 'K';
    if (flags & FlightRecord::kEncodeFail) *out++ = 'X';
    *out = 0;
}

}  // namespace

// Copies new records to a CSV about once a second, and once more when destroyed. A jump in the index
// column shows records overwritten before they were read.
class FlightRecorder::CsvWriter {
public:
    CsvWriter(const FlightRecorder& rec, const std::wstring& dir) : rec_(rec) {
        // The process id keeps a restarted engine, which inherits the variable, off this file; the
        // number after it separates two recorders with one name.
        std::wstring base = dir + kPathSeparator;
        for (const char* p = rec.name_; *p; ++p) {
            const bool plain = (*p >= '0' && *p <= '9') || (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z');
            base += plain ? static_cast<wchar_t>(*p) : L'_';
        }
        base += L"-" + std::to_wstring(OwnProcessId());
        if (!EnsureParentDir(base)) return;  // logged there
        std::wstring path;
        int          error = 0;
        for (int n = 1; n < 100; ++n) {
            path = base + (n == 1 ? L"" : L"-" + std::to_wstring(n)) + L".csv";
            file_.emplace(path, DiskFile::Mode::kNew);
            error = LastFileError();
            if (file_->problem() != DiskFile::Problem::kTaken) break;
        }
        if (!file_->IsOpen()) {
            Log::WarnW(L"flight recorder: can't create %ls (error %d), no CSV", path.c_str(), error);
            return;
        }
        try {
            thread_ = std::thread([this] { Run(); });
        } catch (const std::system_error& e) {
            Log::Warn("flight recorder: no thread for the CSV (%s)", e.what());
        }
    }

    ~CsvWriter() {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        wake_.notify_one();
        if (thread_.joinable()) thread_.join();
    }
    CsvWriter(const CsvWriter&) = delete;
    CsvWriter& operator=(const CsvWriter&) = delete;

private:
    void Run() {
        Log::SetThreadName("flight-csv");
        text_ = "index,qpc,ms,overshoot_us,encode_us,au_bytes,skipped,marks\n";
        bool last = false;
        while (Drain() && !last) {
            std::unique_lock lock(mutex_);
            last = wake_.wait_for(lock, std::chrono::seconds(1), [this] { return stop_; });
        }
    }

    // Writes what is new since the last call; false once a write fails, which ends the CSV.
    bool Drain() {
        const uint64_t head = rec_.head_.load(std::memory_order_acquire);
        if (head - next_ > kCapacity) next_ = head - kCapacity;
        for (; next_ < head; ++next_) {
            FlightRecord r;
            if (!rec_.Read(next_, r)) continue;  // overwritten meanwhile
            if (first_qpc_ == 0) first_qpc_ = r.qpc;
            char marks[8];
            FormatMarks(r.flags, marks);
            char      line[160];
            const int n = std::snprintf(line, sizeof(line), "%llu,%lld,%.3f,%u,%u,%u,%u,%s\n",
                                        static_cast<unsigned long long>(next_), static_cast<long long>(r.qpc),
                                        static_cast<double>(r.qpc - first_qpc_) * 1000.0 / static_cast<double>(QpcFrequency()),
                                        r.overshoot_us, r.encode_us, r.au_bytes, r.skipped, marks);
            if (n > 0) text_.append(line, std::min(static_cast<size_t>(n), sizeof(line) - 1));
        }
        if (text_.empty()) return true;
        const bool ok    = file_->Write(text_.data(), text_.size());
        const int  error = ok ? 0 : LastFileError();
        text_.clear();
        if (!ok) Log::Warn("flight recorder: writing the CSV failed (error %d), stopped", error);
        return ok;
    }

    const FlightRecorder&   rec_;
    std::optional<DiskFile> file_;
    uint64_t                next_ = 0;
    int64_t                 first_qpc_ = 0;
    std::string             text_;
    std::mutex              mutex_;
    std::condition_variable wake_;
    bool                    stop_ = false;  // guarded by mutex_
    std::thread             thread_;
};

FlightRecorder::FlightRecorder(const char* name) {
    std::snprintf(name_, sizeof(name_), "%s", name ? name : "");
    if (const std::wstring dir = CsvDir(); !dir.empty()) csv_ = std::make_unique<CsvWriter>(*this, dir);
    for (auto& r : g_registry) {
        FlightRecorder* expected = nullptr;
        if (r.compare_exchange_strong(expected, this)) break;
    }
}

FlightRecorder::~FlightRecorder() {
    csv_.reset();  // its thread reads the slots
    for (auto& r : g_registry) {
        FlightRecorder* expected = this;
        if (r.compare_exchange_strong(expected, nullptr)) break;
    }
}

void FlightRecorder::Push(const FlightRecord& r) {
    // Single writer: head_ is only stored here. A seqlock per slot: 0 marks it torn while written.
    const uint64_t index = head_.load(std::memory_order_relaxed);
    Slot&          slot  = slots_[index % kCapacity];
    slot.seq.store(0, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    slot.rec = r;
    slot.seq.store(index + 1, std::memory_order_release);
    head_.store(index + 1, std::memory_order_release);
}

bool FlightRecorder::Read(uint64_t index, FlightRecord& out) const {
    const Slot& slot = slots_[index % kCapacity];
    if (slot.seq.load(std::memory_order_acquire) != index + 1) return false;
    out = slot.rec;
    std::atomic_thread_fence(std::memory_order_acquire);
    return slot.seq.load(std::memory_order_relaxed) == index + 1;
}

size_t FlightRecorder::FormatSummary(char* out, size_t cap, double seconds) const {
    if (cap == 0) return 0;
    out[0] = 0;
    const uint64_t head = head_.load(std::memory_order_acquire);
    FlightRecord   newest;
    if (head == 0 || !Read(head - 1, newest)) {
        const int n = std::snprintf(out, cap, "flight recorder %s: no ticks recorded", name_);
        return n < 0 ? 0 : std::min(static_cast<size_t>(n), cap - 1);
    }
    const int64_t from_qpc = newest.qpc - static_cast<int64_t>(seconds * static_cast<double>(QpcFrequency()));

    // Oldest index in the window. Records keep their order; a torn one (being overwritten as the
    // oldest) ends the walk.
    uint64_t first = head - 1;
    for (uint64_t i = head - 1; i > 0 && head - i < kCapacity; --i) {
        FlightRecord r;
        if (!Read(i - 1, r) || r.qpc < from_qpc) break;
        first = i - 1;
    }

    uint32_t encode[kCapacity];
    size_t   n = 0, late = 0, dup = 0, resyncs = 0, skipped = 0, keys = 0;
    uint64_t bytes = 0;
    uint32_t max_bytes = 0, max_encode = 0;
    int64_t  max_encode_qpc = 0;
    int64_t  oldest_qpc     = newest.qpc;
    for (uint64_t i = first; i < head; ++i) {
        FlightRecord r;
        if (!Read(i, r)) continue;
        if (n == 0) oldest_qpc = r.qpc;
        encode[n++] = r.encode_us;
        late += (r.flags & FlightRecord::kLate) != 0;
        dup += (r.flags & FlightRecord::kDuplicate) != 0;
        keys += (r.flags & FlightRecord::kKeyframe) != 0;
        if (r.flags & FlightRecord::kResync) {
            ++resyncs;
            skipped += r.skipped;
        }
        bytes += r.au_bytes;
        max_bytes = std::max(max_bytes, r.au_bytes);
        if (r.encode_us >= max_encode) {
            max_encode     = r.encode_us;
            max_encode_qpc = r.qpc;
        }
    }
    if (n == 0) return 0;
    const double span = static_cast<double>(newest.qpc - oldest_qpc) / static_cast<double>(QpcFrequency());
    uint32_t     sorted[kCapacity];
    std::copy(encode, encode + n, sorted);
    std::sort(sorted, sorted + n);
    const double p50 = static_cast<double>(sorted[n / 2]) / 1000.0;
    const double p99 = static_cast<double>(sorted[std::min(n - 1, (n * 99) / 100)]) / 1000.0;
    const double max_at =
        static_cast<double>(max_encode_qpc - newest.qpc) / static_cast<double>(QpcFrequency());

    size_t len = 0;
    auto   put = [&](const char* fmt, auto... args) {
        if (len + 1 >= cap) return;
        const int w = std::snprintf(out + len, cap - len, fmt, args...);
        len         = w < 0 ? cap - 1 : std::min(len + static_cast<size_t>(w), cap - 1);
    };
    put("flight recorder %s, last %.1f s: %zu ticks, %zu late, %zu duplicate, %zu resyncs (%zu ticks dropped), "
        "%zu keyframes; encode ms p50 %.1f p99 %.1f max %.1f at %.2f s; AU avg %.1f KB max %.1f KB; encode ms per tick:",
        name_, span, n, late, dup, resyncs, skipped, keys, p50, p99, max_encode / 1000.0, max_at,
        static_cast<double>(bytes) / static_cast<double>(n) / 1024.0, max_bytes / 1024.0);
    for (uint64_t i = first; i < head && len + 8 < cap; ++i) {
        FlightRecord r;
        if (!Read(i, r)) continue;
        char marks[8];
        FormatMarks(r.flags, marks);
        put(" %u%s", (r.encode_us + 500) / 1000, marks);
    }
    return len;
}

std::string FlightRecorder::Summary(double seconds) const {
    std::string s(4000, '\0');
    s.resize(FormatSummary(s.data(), s.size() + 1, seconds));
    return s;
}

size_t FlightRecorder::RawViews(RawView* out, size_t cap) {
    size_t n = 0;
    for (auto& r : g_registry) {
        FlightRecorder* rec = r.load(std::memory_order_acquire);
        if (rec && n < cap) out[n++] = {rec, sizeof(FlightRecorder)};
    }
    return n;
}

void FlightRecorder::ForEachSummary(char* buf, size_t cap, double seconds, void (*emit)(const char* line)) {
    for (auto& r : g_registry) {
        FlightRecorder* rec = r.load(std::memory_order_acquire);
        if (rec && rec->FormatSummary(buf, cap, seconds) > 0) emit(buf);
    }
}

}  // namespace ombra
