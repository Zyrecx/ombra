// The video encoder seam (IVideoEncoder) and its factory. The implementations: NVENC (nvenc.h),
// AMF (amf_encoder.h), Quick Sync (qsv_encoder.h), x264 (x264_encoder.h).
#pragma once

#include "ombra/gpu_types.h"
#include "ombra/video_codec.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ombra {

struct EncoderOptions {
    std::string preset = "p4";
    bool        preset_auto = false;  // encode.preset "auto": `preset` is where it starts
    std::string rate_control = "vbr";
    uint32_t    cq = 20;
    uint32_t    max_bitrate_kbps = 0;
    // encode.adapter: "auto" | "nvidia" | "amd" | "intel" | "cpu". Resolved to an adapter and backend on every
    // pipeline build (encode_target.h), not by the encoder itself.
    std::string adapter = "auto";
    // encode.codec. AV1 falls back to H.264 inside Open() when the GPU can't encode it; Codec()
    // says what was opened.
    VideoCodec  codec = VideoCodec::H264;
    // encode.amf_av1_unaligned. Not read by the encoders: the supervisor's PlanEncode turns it into
    // the codec and size it opens them with.
    std::string av1_unaligned = "h264";
    // The codec the bitrate was derived for while a quality preset owns it; unset for Custom. Not read
    // by the encoders: the supervisor rescales when it opens another one (BitrateForOpenedCodec).
    std::optional<VideoCodec> preset_bitrate_codec;
};

// encode.preset's "p1" (fastest) .. "p7" (slowest) as 1..7; 0 for any other string.
inline int PresetIndex(const std::string& preset) {
    return preset.size() == 2 && preset[0] == 'p' && preset[1] >= '1' && preset[1] <= '7' ? preset[1] - '0' : 0;
}
inline std::string PresetName(int index) { return std::string{'p', static_cast<char>('0' + index)}; }

// encode.preset "auto": the engine picks the preset itself. It starts at kAutoStartPreset.
inline bool IsAutoPreset(const std::string& preset) { return preset == "auto"; }
constexpr int kAutoStartPreset = 4;

// Test seam: makes every encoder treat AV1 as unsupported, so the H.264 fallback can be exercised
// on a GPU that has AV1.
void SetAv1UnsupportedForTest(bool unsupported);
bool Av1UnsupportedForTest();

// Vendor-neutral seam: PipelineSupervisor talks to this
// interface only, never to a concrete vendor encoder. Vendor-specific values (NVENC's p1-p7
// presets, AMF's usage/quality enums) stay as strings resolved *inside* an implementation, never
// leaked here or into config plumbing as vendor concepts — EncoderOptions above is that string
// carrier and does not change shape for this seam.
class IVideoEncoder {
public:
    // Returns true on success. Failures are fatal (die()/DieNv, the "fatal at startup"
    // bucket) unless TryOpen() was used — see below.
    virtual bool Open(GpuDevice* device, uint32_t width, uint32_t height, uint32_t fps,
                       uint32_t bitrate_kbps, uint32_t keyframe_sec,
                       const EncoderOptions& options = {}) = 0;

    // Non-fatal Open, for the two paths that reopen an encoder while the engine is already running:
    // PipelineSupervisor's fault rebuild and its resolution-change reopen.
    // Returns false with Faulted()/FaultReason() set instead of exiting the process.
    //
    // Why this exists: before resize handling, a failing Open() could only happen at startup, where dying
    // loudly is correct. Resize handling puts Open() on a path users hit routinely — every resolution
    // change, every alt-tab into a game that changes mode — and "the new size exceeds what this
    // NVENC session will initialize" must not take down an always-resident recorder. Startup keeps
    // the fatal behaviour: a machine with no usable NVENC should still refuse to start.
    virtual bool TryOpen(GpuDevice* device, uint32_t width, uint32_t height, uint32_t fps,
                          uint32_t bitrate_kbps, uint32_t keyframe_sec,
                          const EncoderOptions& options = {}) = 0;

    // The codec Open() actually opened: options.codec, or H.264 when the GPU can't encode that.
    virtual VideoCodec Codec() const = 0;
    // The codec Open() will open when asked for `requested`, where that is known before opening
    // (an encoder or API without it); the bitrate is sized for it. A GPU without AV1 or HEVC is only
    // found inside Open, so it still answers `requested`.
    virtual VideoCodec CodecFor(VideoCodec requested) const { return requested; }

    // The codec header pulled once at Open(): H.264 SPS/PPS or HEVC VPS/SPS/PPS in Annex-B
    // (start-code-prefixed) form, or the AV1 sequence header OBU. Every key frame also carries it
    // in-band, but the muxer's avcC/hvcC/av1C needs it regardless of what the ring currently holds
    // (the key frame that started the buffer is the first thing GOP eviction drops once the ring
    // wraps), so pulling it once here avoids depending on the ring still having it at mux time.
    virtual const std::vector<uint8_t>& SequenceParams() const = 0;

    // Registers one DXGI_FORMAT_B8G8R8A8_UNORM texture of the encode size, bindable as a shader
    // resource; call once per Capture stage slot, in slot order, before EncodeSlot(). Slot index == registration order.
    // Returns false (rather than dying) when this Encoder was opened via TryOpen — registration
    // failures on a rebuild belong in the same recoverable bucket as the reopen itself.
    virtual bool RegisterSlot(GpuTexture* tex, uint32_t width, uint32_t height) = 0;

    // Encodes one frame from the texture registered at `slot`. Returns the access unit's byte
    // span; valid only until UnlockLast() (owned by NVENC's locked bitstream buffer).
    //
    // `ok` is false when an NVENC call inside this function failed — the "NVENC
    // session lost" bucket, recoverable at runtime, not `die()`. This function
    // used to die() here; it now reports the failure so PipelineSupervisor can tear down and
    // rebuild instead of taking the whole process with it. A false `ok` carries no valid `data`;
    // the caller must not touch it. Open()'s own failures stay fatal (the "fatal at
    // startup" bucket) — this change is scoped to the runtime-reachable per-tick path only.
    struct AccessUnit {
        const uint8_t* data = nullptr;
        size_t         size = 0;
        bool           is_keyframe = false;
        bool           ok          = true;
    };
    virtual AccessUnit EncodeSlot(uint32_t slot, uint32_t width, uint32_t height,
                                   uint64_t timestamp) = 0;
    // Must be called after the caller is done reading the AccessUnit's data. A no-op if the AU
    // that produced the current lock already failed (`ok == false`) — nothing to unlock.
    virtual void UnlockLast() = 0;

    // Set the moment any NVENC call inside EncodeSlot/UnlockLast fails; never cleared, since a
    // faulted Encoder is rebuilt from scratch (a fresh object), not reused — see
    // PipelineSupervisor. `Faulted()` is atomic and safe to poll from any thread (PipelineSupervisor's
    // watchdog does, once per 200ms tick, concurrently with the pacer thread that might be setting
    // it). `FaultReason()` is NOT synchronized the same way — `fault_reason_` is a plain
    // std::string, and a concurrent read while EncodeSlot/UnlockLast is still writing it is a torn
    // read, not just a stale value. Only call it once the thread that could still be calling
    // EncodeSlot/UnlockLast (the pacer thread) is known-joined — PipelineSupervisor reads it from
    // inside TeardownGeneration(), after Pacer::Stop() has returned, never from the watchdog's
    // regular polling loop.
    virtual bool               Faulted() const = 0;
    virtual const std::string& FaultReason() const = 0;
    // The same fault as a stable token for error reports (the failing call and its status, no
    // sizes or driver text), under FaultReason()'s threading rule. Empty when not known.
    virtual std::string FaultCode() const { return {}; }
    // FaultCode() when the NVIDIA driver predates every NVENC API this build carries (11.1, nvenc.h):
    // a driver update fixes it, so the UI says so. The text is the Sentry issue's: keep it stable.
    static constexpr const char* kFaultDriverTooOld = "driver older than the vendored nvEncodeAPI.h";
    // FaultCode() when nvEncodeAPI64.dll won't load: no NVIDIA driver, or a GPU without NVENC (Fermi
    // and older, whose last driver doesn't ship it). Nothing to fix in Ombra: the CPU fallback it
    // leads to isn't sent as an error report.
#ifdef _WIN32
    static constexpr const char* kFaultNoNvencLibrary =
        "nvEncodeAPI64.dll not found (no NVIDIA driver, or a GPU without NVENC)";
#else
    static constexpr const char* kFaultNoNvencLibrary =
        "libnvidia-encode.so.1 not found (no NVIDIA driver, or a GPU without NVENC)";
#endif
    // FaultCode() when the driver loads but refuses the session for this GPU (NV_ENC_ERR_NO_ENCODE_DEVICE
    // or NV_ENC_ERR_UNSUPPORTED_DEVICE: a GT 1030, some MX chips), which OBS also reports as an
    // unsupported device. Won't change in this run, and nothing to report either.
    static constexpr const char* kFaultNoEncoderOnGpu = "the GPU has no NVENC";
    // Linux, where NVENC is used through CUDA (nvenc_feed_linux.cpp): a driver installed without it, or a GPU
    // it doesn't know.
    static constexpr const char* kFaultNoCudaLibrary = "libcuda.so.1 is missing or too old";
    static constexpr const char* kFaultNoCudaDevice  = "the GPU has no CUDA device";
    // A fallback with this code means the GPU itself can't encode: the UI says so instead of
    // suggesting a driver update.
    static bool NoHardwareEncoder(const std::string& code) {
        return code == kFaultNoNvencLibrary || code == kFaultNoEncoderOnGpu || code == kFaultNoCudaLibrary ||
               code == kFaultNoCudaDevice;
    }
    // FaultCode() when the size is outside what the encoder takes for the codec it opened (a
    // minimized window's 160x28, H.264 past 4096 wide); SizeLimits() then says what it takes.
    static constexpr const char* kFaultSizeOutOfRange = "size_out_of_range";
    struct SizeRange {
        uint32_t min_width = 0, min_height = 0, max_width = 0, max_height = 0;
    };
    // The size range for the codec the last Open() tried, once Open() has read it (it may have
    // failed after). Unset when unknown: the encoder has no such caps or didn't get that far.
    virtual std::optional<SizeRange> SizeLimits() const { return std::nullopt; }
    // AUs that arrived only after the encoder's normal wait ran out, and the longest such wait.
    // Plain atomics: any thread may read them while the pacer runs.
    virtual uint64_t LateFrames() const { return 0; }
    virtual int64_t  LongestWaitMs() const { return 0; }

    // Changes encode.preset on the open encoder, between two EncodeSlot calls on the thread that
    // makes them, without a key frame and with the same SequenceParams(). kUnsupported (this
    // encoder, or a change that would alter the headers) and kFailed leave the encoder as it was:
    // the preset waits for the next Open. kFailed with Faulted() set means it needs a rebuild.
    enum class PresetChange { kUnsupported, kFailed, kApplied };
    virtual PresetChange SetPreset(const std::string& /*preset*/) { return PresetChange::kUnsupported; }

    // Idempotent (Close() no-ops once already closed), so calling it explicitly stays fine.
    virtual void Close() = 0;

    // Exists because of TryOpen: a failed Open() previously called exit(1), so a
    // half-opened Encoder could not outlive the process. Now three paths drop a
    // std::unique_ptr<IVideoEncoder> whose Open() got as far as creating the vendor session before
    // failing, and the supervisor's backoff loop retries forever — one leaked session per attempt
    // would eventually hit the vendor's per-process session limit and turn a recoverable fault into
    // a permanent one, defeating the exact property TryOpen was added to provide (advisor review).
    // A virtual destructor is required here precisely because callers hold this as
    // std::unique_ptr<IVideoEncoder>: a non-virtual base destructor would only run ~NvencEncoder's
    // *base-class* slice and leak the derived class's NVENC session on every teardown, silently
    // reintroducing the session-exhaustion bug this comment describes.
    virtual ~IVideoEncoder() = default;
};

// Factory: the one place a backend becomes a concrete encoder. Which backend (and which adapter)
// is decided by ResolveEncodeAdapter (encode_target.h); the device passed to Open() must be on that
// adapter.
std::unique_ptr<IVideoEncoder> CreateVideoEncoder(EncoderBackend backend);

// Starts with a start code, as H.264 and HEVC parameter sets must for the mux to split them.
bool IsAnnexB(const std::vector<uint8_t>& bytes);

// Encoder sessions Close() left un-terminated in this process because tearing them down could crash
// the driver (a stuck encode, a removed device). Each holds its session, device and driver threads
// until exit. NoteEncoderLeaked returns the new total. Close() notes its leak on the calling thread,
// so EncodersLeakedOnThisThread() around a Close() tells whether that one leaked, whatever other
// pipelines do meanwhile.
uint32_t NoteEncoderLeaked();
uint32_t EncodersLeaked();
uint32_t EncodersLeakedOnThisThread();

}  // namespace ombra
