#include "ombra/panel_process.h"

#include "ombra/log.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace ombra {
namespace {

constexpr uint32_t kRelaunchMaxMs = 60000;

uint64_t NowMs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

}  // namespace

PanelProcess::PanelProcess(Launch launch, Prepare prepare, Times times)
    : launch_(std::move(launch)), prepare_(std::move(prepare)), times_(times) {}

void PanelProcess::Show(std::optional<PanelFeed> feed) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_ || (!feed && !feed_)) return;
    feed_  = std::move(feed);
    fresh_ = true;
    if (!thread_.joinable()) {
        wake_.emplace();
        stop_.emplace();
        if (!wake_->Valid() || !stop_->Valid()) {
            Log::Warn("panels: no events: none are drawn");
            wake_.reset();
            stop_.reset();
            return;
        }
        thread_ = std::thread([this] { Run(); });
    }
    wake_->Set();
}

void PanelProcess::Refresh() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_ || !feed_ || !wake_) return;
    fresh_ = true;
    wake_->Set();
}

void PanelProcess::Stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
        if (stop_) stop_->Set();
    }
    if (thread_.joinable()) thread_.join();
    wake_.reset();
    stop_.reset();
}

void PanelProcess::Run() {
    Log::SetThreadName("panels");
    std::optional<PanelFeed> feed;
    uint32_t                 game    = 0;
    bool                     unsent  = false;
    uint64_t                 send_at = 0;
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopped_) break;
            if (std::exchange(fresh_, false)) {
                feed   = feed_;
                unsent = true;
                if (feed) game = feed->game_pid;
            }
        }
        const uint64_t now  = NowMs();
        uint32_t       wait = WakeEvent::kForever;
        if (!feed) {
            if (child_ && unsent) {
                unsent  = false;
                end_at_ = now + times_.linger_ms;
                if (!Send(WritePanelFeed({game, {}}))) {
                    End(/*wait=*/false);
                    Failed();
                }
                continue;
            }
            if (child_ && now >= end_at_) End(/*wait=*/true);
            if (child_) wait = static_cast<uint32_t>(end_at_ - now);
        } else if (!child_) {
            if (now < relaunch_at_) {
                wait = static_cast<uint32_t>(relaunch_at_ - now);
            } else {
                if (!Start()) Failed();
                unsent  = true;
                send_at = 0;
                continue;
            }
        } else if (unsent) {
            if (now < send_at) {
                wait = static_cast<uint32_t>(send_at - now);
            } else {
                PanelFeed line = *feed;
                if (prepare_) prepare_(line);
                unsent = false;
                if (!Send(WritePanelFeed(line))) {
                    if (stop_->IsSet()) break;
                    End(/*wait=*/false);
                    Failed();
                }
                send_at = NowMs() + times_.between_lines_ms;
                continue;
            }
        }
        if (WaitForPanelChild(*stop_, *wake_, child_.get(), wait)) {
            End(/*wait=*/false);
            Failed();
        }
    }
    End(/*wait=*/true);
}

bool PanelProcess::Start() {
    child_ = StartPanelChild(launch_);
    if (!child_) return false;
    started_at_ = NowMs();
    return true;
}

bool PanelProcess::Send(const std::string& line) { return child_->Send(line, *stop_, times_.unread_ms); }

void PanelProcess::End(bool wait) {
    if (!child_) return;
    if (wait) child_->Finish(times_.ending_ms);
    child_.reset();
    if (NowMs() - started_at_ >= times_.lasted_ms) failures_ = 0;
}

void PanelProcess::Failed() {
    const uint64_t now   = NowMs();
    const uint32_t delay = static_cast<uint32_t>(
        std::min<uint64_t>(static_cast<uint64_t>(times_.relaunch_ms) << std::min<uint32_t>(failures_, 16), kRelaunchMaxMs));
    ++failures_;
    relaunch_at_ = now + delay;
}

}  // namespace ombra
