#include "ombra-ui/cut_player.h"

#include "ombra/log.h"

#include <algorithm>
#include <limits>

namespace ombra_ui {

namespace {
// How long before a join the waiting engine starts. Windows, measured over cuts of a 1080p60 and a
// 1440p120 clip: the picture then holds ~40 ms.
constexpr double kJoinLeadS = ClipPlayer::kStartS;
constexpr double kEnd = (std::numeric_limits<double>::max)();
}  // namespace

bool CutPlayer::Init(ID3D11Device* device) {
    device_ = device;
    players_[0] = ClipPlayer::Make();
    return players_[0]->Init(device, gains_);
}

void CutPlayer::StopJoin() {
    if (joining_) {
        players_[1 - cur_]->Pause();
        cue_at_ = -1.0;  // it has moved on from there
        cued_ = false;
    }
    joining_ = false;
}

void CutPlayer::Open(const std::wstring& path) {
    Close();
    path_ = path;
    Cur().Open(path);
}

void CutPlayer::Close() {
    for (const auto& p : players_)
        if (p) p->Close();
    Cur().SetMuted(muted_);
    path_.clear();
    kept_.clear();
    gains_->Reset();
    want_play_ = holding_ = no_second_ = cued_ = joining_ = false;
    cue_at_ = -1.0;
}

void CutPlayer::SetKept(std::vector<ombra::ClipRange> kept) {
    if (kept == kept_) return;
    const bool joined = Joins();
    StopJoin();
    const bool resume = holding_;
    holding_ = false;
    if (!joined) want_play_ = Cur().Playing();
    kept_ = std::move(kept);
    if (kept_.empty()) Cur().SetLoop(0.0, 0.0);
    // With joins Tick decides where a part ends; this only names where an ended clip starts over.
    else Cur().SetLoop(kept_.front().start_s, Joins() ? kEnd : kept_.front().end_s);
    if (!Joins() && players_[1 - cur_]) {
        players_[1 - cur_]->Close();
        cued_ = false;
        cue_at_ = -1.0;
    }
    if (resume) Play();
    // Several parts: Tick does it.
    if (!Joins() && !kept_.empty() && Cur().Playing() && Position() < kept_.front().start_s - 0.05) Cur().Seek(kept_.front().start_s);
}

size_t CutPlayer::PartBefore(double at) const {
    size_t part = 0;
    // A seek can land a hair before the time asked for.
    while (part + 1 < kept_.size() && kept_[part + 1].start_s <= at + 0.005) ++part;
    return part;
}

double CutPlayer::PlayFrom(double at) const {
    if (kept_.empty()) return at;
    for (const ombra::ClipRange& r : kept_) {
        if (at < r.start_s - 0.005) return r.start_s;
        if (at < r.end_s - 0.05) return at;
    }
    return kept_.front().start_s;
}

void CutPlayer::Play() {
    want_play_ = true;
    if (GetState() == State::Ready) {
        const double at = Position(), from = PlayFrom(at);
        if (from != at) Seek(from);
    }
    holding_ = false;
    Cur().Play();
}

void CutPlayer::Pause() {
    want_play_ = holding_ = false;
    StopJoin();
    Cur().Pause();
}

void CutPlayer::Seek(double seconds) {
    StopJoin();
    Cur().Seek(seconds);
    if (!holding_) return;
    holding_ = false;
    Cur().Play();
}

void CutPlayer::SetMuted(bool muted) {
    muted_ = muted;
    Cur().SetMuted(muted);
}

void CutPlayer::SetVolume(double volume) {
    for (const auto& p : players_)
        if (p) p->SetVolume(volume);
}

void CutPlayer::SetRate(double rate) {
    for (const auto& p : players_)
        if (p) p->SetRate(rate);
}

void CutPlayer::SetTrackGain(size_t index, float gain) {
    if (index < TrackGains::kMax) gains_->gain[index] = gain;
}

void CutPlayer::CueNext(double at, uint32_t max_w, uint32_t max_h) {
    if (no_second_ || joining_) return;
    std::unique_ptr<ClipPlayer>& next = players_[1 - cur_];
    if (!next) {
        next = ClipPlayer::Make();
        if (!next->Init(device_, gains_)) {
            next.reset();
            no_second_ = true;
            return;
        }
    }
    if (next->GetState() == State::Empty) {
        next->SetMuted(true);
        next->SetVolume(Cur().Volume());
        next->SetRate(Cur().Rate());
        next->Open(path_);
        cued_ = false;
        cue_at_ = -1.0;
    }
    const bool seeking = next->Seeking();
    next->Tick(max_w, max_h);
    if (next->GetState() == State::Failed) {
        ombra::Log::Warn("clips: the second preview engine failed; joins seek instead");
        next->Close();
        no_second_ = true;
        return;
    }
    if (next->GetState() != State::Ready) return;
    const double to = kept_[(PartBefore(at) + 1) % kept_.size()].start_s;
    if (cue_at_ != to) {
        cued_ = false;
        if (seeking) return;  // a dragged edit moves the target every frame: one seek at a time
        next->Seek(to);
        cue_at_ = to;
        return;
    }
    // Ticked since the seek ended, so its texture has the part's first frame.
    if (!seeking) cued_ = true;
}

bool CutPlayer::Tick(uint32_t max_w, uint32_t max_h) {
    if (!Joins() || GetState() != State::Ready) return Cur().Tick(max_w, max_h);

    const bool ended = Cur().Ended();
    const double at = ended ? kEnd : Position();
    CueNext(at, max_w, max_h);
    if (!want_play_ || (Cur().Seeking() && !holding_)) return Cur().Tick(max_w, max_h);
    if (at < kept_.front().start_s - 0.05) {
        Cur().Seek(kept_.front().start_s);
        return Cur().Tick(max_w, max_h);
    }

    ClipPlayer* next = no_second_ ? nullptr : players_[1 - cur_].get();
    const size_t part = PartBefore(at);
    if (at < kept_[part].end_s) {
        if (next && cued_ && !joining_ && at >= kept_[part].end_s - kJoinLeadS * Rate()) {
            next->Play();
            joining_ = true;
        }
        return Cur().Tick(max_w, max_h);
    }
    // The part is over: nothing after its end is drawn or heard.
    if (!next) {
        Cur().Seek(kept_[(part + 1) % kept_.size()].start_s);
        if (ended) Cur().Play();  // the clip's end stopped it
        return Cur().Tick(max_w, max_h);
    }
    if (!cued_) {
        if (!holding_) Cur().Pause();
        holding_ = true;
        return false;
    }
    if (!joining_) next->Play();
    next->SetMuted(muted_);
    Cur().SetMuted(true);
    Cur().Pause();
    cur_ = 1 - cur_;
    ++swaps_;
    joining_ = holding_ = cued_ = false;
    cue_at_ = -1.0;
    Cur().SetLoop(kept_.front().start_s, kEnd);
    Cur().Tick(max_w, max_h);
    return true;
}

}  // namespace ombra_ui
