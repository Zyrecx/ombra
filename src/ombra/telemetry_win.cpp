#include "ombra/telemetry.h"
#include "ombra/brand.h"

#include "ombra/log.h"
#include "ombra/telemetry_platform.h"
#include "ombra/util.h"

#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <map>
#include <vector>

namespace ombra {

using namespace telemetry_detail;

namespace {

// Utilization counters are rates: PDH needs two collects this far apart to produce a value.
constexpr DWORD    kGpuSampleGapMs = 500;
constexpr auto     kPollInterval   = std::chrono::seconds(1);

std::atomic<double> g_last_dedicated_mb{-1.0};

uint64_t FileTimeTo100ns(const FILETIME& ft) {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

struct ProcessStats {
    double private_mb = 0, ws_mb = 0;
    DWORD  handles = 0, gdi = 0, user = 0;
};

ProcessStats ReadProcessStats(HANDLE process) {
    ProcessStats s;
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        s.private_mb = static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
        s.ws_mb      = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }
    GetProcessHandleCount(process, &s.handles);
    s.gdi  = GetGuiResources(process, GR_GDIOBJECTS);
    s.user = GetGuiResources(process, GR_USEROBJECTS);
    return s;
}

std::wstring ExeBaseName(DWORD pid) {
    std::wstring name  = ProcessImagePath(pid);
    const size_t slash = name.find_last_of(L"\\/");
    if (slash != std::wstring::npos) name.erase(0, slash + 1);
    return name;
}

struct GpuUsage {
    double util_3d = 0, util_encode = 0, dedicated_mb = 0, shared_mb = 0;
};

std::vector<std::wstring> ExpandCounterPath(const wchar_t* wildcard) {
    std::vector<wchar_t> buf(16384);
    DWORD len = static_cast<DWORD>(buf.size());
    PDH_STATUS st;
    for (;;) {
        st = PdhExpandWildCardPathW(nullptr, wildcard, buf.data(), &len, 0);
        if (st == PDH_MORE_DATA && buf.size() < (1u << 22)) {
            buf.resize(len);
            continue;
        }
        break;
    }
    std::vector<std::wstring> out;
    if (st != ERROR_SUCCESS) return out;
    for (wchar_t* p = buf.data(); *p; p += wcslen(p) + 1) out.emplace_back(p);
    return out;
}

// Per-process GPU engine utilization and GPU memory, the same PDH counters Task Manager reads.
// One short-lived query per sample: at a 30 s interval that's cheaper than holding one open.
std::map<DWORD, GpuUsage> SampleGpu(const std::vector<DWORD>& pids) {
    std::map<DWORD, GpuUsage> out;
    if (pids.empty()) return out;
    PDH_HQUERY query = nullptr;
    if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS) return out;

    enum class Kind { k3d, kEncode, kDedicated, kShared };
    struct Counter { PDH_HCOUNTER handle; DWORD pid; Kind kind; };
    std::vector<Counter> counters;

    auto add_matching = [&](const wchar_t* wildcard, bool is_engine) {
        for (const std::wstring& path : ExpandCounterPath(wildcard)) {
            std::wstring lower = path;
            for (auto& c : lower) c = static_cast<wchar_t>(towlower(c));
            const size_t pid_pos = lower.find(L"pid_");
            if (pid_pos == std::wstring::npos) continue;
            const DWORD pid = static_cast<DWORD>(wcstoul(lower.c_str() + pid_pos + 4, nullptr, 10));
            if (std::find(pids.begin(), pids.end(), pid) == pids.end()) continue;

            Kind kind;
            if (is_engine) {
                if (lower.find(L"engtype_3d") != std::wstring::npos) kind = Kind::k3d;
                // NVIDIA names its encoder "VideoEncode"; AMD's VCN is one "Video Codec N" engine
                // for encode and decode. Per-PID, and the engine never decodes, so it's encode load.
                else if (lower.find(L"engtype_videoencode") != std::wstring::npos ||
                         lower.find(L"engtype_video codec") != std::wstring::npos) kind = Kind::kEncode;
                else continue;
            } else {
                kind = lower.find(L"dedicated usage") != std::wstring::npos ? Kind::kDedicated
                                                                             : Kind::kShared;
            }
            PDH_HCOUNTER handle = nullptr;
            if (PdhAddEnglishCounterW(query, path.c_str(), 0, &handle) == ERROR_SUCCESS)
                counters.push_back({handle, pid, kind});
        }
    };
    add_matching(L"\\GPU Engine(*)\\Utilization Percentage", true);
    add_matching(L"\\GPU Process Memory(*)\\Dedicated Usage", false);
    add_matching(L"\\GPU Process Memory(*)\\Shared Usage", false);

    if (!counters.empty()) {
        PdhCollectQueryData(query);
        Sleep(kGpuSampleGapMs);
        PdhCollectQueryData(query);
        for (const Counter& c : counters) {
            PDH_FMT_COUNTERVALUE value{};
            if (PdhGetFormattedCounterValue(c.handle, PDH_FMT_DOUBLE, nullptr, &value) != ERROR_SUCCESS ||
                value.CStatus != PDH_CSTATUS_VALID_DATA)
                continue;
            GpuUsage& u = out[c.pid];
            switch (c.kind) {
                case Kind::k3d:        u.util_3d += value.doubleValue; break;
                case Kind::kEncode:    u.util_encode += value.doubleValue; break;
                case Kind::kDedicated: u.dedicated_mb += value.doubleValue / (1024.0 * 1024.0); break;
                case Kind::kShared:    u.shared_mb += value.doubleValue / (1024.0 * 1024.0); break;
            }
        }
    }
    PdhCloseQuery(query);
    return out;
}

// State carried between sample rows: CPU clocks and the previous cumulative pacer counters.
class SampleWriter {
public:
    void Write(const EngineSample& engine) {
        const auto now = std::chrono::steady_clock::now();
        const double interval_s = have_prev_
            ? std::chrono::duration<double>(now - prev_wall_).count() : 0.0;

        FILETIME created{}, exited{}, kernel{}, user{};
        GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
        const uint64_t proc_cpu = FileTimeTo100ns(kernel) + FileTimeTo100ns(user);
        GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user);
        const uint64_t thread_cpu = FileTimeTo100ns(kernel) + FileTimeTo100ns(user);
        FILETIME sys_idle{}, sys_kernel{}, sys_user{};
        GetSystemTimes(&sys_idle, &sys_kernel, &sys_user);
        const uint64_t sys_idle_t = FileTimeTo100ns(sys_idle);
        const uint64_t sys_total  = FileTimeTo100ns(sys_kernel) + FileTimeTo100ns(sys_user);

        const double ncpu = static_cast<double>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
        double cpu_pct = 0, sampler_cpu_ms = 0, sys_cpu_pct = 0;
        if (have_prev_ && interval_s > 0) {
            cpu_pct = static_cast<double>(proc_cpu - prev_proc_cpu_) / 1e7 / interval_s / ncpu * 100.0;
            sampler_cpu_ms = static_cast<double>(thread_cpu - prev_thread_cpu_) / 1e4;
            const uint64_t total_delta = sys_total - prev_sys_total_;
            if (total_delta > 0)
                sys_cpu_pct = 100.0 * static_cast<double>(total_delta - (sys_idle_t - prev_sys_idle_)) /
                              static_cast<double>(total_delta);
        }

        MEMORYSTATUSEX mem{};
        mem.dwLength = sizeof(mem);
        GlobalMemoryStatusEx(&mem);

        // One process snapshot answers both "our thread count" and "is the overlay running".
        const DWORD self_pid = GetCurrentProcessId();
        DWORD self_threads = 0, ui_pid = 0, ui_threads = 0, ui_processes = 0;
        ProcessStats ui;
        if (HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            for (BOOL more = Process32FirstW(snap, &pe); more; more = Process32NextW(snap, &pe)) {
                if (pe.th32ProcessID == self_pid) self_threads = pe.cntThreads;
                if (_wcsicmp(pe.szExeFile, L"" OMBRA_UI_EXE) != 0) continue;
                ++ui_processes;
                // Toasts spawn short-lived ombra-ui instances; report the largest one, which is the
                // resident overlay process whenever it's running.
                if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE,
                                           pe.th32ProcessID)) {
                    const ProcessStats s = ReadProcessStats(h);
                    CloseHandle(h);
                    if (ui_pid == 0 || s.private_mb > ui.private_mb) {
                        ui = s;
                        ui_pid = pe.th32ProcessID;
                        ui_threads = pe.cntThreads;
                    }
                }
            }
            CloseHandle(snap);
        }
        if ((ui_pid != 0) != (prev_ui_pid_ != 0)) {
            Telemetry::Event(ui_pid ? "ui_started" : "ui_exited", "pid=%lu",
                             static_cast<unsigned long>(ui_pid ? ui_pid : prev_ui_pid_));
        }
        prev_ui_pid_ = ui_pid;

        DWORD fg_pid = 0;
        if (HWND fg = GetForegroundWindow()) GetWindowThreadProcessId(fg, &fg_pid);
        const std::string fg_exe = fg_pid ? NarrowUtf8(ExeBaseName(fg_pid)) : std::string();

        std::vector<DWORD> gpu_pids{self_pid};
        for (DWORD pid : {ui_pid, fg_pid, DWORD{engine.game_pid}})
            if (pid && std::find(gpu_pids.begin(), gpu_pids.end(), pid) == gpu_pids.end())
                gpu_pids.push_back(pid);
        const std::map<DWORD, GpuUsage> gpu = SampleGpu(gpu_pids);
        auto gpu_of = [&](DWORD pid) {
            auto it = gpu.find(pid);
            return it == gpu.end() ? GpuUsage{} : it->second;
        };
        const GpuUsage self_gpu = gpu_of(self_pid), ui_gpu = gpu_of(ui_pid), fg_gpu = gpu_of(fg_pid),
                       game_gpu = gpu_of(engine.game_pid);

        g_last_dedicated_mb.store(self_gpu.dedicated_mb, std::memory_order_relaxed);

        const ProcessStats self = ReadProcessStats(GetCurrentProcess());
        const TickCounters ticks = have_prev_ ? engine.ticks.Since(prev_ticks_) : TickCounters{};
        const double mb = 1024.0 * 1024.0;

        std::string row;
        row.reserve(512);
        row += Timestamp() + Format(",%.0f,%.1f", UptimeSeconds(), interval_s);
        row += Format(",%.1f,%.1f,%lu,%lu,%lu,%lu,%.2f,%.1f,%.1f,%lu", self.private_mb, self.ws_mb,
                      self.handles, self_threads, self.gdi, self.user, cpu_pct, sampler_cpu_ms,
                      sys_cpu_pct, mem.dwMemoryLoad);
        row += Format(",%.1f,%.1f,%.1f,%.1f", self_gpu.util_3d, self_gpu.util_encode,
                      self_gpu.dedicated_mb, self_gpu.shared_mb);
        row += Format(",%lu,%.1f,%.1f,%lu,%lu,%lu,%lu,%.1f,%.1f", ui_processes, ui.private_mb, ui.ws_mb,
                      ui.handles, ui_threads, ui.gdi, ui.user, ui_gpu.util_3d, ui_gpu.dedicated_mb);
        row += "," + CsvField(fg_exe) + Format(",%.1f,%d,", fg_gpu.util_3d, engine.armed ? 1 : 0) +
               CsvField(engine.game) + Format(",%.1f", game_gpu.util_3d);
        row += Format(",%lu,%.1f,%.1f,%.1f,%lu,%.1f", engine.pipelines, engine.video_ring_bytes / mb,
                      engine.video_ring_committed / mb, engine.video_ring_capacity / mb, engine.audio_sources,
                      engine.audio_ring_bytes / mb);
        row += Format(",%llu,%llu,%llu,%llu,%.2f,%.2f,%.2f,%.2f", ticks.ticks, ticks.duplicates,
                      ticks.late, ticks.resyncs, ticks.encode.Percentile(0.50),
                      ticks.encode.Percentile(0.99), ticks.encode.Max(),
                      ticks.wait_overshoot.Percentile(0.99));
        row += Format(",%llu,%llu,%llu", engine.rebuilds, engine.resolution_changes, engine.saves);
        row += Format(",%.0f,%.0f,%llu", engine.audio_dropped_frames / 48.0, engine.audio_late_frames / 48.0,
                      engine.audio_encoder_errors);

        WriteSampleRow(row);

        if (have_prev_) prev_ticks_.KeepMax(engine.ticks);
        else prev_ticks_ = engine.ticks;
        have_prev_       = true;
        prev_wall_       = now;
        prev_proc_cpu_   = proc_cpu;
        prev_thread_cpu_ = thread_cpu;
        prev_sys_idle_   = sys_idle_t;
        prev_sys_total_  = sys_total;
    }

private:
    bool         have_prev_ = false;
    TickCounters prev_ticks_;
    std::chrono::steady_clock::time_point prev_wall_{};
    uint64_t     prev_proc_cpu_ = 0, prev_thread_cpu_ = 0, prev_sys_idle_ = 0, prev_sys_total_ = 0;
    DWORD        prev_ui_pid_ = 0;
};

void EmitTransitions(const EngineSample& prev, const EngineSample& cur) {
    if (cur.armed != prev.armed) Telemetry::Event(cur.armed ? "armed" : "disarmed", "");
    if (cur.game != prev.game) {
        Telemetry::Event("game", "name=%s pid=%lu", cur.game.c_str(),
                         static_cast<unsigned long>(cur.game_pid));
    }
    if (cur.rebuilds > prev.rebuilds)
        Telemetry::Event("pipeline_rebuild", "total=%llu", cur.rebuilds);
    if (cur.resolution_changes > prev.resolution_changes)
        Telemetry::Event("resolution_change", "total=%llu", cur.resolution_changes);
}

}  // namespace

bool GetProcessRssMb(double& ws_mb, double& private_mb) {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                                 sizeof(pmc)))
        return false;
    ws_mb      = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    private_mb = static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
    return true;
}

double telemetry_detail::UptimeSeconds() {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return 0.0;
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    return static_cast<double>(FileTimeTo100ns(now) - FileTimeTo100ns(created)) / 1e7;
}

double Telemetry::LastGpuDedicatedMb() {
    return Enabled() ? g_last_dedicated_mb.load(std::memory_order_relaxed) : -1.0;
}

TelemetrySampler::TelemetrySampler(Probe probe, std::chrono::seconds interval)
    : probe_(std::move(probe)), interval_(interval), thread_(&TelemetrySampler::Run, this) {}

TelemetrySampler::~TelemetrySampler() {
    running_.store(false, std::memory_order_release);
    if (thread_.joinable()) thread_.join();
}

void TelemetrySampler::Run() {
    Log::SetThreadName("telemetry");
    SampleWriter writer;
    EngineSample prev;
    bool have_prev = false;
    auto next_sample = std::chrono::steady_clock::now();

    while (running_.load(std::memory_order_acquire)) {
        if (Telemetry::Enabled()) {
            const EngineSample cur = probe_();
            if (have_prev) EmitTransitions(prev, cur);
            prev = cur;
            have_prev = true;
            if (std::chrono::steady_clock::now() >= next_sample) {
                writer.Write(cur);
                next_sample = std::chrono::steady_clock::now() + interval_;
            }
        } else {
            have_prev = false;
        }
        // Short slices so shutdown doesn't wait out a full poll.
        for (auto slept = std::chrono::milliseconds(0);
             slept < kPollInterval && running_.load(std::memory_order_acquire);
             slept += std::chrono::milliseconds(200)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }
}

}  // namespace ombra
