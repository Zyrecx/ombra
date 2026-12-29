#pragma once

// The Clips preview of an edited clip: plays exactly the parts a save would write, one after the
// other, on a loop. Seeking one engine over a removed part holds the picture for ~0.5 s, so a clip with
// a part cut out gets a second one: it waits, paused, at the next part's start, begins just before the
// current part ends (muted, since an engine needs a moment to start) and takes over there. A clip with
// nothing cut out of its middle uses one engine, as the second costs memory (~120 MB at 1440p120).
//
// UI thread only, as ClipPlayer, whose interface this has.

#include "ombra-ui/clip_player.h"
#include "ombra-ui/mix_source.h"
#include "ombra/clip_ranges.h"

#include <memory>

namespace ombra_ui {

class CutPlayer {
public:
    using State = ClipPlayer::State;

    bool Init(ID3D11Device* device);
    void Open(const std::wstring& path);  // the whole clip, until SetKept
    void Close();                         // both engines let go of the file

    State GetState() const { return Cur().GetState(); }
    const std::wstring& Error() const { return Cur().Error(); }

    // The parts to play (CleanRanges' output), empty for the whole clip, which plays once and stops.
    void SetKept(std::vector<ombra::ClipRange> kept);

    void Play();  // from the playhead; in a removed part or at the end, from the next part kept
    void Pause();
    bool Playing() const { return Joins() ? want_play_ && GetState() != State::Failed && GetState() != State::Empty : Cur().Playing(); }
    void Seek(double seconds);  // anywhere, a removed part too: it can be looked at while paused
    double Position() const { return Cur().Position(); }
    double Duration() const { return Cur().Duration(); }

    void SetMuted(bool muted);
    bool Muted() const { return muted_; }
    void SetVolume(double volume);
    double Volume() const { return Cur().Volume(); }
    void SetRate(double rate);
    double Rate() const { return Cur().Rate(); }
    // An audio track's level, file order, 1 as recorded, 0 silent. Heard within ~0.4 s, what is queued by then.
    void SetTrackGain(size_t index, float gain);

    bool Tick(UINT max_w, UINT max_h);
    ID3D11Texture2D* Frame() const { return Cur().Frame(); }
    // Each engine counts its own textures, so which one is showing is part of the number.
    uint64_t FrameGeneration() const { return (uint64_t{swaps_} << 32) | static_cast<uint32_t>(Cur().FrameGeneration()); }

    bool SecondEngineForTest() const { return players_[1 - cur_] && players_[1 - cur_]->GetState() != State::Empty; }
    uint32_t SwapsForTest() const { return swaps_; }

private:
    ClipPlayer& Cur() const { return *players_[cur_]; }
    bool   Joins() const { return kept_.size() > 1; }
    double PlayFrom(double at) const;    // where Play starts with the playhead at `at`
    size_t PartBefore(double at) const;  // the last kept part starting at or before `at`, 0 before them all
    void   CueNext(double at, UINT max_w, UINT max_h);  // the other engine to the start of the part after `at`'s
    void   StopJoin();

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    std::unique_ptr<ClipPlayer>   players_[2];
    int                           cur_ = 0;
    uint32_t                      swaps_ = 0;
    std::wstring                  path_;
    std::vector<ombra::ClipRange> kept_;
    std::shared_ptr<TrackGains>   gains_ = std::make_shared<TrackGains>();  // both engines
    bool   muted_ = false;       // the user's; the waiting engine is muted whatever this says
    bool   want_play_ = false;   // with joins: playing, also while a join waits for the other engine
    bool   holding_ = false;     // the part ended before the other engine was ready
    bool   no_second_ = false;   // it couldn't be made or can't open this clip: joins seek instead
    // The waiting engine.
    double cue_at_ = -1.0;       // where it was sent, -1 nowhere yet
    bool   cued_ = false;        // its picture there is ready
    bool   joining_ = false;     // it was started for the coming join
};

}  // namespace ombra_ui
