#include "ombra/child_process.h"
#include "ombra/child_process_platform.h"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <thread>
#include <utility>

namespace ombra {

using child_process_detail::EndThisProcess;
using child_process_detail::WriteToStdout;

namespace {
// Serializes the child's lines, and its progress with the deadline's verdict: the watchdog decides
// and writes its last lines with no step slipping in between.
std::mutex g_child_mutex;

void WriteLineLocked(const std::string& line) { WriteToStdout(line + "\n"); }

// One child process, one deadline: set by EndChildWhenStuck, moved by ChildStep and ChildProgress.
// Under g_child_mutex.
using Clock = std::chrono::steady_clock;
const Clock::time_point g_child_started = Clock::now();
Clock::time_point       g_last_progress = g_child_started;
uint32_t                g_step_frames   = 0;

uint32_t MsBetween(Clock::time_point from, Clock::time_point to) {
    return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count());
}
}  // namespace

void WriteChildLine(const std::string& line) {
    std::lock_guard<std::mutex> lock(g_child_mutex);
    WriteLineLocked(line);
}

ChildStuck ChildStuckAfter(uint32_t since_start_ms, uint32_t since_progress_ms, uint32_t stall_ms, uint32_t cap_ms) {
    if (since_start_ms >= cap_ms) return ChildStuck::kCap;
    if (since_progress_ms >= stall_ms) return ChildStuck::kStall;
    return ChildStuck::kNo;
}

void EndChildWhenStuck(uint32_t stall_ms, uint32_t cap_ms, std::string line) {
    {
        std::lock_guard<std::mutex> lock(g_child_mutex);
        g_last_progress = Clock::now();
    }
    std::thread([stall_ms, cap_ms, line = std::move(line)] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            std::lock_guard<std::mutex> lock(g_child_mutex);
            const Clock::time_point now   = Clock::now();  // after any progress the lock let in
            const ChildStuck        stuck = ChildStuckAfter(MsBetween(g_child_started, now), MsBetween(g_last_progress, now),
                                                            stall_ms, cap_ms);
            if (stuck == ChildStuck::kNo) continue;
            WriteLineLocked(stuck == ChildStuck::kCap ? "timeout=cap" : "timeout=stall");
            WriteLineLocked(line);
            EndThisProcess(1);
        }
    }).detach();
}

void ChildStep(const std::string& name) {
    std::lock_guard<std::mutex> lock(g_child_mutex);
    g_last_progress = Clock::now();
    g_step_frames   = 0;
    WriteLineLocked("try=" + name);
    WriteLineLocked("step_ms=" + std::to_string(MsBetween(g_child_started, g_last_progress)));
}

void ChildProgress() {
    std::lock_guard<std::mutex> lock(g_child_mutex);
    g_last_progress = Clock::now();
    WriteLineLocked("frames=" + std::to_string(++g_step_frames));
}

}  // namespace ombra
