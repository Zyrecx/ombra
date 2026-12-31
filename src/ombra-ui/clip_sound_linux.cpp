#include "ombra-ui/clip_sound_linux.h"

#include "ombra-ui/ffmpeg_clip.h"
#include "ombra/log.h"

extern "C" {
#include <libswresample/swresample.h>
}

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <algorithm>
#include <cmath>
#include <deque>
#include <limits>
#include <utility>
#include <vector>

namespace ombra_ui {

namespace {

constexpr int64_t kRate = ClipMixer::kRate;

class FileMixer final : public ClipMixer {
public:
    FileMixer(std::shared_ptr<TrackGains> gains, const std::atomic<bool>* stop) : ClipMixer(std::move(gains)), stop_(stop) {}

    ~FileMixer() override {
        for (Stream& s : streams_) {
            Drop(s);
            swr_free(&s.convert);
            avcodec_free_context(&s.codec);
        }
        av_frame_free(&frame_);
        av_packet_free(&packet_);
        avformat_close_input(&file_);
    }

    bool Open(const std::wstring& path) {
        file_ = avformat_alloc_context();
        if (!file_ || !frame_ || !packet_) return false;
        if (stop_) file_->interrupt_callback = {[](void* stop) { return static_cast<const std::atomic<bool>*>(stop)->load() ? 1 : 0; },
                                                const_cast<std::atomic<bool>*>(stop_)};
        if (OpenClipFile(&file_, path) < 0) return false;
        bool any = false;
        for (unsigned i = 0; i < file_->nb_streams; ++i) {
            AVStream* s = file_->streams[i];
            if (s->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) {
                s->discard = AVDISCARD_ALL;
                continue;
            }
            Stream t;
            t.stream = s;
            const AVCodec* decoder = avcodec_find_decoder(s->codecpar->codec_id);
            t.codec = decoder ? avcodec_alloc_context3(decoder) : nullptr;
            const bool ok = t.codec && avcodec_parameters_to_context(t.codec, s->codecpar) >= 0 &&
                            (t.codec->pkt_timebase = s->time_base, avcodec_open2(t.codec, decoder, nullptr) >= 0);
            if (!ok) s->discard = AVDISCARD_ALL;
            any |= ok;
            streams_.push_back(std::move(t));
            AddTrack(!ok);
        }
        if (const int video = av_find_best_stream(file_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0); video >= 0)
            zero_s_ = static_cast<double>(ClipStart(file_->streams[video])) * av_q2d(file_->streams[video]->time_base);
        return any;
    }

private:
    struct Stream {
        AVStream*             stream  = nullptr;
        AVCodecContext*       codec   = nullptr;
        SwrContext*           convert = nullptr;  // to 48 kHz stereo; made with the first frame
        std::deque<AVPacket*> packets;            // read while looking for another track's
        bool                  drained = false;    // told that no more packets come
    };

    static void Drop(Stream& s) {
        for (AVPacket* p : s.packets) av_packet_free(&p);
        s.packets.clear();
    }

    int64_t FrameOf(const Stream& s, int64_t ts) const {
        return std::llround((static_cast<double>(ts) * av_q2d(s.stream->time_base) - zero_s_) * static_cast<double>(kRate));
    }

    void Rewind(int64_t frame) override {
        const double at = static_cast<double>(frame) / static_cast<double>(kRate) + zero_s_;
        // A seek takes every track to where the one it names landed. So it names the one with sound closest
        // before `at` (one may have ended long before), else the one that starts first.
        const AVStream* lead = nullptr;
        double          lead_s = 0.0;
        for (const Stream& s : streams_) {
            if (s.stream->discard == AVDISCARD_ALL) continue;
            const double  tick = av_q2d(s.stream->time_base);
            const int     i = av_index_search_timestamp(s.stream, static_cast<int64_t>(at / tick), AVSEEK_FLAG_BACKWARD);
            const AVIndexEntry* e = avformat_index_get_entry(s.stream, (std::max)(i, 0));
            // Without an entry its place isn't known yet (a file in fragments): only for want of another.
            const double there = e ? static_cast<double>(e->timestamp) * tick : (std::numeric_limits<double>::max)();
            const bool   before = there <= at, lead_before = lead && lead_s <= at;
            if (lead && (before != lead_before ? lead_before : before ? there <= lead_s : there >= lead_s)) continue;
            lead = s.stream;
            lead_s = there;
        }
        if (lead) av_seek_frame(file_, lead->index, static_cast<int64_t>(at / av_q2d(lead->time_base)), AVSEEK_FLAG_BACKWARD);
        for (Stream& s : streams_) {
            Drop(s);
            s.drained = false;
            swr_free(&s.convert);
            if (s.stream->discard != AVDISCARD_ALL) avcodec_flush_buffers(s.codec);
        }
        ended_ = false;
        reached_ = 0;
    }

    bool Decode(size_t track, int64_t until) override {
        Stream& s = streams_[track];
        for (;;) {
            const int got = avcodec_receive_frame(s.codec, frame_);
            if (got == 0) {
                Take(track);
                av_frame_unref(frame_);
                return true;
            }
            if (got == AVERROR_INVALIDDATA) continue;
            if (got != AVERROR(EAGAIN) || s.drained) {
                End(track);
                return true;
            }
            while (s.packets.empty() && !ended_) {
                // A track that stops early, or has a long gap: not the whole file at once to find out.
                if (reached_ > until + 2 * kRate) return false;
                if (av_read_frame(file_, packet_) < 0) {
                    ended_ = true;
                    break;
                }
                for (Stream& to : streams_) {
                    if (to.stream->index != packet_->stream_index || to.stream->discard == AVDISCARD_ALL) continue;
                    if (packet_->pts != AV_NOPTS_VALUE) reached_ = (std::max)(reached_, FrameOf(to, packet_->pts));
                    if (AVPacket* kept = av_packet_clone(packet_)) to.packets.push_back(kept);
                }
                av_packet_unref(packet_);
            }
            if (s.packets.empty()) {
                s.drained = true;
                avcodec_send_packet(s.codec, nullptr);  // what it still holds comes out
                continue;
            }
            AVPacket* next = s.packets.front();
            s.packets.pop_front();
            avcodec_send_packet(s.codec, next);  // a damaged one is passed over
            av_packet_free(&next);
        }
    }

    void Take(size_t track) {
        Stream& s = streams_[track];
        if (!s.convert) {
            const AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
            const double whole[] = {1.0, 1.0};  // one channel goes to both as it is; FFmpeg would take 3 dB off
            const bool   mono = frame_->ch_layout.nb_channels == 1;
            if (swr_alloc_set_opts2(&s.convert, &stereo, AV_SAMPLE_FMT_FLT, static_cast<int>(kRate), &frame_->ch_layout,
                                    static_cast<AVSampleFormat>(frame_->format), frame_->sample_rate, 0, nullptr) < 0 ||
                (mono && swr_set_matrix(s.convert, whole, 1) < 0) || swr_init(s.convert) < 0) {
                swr_free(&s.convert);
                End(track);
                return;
            }
        }
        const int64_t held = swr_get_delay(s.convert, kRate);
        const int     room = swr_get_out_samples(s.convert, frame_->nb_samples);
        if (room <= 0) return;
        pcm_.resize(static_cast<size_t>(room) * kChannels);
        uint8_t* const to[] = {reinterpret_cast<uint8_t*>(pcm_.data())};
        const int      n    = swr_convert(s.convert, to, room, const_cast<const uint8_t**>(frame_->extended_data), frame_->nb_samples);
        if (n > 0 && frame_->best_effort_timestamp != AV_NOPTS_VALUE)
            Append(track, FrameOf(s, frame_->best_effort_timestamp) - held, pcm_.data(), static_cast<size_t>(n));
    }

    const std::atomic<bool>* const stop_;
    AVFormatContext*    file_   = nullptr;
    AVFrame*            frame_ = av_frame_alloc();
    AVPacket*           packet_ = av_packet_alloc();
    std::vector<Stream> streams_;  // by track
    std::vector<float>  pcm_;
    double              zero_s_ = 0.0;
    int64_t             reached_ = 0;  // how far the file was read
    bool                ended_ = false;
};

}  // namespace

std::unique_ptr<ClipMixer> OpenClipMixer(const std::wstring& path, std::shared_ptr<TrackGains> gains, const std::atomic<bool>* stop) {
    auto mixer = std::make_unique<FileMixer>(std::move(gains), stop);
    if (!mixer->Open(path)) return nullptr;
    return mixer;
}

void PlayClock::Set(const Now& now) {
    const uint32_t turn = turn_.load(std::memory_order_relaxed);
    turn_.store(turn + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    at_.store(now.at, std::memory_order_relaxed);
    rate_.store(now.rate, std::memory_order_relaxed);
    from_ns_.store(now.from_ns, std::memory_order_relaxed);
    running_.store(now.running, std::memory_order_relaxed);
    playing_.store(now.playing, std::memory_order_relaxed);
    cue_.store(now.cue, std::memory_order_relaxed);
    turn_.store(turn + 2, std::memory_order_release);
}

PlayClock::Now PlayClock::Get() const {
    for (;;) {
        const uint32_t turn = turn_.load(std::memory_order_acquire);
        const Now now{at_.load(std::memory_order_relaxed),      from_ns_.load(std::memory_order_relaxed),
                      rate_.load(std::memory_order_relaxed),    running_.load(std::memory_order_relaxed),
                      playing_.load(std::memory_order_relaxed), cue_.load(std::memory_order_relaxed)};
        std::atomic_thread_fence(std::memory_order_acquire);
        if (!(turn & 1) && turn_.load(std::memory_order_relaxed) == turn) return now;
    }
}

// One PipeWire stream, silent and at rest until SetActive.
class ClipSound::Output {
public:
    explicit Output(ClipSound& sound) : sound_(sound) {
        static const bool started = [] { pw_init(nullptr, nullptr); return true; }();
        (void)started;
        loop_ = pw_thread_loop_new("clip-sound", nullptr);
        if (!loop_) return;
        static const pw_stream_events events = [] {
            pw_stream_events e{};
            e.version       = PW_VERSION_STREAM_EVENTS;
            e.state_changed = [](void* self, pw_stream_state, pw_stream_state now, const char* why) {
                auto* o = static_cast<Output*>(self);
                if (now != PW_STREAM_STATE_ERROR && now != PW_STREAM_STATE_UNCONNECTED) return;
                if (!o->lost_.exchange(true) && !o->closing_) ombra::Log::Warn("clips: PipeWire stopped the preview's sound (%s)", why ? why : "disconnected");
            };
            e.process = [](void* self) { static_cast<Output*>(self)->Process(); };
            return e;
        }();
        stream_ = pw_stream_new_simple(pw_thread_loop_get_loop(loop_), "Ombra clip preview",
                                       pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback", PW_KEY_MEDIA_ROLE, "Movie",
                                                         PW_KEY_APP_NAME, "Ombra", PW_KEY_NODE_LATENCY, "480/48000", nullptr),
                                       &events, this);
        if (!stream_) return;
        uint8_t         room[1024];
        spa_pod_builder pod = SPA_POD_BUILDER_INIT(room, sizeof room);
        spa_audio_info_raw format{};
        format.format      = SPA_AUDIO_FORMAT_F32;
        format.rate        = static_cast<uint32_t>(kRate);
        format.channels    = 2;
        format.position[0] = SPA_AUDIO_CHANNEL_FL;
        format.position[1] = SPA_AUDIO_CHANNEL_FR;
        const spa_pod* params[] = {spa_format_audio_raw_build(&pod, SPA_PARAM_EnumFormat, &format)};
        const auto flags = static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS | PW_STREAM_FLAG_INACTIVE);
        if (pw_stream_connect(stream_, PW_DIRECTION_OUTPUT, PW_ID_ANY, flags, params, 1) < 0 || pw_thread_loop_start(loop_) < 0) return;
        good_ = true;
    }

    ~Output() {
        closing_ = true;
        if (loop_) pw_thread_loop_stop(loop_);
        if (stream_) pw_stream_destroy(stream_);
        if (loop_) pw_thread_loop_destroy(loop_);
    }

    bool Good() const { return good_ && !lost_; }
    bool Active() const { return active_; }
    void SetActive(bool on) {
        if (active_ == on) return;
        active_ = on;
        pw_thread_loop_lock(loop_);
        pw_stream_set_active(stream_, on);
        pw_thread_loop_unlock(loop_);
    }

private:
    void Process() {
        pw_buffer* b = pw_stream_dequeue_buffer(stream_);
        if (!b) return;
        spa_data& d = b->buffer->datas[0];
        if (d.data) {
            constexpr uint32_t kFrame = 2 * sizeof(float);
            uint64_t n = d.maxsize / kFrame;
            if (b->requested) n = (std::min<uint64_t>)(n, b->requested);
            pw_time t{};
            int64_t at = SteadyNs();
            if (pw_stream_get_time_n(stream_, &t, sizeof t) == 0 && t.now > 0) {
                at = t.now + static_cast<int64_t>(t.queued + t.buffered) * 1'000'000'000 / kRate;
                if (t.rate.denom) at += t.delay * 1'000'000'000 * t.rate.num / t.rate.denom;
            }
            sound_.Render(static_cast<float*>(d.data), n, at);
            d.chunk->offset = 0;
            d.chunk->stride = kFrame;
            d.chunk->size   = static_cast<uint32_t>(n * kFrame);
            b->size         = n;
        }
        pw_stream_queue_buffer(stream_, b);
    }

    ClipSound&        sound_;
    pw_thread_loop*   loop_   = nullptr;
    pw_stream*        stream_ = nullptr;
    bool              good_ = false, active_ = false;
    std::atomic<bool> lost_{false}, closing_{false};
};

ClipSound::ClipSound(const PlayClock& clock, std::shared_ptr<TrackGains> gains, bool output)
    : clock_(clock), gains_(std::move(gains)), with_output_(output) {
    thread_ = std::thread([this] { Run(); });
}

ClipSound::~ClipSound() {
    {
        const std::lock_guard lock(mutex_);
        quit_ = stop_ = true;
    }
    wake_.notify_one();
    thread_.join();
}

void ClipSound::Open(const std::wstring& path) {
    {
        const std::lock_guard lock(mutex_);
        path_ = path;
        reopen_ = changed_ = stop_ = true;
    }
    wake_.notify_one();
}

void ClipSound::Wake() {
    {
        const std::lock_guard lock(mutex_);
        changed_ = true;
    }
    wake_.notify_one();
}

void ClipSound::Cue(const PlayClock::Now& now) {
    const int64_t from = std::llround(now.At(SteadyNs()) * static_cast<double>(kRate));
    mixer_->Seek(from);
    stretch_.Start(now.rate);
    const std::lock_guard lock(cue_mutex_);
    cue_ = now.cue;
    cue_at_ = static_cast<double>(from) / static_cast<double>(kRate);
    cue_rate_ = now.rate;
    cued_ = true;
    read_ = written_ = 0;
}

bool ClipSound::Fill() {
    const int64_t w = written_.load(std::memory_order_relaxed);
    if (w - read_.load(std::memory_order_acquire) + TimeStretch::kHop > kAhead) return false;
    float piece[TimeStretch::kHop * 2];
    if (cue_rate_ == 1.0) mixer_->Read(piece, TimeStretch::kHop);
    else stretch_.Next(piece, [this](float* to, int64_t frames) { mixer_->Read(to, frames); });
    for (int64_t i = 0; i < TimeStretch::kHop; ++i)
        for (int64_t c = 0; c < 2; ++c) ring_[static_cast<size_t>(((w + i) & (kRing - 1)) * 2 + c)] = piece[i * 2 + c];
    written_.store(w + TimeStretch::kHop, std::memory_order_release);
    return true;
}

void ClipSound::Run() {
    ombra::Log::SetThreadName("clip-sound");
    using namespace std::chrono_literals;
    bool tried = false, was_playing = false;
    auto idle_from = std::chrono::steady_clock::now();
    for (;;) {
        // Paused, there is nothing to do until something changes; playing, there is room again soon.
        const bool at_rest = !was_playing && !(output_ && output_->Active());
        std::unique_lock lock(mutex_);
        const auto something = [this] { return changed_ || quit_; };
        if (at_rest) wake_.wait(lock, something);
        else wake_.wait_for(lock, was_playing ? 50ms : 200ms, something);
        if (quit_) break;
        changed_ = false;
        const bool reopen = std::exchange(reopen_, false);
        const std::wstring path = reopen ? path_ : std::wstring();
        stop_ = false;
        lock.unlock();

        if (reopen) {
            {
                const std::lock_guard stop(cue_mutex_);
                cued_ = false;
            }
            mixer_.reset();
            if (!path.empty()) mixer_ = OpenClipMixer(path, gains_, &stop_);
        }
        const PlayClock::Now now = clock_.Get();
        const bool playing = now.playing && mixer_;
        if (playing && !was_playing) tried = false;
        was_playing = playing;
        if (playing) {
            // Asked for again with each Play: the sound server may have come back.
            if (with_output_ && !tried && (!output_ || !output_->Good())) {
                output_.reset();
                output_ = std::make_unique<Output>(*this);
                if (!output_->Good()) {
                    ombra::Log::Warn("clips: no PipeWire; the preview plays without sound");
                    output_.reset();
                }
            }
            tried = true;
            if (output_) output_->SetActive(true);
            idle_from = std::chrono::steady_clock::now();
        } else if (output_ && output_->Active() && std::chrono::steady_clock::now() - idle_from > 1s) {
            output_->SetActive(false);  // a sound card can sleep
        }
        if (!mixer_) continue;
        if (!cued_ || cue_ != now.cue) Cue(now);
        bool more = true;
        while (more) {
            {
                const std::lock_guard again(mutex_);
                if (changed_ || quit_) break;
            }
            more = Fill();
        }
        if (!more) full_cue_ = cue_;
    }
    output_.reset();
}

void ClipSound::Render(float* out, size_t frames, int64_t at_ns) {
    constexpr float   kStep = 1.0f / 240.0f;  // 5 ms from silent to full, or it clicks
    constexpr int64_t kOff  = kRate * 30 / 1000;  // further off than this it jumps to where it should be
    const auto        n     = static_cast<int64_t>(frames);
    const PlayClock::Now now = clock_.Get();
    int64_t silent = n, count = 0, r = 0;
    const std::unique_lock lock(cue_mutex_, std::try_to_lock);  // held only when the sound starts over anyway
    if (lock && cued_ && now.running && now.cue == cue_) {
        const double at = now.at + static_cast<double>(at_ns - now.from_ns) * 1e-9 * now.rate;
        const int64_t due = std::llround((at - cue_at_) / now.rate * static_cast<double>(kRate));
        const int64_t w = written_.load(std::memory_order_acquire);
        r = read_.load(std::memory_order_relaxed);
        silent = 0;
        if (!in_time_ || std::abs(due - r) > kOff) {
            if (in_time_) presence_ = 0.0f;
            r += std::clamp<int64_t>(due - r, 0, w - r);
            silent = std::clamp<int64_t>(r - due, 0, n);
        }
        count = (std::min)(n - silent, w - r);
        in_time_ = count == n - silent && (in_time_ || count > 0);
    } else {
        in_time_ = false;
    }
    const float level = level_;
    for (int64_t i = 0; i < n; ++i) {
        const int64_t k = i - silent;
        const bool sounds = k >= 0 && k < count;
        if (sounds)
            for (int64_t c = 0; c < 2; ++c) last_[static_cast<size_t>(c)] = ring_[static_cast<size_t>(((r + k) & (kRing - 1)) * 2 + c)];
        gain_ += std::clamp(level - gain_, -kStep, kStep);
        presence_ = std::clamp(presence_ + (sounds ? kStep : -kStep), 0.0f, 1.0f);
        for (size_t c = 0; c < 2; ++c) out[static_cast<size_t>(i) * 2 + c] = last_[c] * gain_ * presence_;
    }
    if (silent < n || count) read_.store(r + count, std::memory_order_release);
}

}  // namespace ombra_ui
