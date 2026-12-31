#include "ombra/loopback_stamps.h"

#include <algorithm>
#include <cstdlib>
#include <utility>

namespace ombra {

void LoopbackStampRepair::SetCapacity(int64_t capacity_ticks, int64_t qpc_freq) {
    *this     = {};
    qpc_freq_ = qpc_freq;
    // 100 ms of margin over the buffer, and ahead of the read: a true stamp never gets near either,
    // even after an overflow. Unknown capacity turns the repair off rather than guessing.
    if (capacity_ticks <= 0) return;
    max_ahead_ticks_ = qpc_freq / 10;
    max_age_ticks_   = capacity_ticks + max_ahead_ticks_;
}

void LoopbackStampRepair::BeginPass(int64_t now_qpc) {
    pass_qpc_      = now_qpc;
    pass_had_held_ = false;
}

void LoopbackStampRepair::Push(PcmPacket&& packet, const Emit& emit, int64_t read_qpc) {
    if (max_age_ticks_ == 0) {
        emit(packet);
        return;
    }
    const int64_t raw = packet.qpc_ticks = (std::min)(packet.qpc_ticks, kMaxStamp);
    const auto    valid = [&](int64_t stamp, int64_t max_ahead) {
        return pass_qpc_ - stamp <= max_age_ticks_ && stamp - read_qpc <= max_ahead;
    };

    if (offset_ticks_ != 0) {
        // The raw stamp first: after a glitch shorter than the buffer, a true stamp minus the offset
        // still looks valid, and the offset would stay for good. Half the margin, so that a lead near
        // the full margin doesn't switch back and forth.
        if (!valid(raw, max_ahead_ticks_ / 2) && valid(raw - offset_ticks_, max_ahead_ticks_)) {
            packet.qpc_ticks = raw - offset_ticks_;
            emit(packet);
            return;
        }
        offset_ticks_ = 0;
    }

    if (!valid(raw, max_ahead_ticks_)) {
        if (!run_active_) {
            run_active_         = true;
            run_                = {};
            run_.raw_age_ticks  = pass_qpc_ - raw;
            run_first_pass_qpc_ = pass_qpc_;
        }
        if (!pass_had_held_) {
            pass_had_held_   = true;
            run_.passes     += 1;
            run_.span_ticks  = pass_qpc_ - run_first_pass_qpc_;
        }
        held_ahead_    = raw > read_qpc;
        held_read_qpc_ = read_qpc;
        held_.push_back(std::move(packet));
        return;
    }
    if (!held_.empty()) Flush((std::min)(pass_qpc_, raw), emit);
    if (run_active_) FinishRun();
    emit(packet);
}

void LoopbackStampRepair::EndPass(const Emit& emit) {
    if (!held_.empty() && held_ahead_) {
        // Nothing true followed: take the newest packet as stamped when it was read. The rest are laid
        // back to back before it, as some can also be stale.
        const PcmPacket& last   = held_.back();
        const int64_t    length = static_cast<int64_t>(last.samples.size() / 2) * qpc_freq_ / 48000;
        offset_ticks_           = last.qpc_ticks - held_read_qpc_;
        if (std::abs(offset_ticks_ - logged_offset_ticks_) > max_ahead_ticks_) {
            logged_offset_ticks_ = offset_ticks_;
            offset_unlogged_     = true;
        }
        Flush(held_read_qpc_ + length, emit);
        run_active_ = false;  // logged as an offset, not as a run
        return;
    }
    if (!held_.empty()) Flush(pass_qpc_, emit);
    if (run_active_ && !pass_had_held_) FinishRun();
}

void LoopbackStampRepair::Flush(int64_t end_qpc, const Emit& emit) {
    int64_t total = 0;
    for (const PcmPacket& p : held_) total += static_cast<int64_t>(p.samples.size() / 2);
    const int64_t start = end_qpc - total * qpc_freq_ / 48000;
    int64_t       done  = 0;
    for (PcmPacket& p : held_) {
        p.qpc_ticks = start + done * qpc_freq_ / 48000;
        done += static_cast<int64_t>(p.samples.size() / 2);
        emit(p);
    }
    run_.frames  += total;
    run_.packets += static_cast<int>(held_.size());
    held_.clear();
}

void LoopbackStampRepair::FinishRun() {
    run_active_   = false;
    finished_     = true;
    finished_run_ = run_;
}

bool LoopbackStampRepair::TakeFinishedRun(Run& out) {
    if (!finished_) return false;
    finished_ = false;
    out       = finished_run_;
    return true;
}

bool LoopbackStampRepair::TakeLearnedOffset(int64_t& ticks) {
    if (!offset_unlogged_) return false;
    offset_unlogged_ = false;
    ticks            = logged_offset_ticks_;
    return true;
}

}  // namespace ombra
