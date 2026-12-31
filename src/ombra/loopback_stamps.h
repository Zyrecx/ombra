// The packets a sound capture delivers, and the repair of Windows loopback stamps that can't be true.
// Pure code: no audio API.
#pragma once

#include <cstdint>
#include <functional>
#include <vector>

namespace ombra {

struct PcmPacket {
    std::vector<int16_t> samples;         // interleaved stereo s16, 48 kHz
    int64_t               qpc_ticks = 0;  // raw QPC ticks (converted from WASAPI's 100ns units)
    bool                   discontinuity = false;  // AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY
};

// A loopback stream delivers nothing while its endpoint plays nothing. When sound resumes, the
// first buffer's worth of packets can carry stamps that continue from before the silence: on
// 2026-10-12 two 200 ms runs arrived stamped 14 s and 47 s old, each ~20 ms after the last packet
// before the silence, with no discontinuity flag (so no overflow, and no stalled thread). They
// landed behind the hub's encode cursor and were dropped (audio_late_ms). Some endpoints also stamp
// every packet far ahead of the clock (2^32 x 10 ms, and four times that), with no TIMESTAMP_ERROR
// flag, also after a reopen. A true stamp can't be older than the buffer holds, nor well ahead of
// the time the packet was read, so a drain pass's packets outside that window are held, then stamped
// back to back by frame count:
// - ending at the next true stamp, if one follows in the same pass;
// - else, if the newest is stale, ending where the pass started reading;
// - else the stamps run ahead: the newest is placed at its read time, and that offset is subtracted
//   from the packets that follow, which keeps the device's own spacing. It is dropped once a raw
//   stamp is true again, and learned anew when a corrected stamp leaves the window.
// One pass per packet or one pass for the whole run both come out right. A whole-run burst starts
// one buffer before now, so the hub's kLagSeconds must exceed the buffer. Capture thread only.
class LoopbackStampRepair {
public:
    using Emit = std::function<void(const PcmPacket&)>;
    // Stamps are capped here, so no difference between two of them can overflow.
    static constexpr int64_t kMaxStamp = INT64_MAX / 4;

    // `capacity_ticks`: the client's buffer (GetBufferSize) in QPC ticks; shared mode can round
    // the requested duration up.
    void SetCapacity(int64_t capacity_ticks, int64_t qpc_freq);
    void BeginPass(int64_t now_qpc);
    // `read_qpc`: when this packet was read. A long pass can read a true packet stamped after BeginPass.
    void Push(PcmPacket&& packet, const Emit& emit, int64_t read_qpc);
    void EndPass(const Emit& emit);

    // A finished run of restamped packets, once, for one log line (it may span passes).
    struct Run {
        int64_t raw_age_ticks = 0;  // how old the first packet's own stamp was (negative: ahead)
        int64_t frames        = 0;
        int     packets       = 0;
        int     passes        = 0;
        int64_t span_ticks    = 0;  // first pass to last pass: ~0 for a burst, ~the run for a trickle
    };
    bool TakeFinishedRun(Run& out);

    // How far ahead the stamps are, once per new offset, for one log line.
    bool TakeLearnedOffset(int64_t& ticks);

private:
    void Flush(int64_t end_qpc, const Emit& emit);
    void FinishRun();

    int64_t                max_age_ticks_   = 0;
    int64_t                max_ahead_ticks_ = 0;
    int64_t                qpc_freq_        = 1;
    int64_t                pass_qpc_        = 0;
    bool                   pass_had_held_   = false;
    std::vector<PcmPacket> held_;
    bool                   held_ahead_      = false;  // the newest held packet is stamped ahead
    int64_t                held_read_qpc_   = 0;      // when it was read
    int64_t                offset_ticks_    = 0;      // subtracted from every stamp; 0 = none learned
    int64_t                logged_offset_ticks_ = 0;
    bool                   offset_unlogged_ = false;
    bool                   run_active_      = false;
    int64_t                run_first_pass_qpc_ = 0;
    Run                    run_{};
    bool                   finished_        = false;
    Run                    finished_run_{};
};

}  // namespace ombra
