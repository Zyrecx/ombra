// WASAPI loopback capture.
//
// Captures the default render endpoint's loopback stream (AUDCLNT_STREAMFLAGS_LOOPBACK),
// event-driven on a dedicated thread, and delivers converted s16 stereo 48 kHz packets to a
// caller-supplied callback. Each packet's timestamp is in **raw QueryPerformanceCounter ticks**,
// the same unit `AuDescriptor::qpc` (ring.h) uses — WASAPI's own `pu64QPCPosition` is documented
// in fixed 100-nanosecond units regardless of the machine's actual QPC frequency, so it is
// converted at the capture boundary rather than carried through raw. Comparing
// an unconverted 100ns value against a raw-tick `AuDescriptor::qpc` would silently compare two
// different scales.
//
// Loopback delivers no packets at all while nothing plays; there is no silence fill here.
// AudioTrackHub (audio_tracks.h) places every packet by its QPC and treats a source that has
// delivered nothing as idle. `PcmPacket::discontinuity` carries WASAPI's DATA_DISCONTINUITY and
// TIMESTAMP_ERROR flags; nothing consumes it yet.
#pragma once

#include "ombra/audio_targets.h"
#include "ombra/loopback_stamps.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ombra {

// Which endpoint AudioCapture opens. kDesktopLoopback
// (today's only behavior) opens the render endpoint's loopback stream; kMicrophone opens a capture
// endpoint with no loopback flag. `device_id` empty means "the default endpoint for that data
// flow" (IMMDeviceEnumerator::GetDefaultAudioEndpoint); non-empty is an IMMDevice::GetId() string
// passed to GetDevice(). Deliberately not the WASAPI process-loopback mode — that's a
// third, structurally different activation path (ActivateAudioInterfaceAsync on a virtual device,
// no IMMDevice at all), layered on top of this via AudioCapture::StartProcessLoopback().
enum class AudioEndpointKind { kDesktopLoopback, kMicrophone };
struct AudioEndpoint {
    AudioEndpointKind kind = AudioEndpointKind::kDesktopLoopback;
    std::wstring       device_id;  // empty = default endpoint for `kind`
};

// Which process tree a process-loopback source captures.
// `exclude=false` (include mode) is what "game_only"/"only" resolve to; `exclude=true` is
// "all_except". `target_pid` of 0 with `exclude=false` would capture nothing (documented: a target
// with no render streams yields silence, not an error) -- callers resolve a real PID before calling
// StartProcessLoopback, typically from BufferController::CurrentGamePid() for "game_only".
struct ProcessLoopbackTarget {
    DWORD target_pid = 0;
    bool  exclude    = false;
};

// Whether anything else is using audio: a render endpoint's peak above about -60 dBFS, or another
// process with a running stream (session state Active) on any render or capture endpoint, which a
// Discord call keeps even while nobody speaks. Opens no audio stream of its own, so it works while
// every capture is closed. Create and
// call it on one COM-initialised thread. Any failure reads as audible: the watcher then never holds,
// which is the behaviour before the gate existed.
class OutputActivityProbe {
public:
    OutputActivityProbe();
    ~OutputActivityProbe();
    bool Audible();
private:
    struct Impl;
    Impl* impl_;
};

// What the endpoint actually negotiated, before conversion to the fixed s16/stereo/48kHz output
// format — diagnostic only, so a caller (e.g. audio_hw_tests.cpp) can tell whether a given run
// exercised the passthrough path or the resampler, rather than guessing from the machine's Sound
// settings.
struct NegotiatedFormat {
    uint32_t sample_rate_hz = 0;
    uint32_t channels       = 0;
    uint32_t bits_per_sample = 0;
    bool     is_float        = false;
    bool     was_resampled   = false;
};

class AudioCapture {
public:
    using PcmCallback = std::function<void(const PcmPacket&)>;

    // Opens `endpoint` (default: the render endpoint's loopback stream) and starts a dedicated
    // capture thread. `cb` is invoked once per WASAPI packet, synchronously on that thread — the
    // caller must not hold the PcmPacket past the callback's return. The first open happens before
    // Start() returns; if it fails (no such endpoint right now) the thread logs once and keeps
    // retrying every 500 ms, delivering nothing meanwhile, and `Negotiated()` stays zeroed until it
    // opens. After Stop(), Start() or StartProcessLoopback() may be called again on the instance.
    void Start(PcmCallback cb, const AudioEndpoint& endpoint = {});

    // Process loopback via ActivateAudioInterfaceAsync on
    // the VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK virtual device -- a different activation path from
    // Start() entirely (no IMMDevice; the virtual device isn't tied to a physical endpoint, which is
    // why a source built this way survives a default-output-device switch mid-session that would
    // break plain loopback). Returns false (does not die()) if activation fails anywhere in the
    // chain -- ActivateAudioInterfaceAsync itself, or the resulting IAudioClient::Initialize -- so
    // the caller can fall back to a plain Start() (`mode: "all"`), the documented fallback
    // for this exact failure. `cb`/`Stop()`/`Negotiated()` are otherwise
    // identical to the Start() path. One capture runs per instance at a time: Stop() before
    // starting it again either way.
    bool StartProcessLoopback(PcmCallback cb, const ProcessLoopbackTarget& target);

    void Stop();

    // A process-loopback stream that started and then died (Windows Audio restarted, its device
    // went away). The thread has exited; the watcher starts it over, being the only thread that may.
    // A plain Start() capture reopens by itself and never reports this.
    bool StreamLost() const { return stream_lost_.load(std::memory_order_acquire); }

    const NegotiatedFormat& Negotiated() const { return negotiated_; }

    // Negotiated output rate — always 48000. Exposed for callers that need to reason
    // about packet durations without hardcoding the constant a second place.
    static constexpr uint32_t kSampleRateHz = 48000;
    static constexpr uint32_t kChannels     = 2;

private:
    void Run(PcmCallback cb, AudioEndpoint endpoint);
    // Same shape as Run() but activation can genuinely fail in ordinary operation (a driver too old
    // for process loopback, a Windows build below 20348) -- unlike Run()'s die()-on-setup-failure,
    // this reports success/failure into `*ok` instead.
    void RunProcessLoopback(PcmCallback cb, ProcessLoopbackTarget target, bool* ok);

    std::thread       thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stream_lost_{false};
    NegotiatedFormat  negotiated_;

    // Set once by Run()/RunProcessLoopback() during setup and read by Start()/StartProcessLoopback()
    // to fail loudly (or return false) on the caller's thread instead of only inside the capture
    // thread, where a die() would be invisible until the process exit code was checked.
    HANDLE ready_or_failed_ = nullptr;
};

// "which processes are making sound right now", for the
// drag-to-group audio panel's auto-populated card list (list_audio_sessions pipe query, main.cpp).
// Distinct from ProcessLoopbackTarget above -- this is discovery ("what's live"), that is capture
// ("record exactly this PID"); the panel resolves a card's exe name back to a `target` string the
// same way today's `mode=only`/`all_except` matching already does (FindPidByExeName, main.cpp), not
// by keeping this call's PID around.
struct AudioSessionInfo {
    DWORD       pid = 0;
    std::string exe_name;  // bare filename, e.g. "discord.exe" -- empty if the owning process
                            // couldn't be opened (PROCESS_QUERY_LIMITED_INFORMATION denied)
    std::string path;       // full image path, empty under the same condition as exe_name
    std::string display_name;  // controller.h's ReadVersionResourceName(path), e.g. "Discord" for
                                // discord.exe -- the same FileDescription Windows' own Volume Mixer
                                // shows. Falls back to exe_name (never empty when exe_name isn't).
};
// Enumerates active sessions on the default render endpoint via IAudioSessionManager2 (deduped by
// PID -- one process can own several sessions, e.g. multiple tabs), skipping the system-sounds
// session. Never die()s: this backs a Settings picker, same "routine, retryable, must survive
// failure" contract as EnumerateAllMonitors/EnumerateCapturableWindows (capture.h) -- an empty
// vector is returned on any COM/WASAPI failure, not an error out-param, since there's no
// distinction a caller could usefully act on beyond "nothing to show right now". Must be called
// with COM already initialized MTA on the caller's thread, same contract as
// CaptureWindowThumbnailToPng (capture.h).
std::vector<AudioSessionInfo> ListActiveAudioSessions();

struct AudioDeviceInfo {
    std::string id;     // IMMDevice::GetId() UTF-8, what AudioSourceSpec::device/AudioEndpoint::
                         // device_id store -- stable across reboots, tied to the physical endpoint.
    std::string name;   // PKEY_Device_FriendlyName UTF-8, e.g. "Speakers (Realtek Audio)"
    bool        is_default = false;  // eConsole's current default endpoint for this direction
};
// Every active (DEVICE_STATE_ACTIVE) render endpoint (`input` false: the Desktop device picker) or
// capture endpoint (`input` true: the Mic device picker) -- same never-die()s/empty-on-failure
// contract as ListActiveAudioSessions above. Must be called with COM already initialized MTA on the
// caller's thread.
std::vector<AudioDeviceInfo> ListAudioDevices(bool input);

}  // namespace ombra
