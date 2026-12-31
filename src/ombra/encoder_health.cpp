#include "ombra/encoder_health.h"

#include "ombra/child_process.h"
#include "ombra/encode_target.h"
#include "ombra/encoder.h"
#include "ombra/util.h"

#include <d3d11_4.h>
#include <winrt/base.h>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <sstream>

namespace ombra {

namespace {

// The child's deadlines and the parent's, longer so the child's own report of a hang wins. A healthy
// run (device, open, 30 frames, close) takes well under a second; opening an encoder right after a
// driver reset was seen taking seconds, hence the stall budget per step. It outlasts the encoders' own
// wait for a frame (kLateFrameBudgetMs plus one blocking ask), so their fault is what gets reported.
constexpr DWORD    kChildStallMs    = 6000;
constexpr DWORD    kChildCapMs      = 15000;
constexpr DWORD    kParentTimeoutMs = 17000;
constexpr uint32_t kProbeFrames     = 30;

// A token value with no spaces or '=' (the command line is split on both).
bool PlainToken(const std::string& s) {
    return !s.empty() && s.size() <= 16 &&
           std::all_of(s.begin(), s.end(), [](char c) { return c > ' ' && c < 0x7F && c != '='; });
}

// The whole of `s` as one unsigned number.
bool Number(std::string_view s, uint32_t& out, int base = 10) {
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out, base);
    return ec == std::errc() && end == s.data() + s.size() && !s.empty();
}
// "<a><sep><b>".
bool Pair(std::string_view s, char sep, uint32_t& a, uint32_t& b, int base = 10) {
    const size_t at = s.find(sep);
    return at != std::string_view::npos && Number(s.substr(0, at), a, base) && Number(s.substr(at + 1), b, base);
}

std::string LineValue(const std::string& text, const std::string& key) {
    std::string value;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind(key + "=", 0) == 0) value = line.substr(key.size() + 1);  // the last one wins
    }
    return value;
}

}  // namespace

const char* HealthVerdictName(HealthVerdict v) {
    switch (v) {
    case HealthVerdict::kPassed:       return "passed";
    case HealthVerdict::kHung:         return "hung";
    case HealthVerdict::kEncodeFailed: return "encode_failed";
    case HealthVerdict::kOpenFailed:   return "open_failed";
    case HealthVerdict::kStopped:      return "stopped";
    }
    return "?";
}

std::wstring EncoderHealthArgs(const EncoderHealthRequest& r) {
    wchar_t buf[320];
    swprintf_s(buf, L"backend=%d luid=%08lX:%08lX codec=%d size=%ux%u fps=%u kbps=%u keyframe=%u preset=%hs rc=%hs cq=%u max=%u",
               static_cast<int>(r.backend), static_cast<unsigned long>(r.luid.HighPart),
               static_cast<unsigned long>(r.luid.LowPart), static_cast<int>(r.codec), r.width, r.height, r.fps,
               r.kbps, r.keyframe_sec, PlainToken(r.preset) ? r.preset.c_str() : "p4",
               PlainToken(r.rate_control) ? r.rate_control.c_str() : "vbr", r.cq, r.max_bitrate_kbps);
    return buf;
}

std::optional<EncoderHealthRequest> ParseEncoderHealthArgs(const std::wstring& args) {
    EncoderHealthRequest r;
    std::istringstream   in(NarrowUtf8(args));
    for (std::string tok; in >> tok;) {
        const size_t eq = tok.find('=');
        if (eq == std::string::npos) return std::nullopt;
        const std::string key = tok.substr(0, eq), v = tok.substr(eq + 1);
        uint32_t          a = 0, b = 0;
        if (key == "backend" && Number(v, a)) {
            if (a > static_cast<uint32_t>(EncoderBackend::Qsv)) return std::nullopt;
            r.backend = static_cast<EncoderBackend>(a);
        } else if (key == "luid" && Pair(v, ':', a, b, 16)) {
            r.luid.HighPart = static_cast<LONG>(a);
            r.luid.LowPart  = b;
        } else if (key == "codec" && Number(v, a)) {
            if (a > static_cast<uint32_t>(VideoCodec::HEVC)) return std::nullopt;
            r.codec = static_cast<VideoCodec>(a);
        } else if (key == "size" && Pair(v, 'x', a, b)) {
            r.width = a, r.height = b;
        } else if (key == "fps" && Number(v, a)) {
            r.fps = a;
        } else if (key == "kbps" && Number(v, a)) {
            r.kbps = a;
        } else if (key == "keyframe" && Number(v, a)) {
            r.keyframe_sec = a;
        } else if (key == "preset" && PlainToken(v)) {
            r.preset = v;
        } else if (key == "rc" && PlainToken(v)) {
            r.rate_control = v;
        } else if (key == "cq" && Number(v, a)) {
            r.cq = a;
        } else if (key == "max" && Number(v, a)) {
            r.max_bitrate_kbps = a;
        } else {
            return std::nullopt;
        }
    }
    // Sizes an encoder could be asked for; anything else is a broken command line, not a GPU answer.
    if (r.width == 0 || r.height == 0 || r.width > 16384 || r.height > 16384 || r.fps == 0 || r.fps > 1000 ||
        r.kbps == 0 || r.backend == EncoderBackend::X264)
        return std::nullopt;
    return r;
}

EncoderHealthResult FinishEncoderHealth(const ChildRun& run) {
    EncoderHealthResult r;
    r.elapsed_ms = run.elapsed_ms;
    const std::string result = LineValue(run.output, "result");
    const std::string step   = LineValue(run.output, "try");
    const std::string fault  = LineValue(run.output, "fault");
    const auto at_step = [&](const std::string& what) { return step.empty() ? what : what + " at " + step; };
    if (run.stopped) {
        r.verdict = HealthVerdict::kStopped;
        r.detail  = at_step("interrupted");
    } else if (!run.error.empty()) {
        // The child never ran (the exe went missing mid-update): nothing learned about the GPU, but
        // nothing proves it either, so it counts as a failure and is retried on the schedule.
        r.verdict = HealthVerdict::kEncodeFailed;
        r.detail  = run.error;
    } else if (run.timed_out || !LineValue(run.output, "timeout").empty()) {
        r.verdict = HealthVerdict::kHung;
        r.detail  = at_step(run.timed_out ? "no answer" : "stopped moving");
    } else if (result == "ok" && run.exit_code == 0) {
        r.verdict = HealthVerdict::kPassed;
    } else if (result == "open_failed" || result == "no_device") {
        r.verdict = HealthVerdict::kOpenFailed;
        r.detail  = result + (fault.empty() ? "" : ": " + fault);
    } else {
        r.verdict = HealthVerdict::kEncodeFailed;
        char code[32];
        _snprintf_s(code, sizeof(code), _TRUNCATE, "exit 0x%08lX", run.exit_code);
        r.detail = at_step(result.empty() ? std::string(code) : result) + (fault.empty() ? "" : ": " + fault);
    }
    return r;
}

EncoderHealthResult CheckEncoderHealth(const EncoderHealthRequest& req, HANDLE stop) {
    const ChildRun      run = RunThisExe(L"encprobe " + EncoderHealthArgs(req), stop, kParentTimeoutMs);
    EncoderHealthResult r   = FinishEncoderHealth(run);
    r.lingering             = run.lingering;
    return r;
}

int RunEncoderHealthChild(const std::wstring& args) {
    // A driver crash here must end this process quietly, not raise a WER dialog the user sees.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // the encoder's own log lines stay in order with ours
    EndChildWhenStuck(kChildStallMs, kChildCapMs, "result=hung");

    const std::optional<EncoderHealthRequest> req = ParseEncoderHealthArgs(args);
    if (!req) {
        WriteChildLine("result=bad_args");
        return 2;
    }

    ChildStep("device");
    winrt::com_ptr<ID3D11Device>        device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    std::string                         error;
    if (!CreateD3D11DeviceOnAdapter(req->luid, device, context, error)) {
        WriteChildLine("fault=" + error);
        WriteChildLine("result=no_device");
        return 1;
    }
    device.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);  // as the engine's capture device
    D3D11_TEXTURE2D_DESC td{};
    td.Width            = req->width;
    td.Height           = req->height;
    td.MipLevels        = td.ArraySize = 1;
    td.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;  // the stage texture's format (engine.md)
    td.SampleDesc.Count = 1;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    winrt::com_ptr<ID3D11Texture2D> texture;
    if (FAILED(device->CreateTexture2D(&td, nullptr, texture.put()))) {
        WriteChildLine("fault=CreateTexture2D failed");
        WriteChildLine("result=no_device");
        return 1;
    }

    ChildStep("open");
    std::unique_ptr<IVideoEncoder> encoder = CreateVideoEncoder(req->backend);
    EncoderOptions                 opts;
    opts.codec            = req->codec;
    opts.preset           = req->preset;
    opts.rate_control     = req->rate_control;
    opts.cq               = req->cq;
    opts.max_bitrate_kbps = req->max_bitrate_kbps;
    if (!encoder->TryOpen(device.get(), req->width, req->height, req->fps, req->kbps, req->keyframe_sec, opts) ||
        !encoder->RegisterSlot(texture.get(), req->width, req->height)) {
        WriteChildLine("fault=" + encoder->FaultCode() + " " + encoder->FaultReason());
        WriteChildLine("result=open_failed");
        return 1;
    }

    ChildStep("encode");
    for (uint32_t i = 0; i < kProbeFrames; ++i) {
        const IVideoEncoder::AccessUnit au = encoder->EncodeSlot(0, req->width, req->height, i);
        if (!au.ok) {
            WriteChildLine("fault=" + encoder->FaultCode() + " " + encoder->FaultReason());
            WriteChildLine("result=encode_failed");
            return 1;  // no Close: a faulted session is what leaks, and exiting frees it
        }
        encoder->UnlockLast();
        ChildProgress();
    }

    ChildStep("close");
    encoder->Close();
    if (EncodersLeaked() > 0) {  // Close found the last frame still out, or the device removed
        WriteChildLine("result=close_leaked");
        return 1;
    }
    WriteChildLine("result=ok");
    return 0;
}

// --- HangGate ---

HangGate::Clock::duration HangGate::DelayAfter(int strikes) {
    static constexpr int kSeconds[] = {0, 5, 15, 30, 60, 120, 300};
    constexpr int        kSteps     = static_cast<int>(std::size(kSeconds));
    return std::chrono::seconds(kSeconds[std::clamp(strikes, 0, kSteps - 1)]);
}

void HangGate::Close(const EncoderHealthRequest& req, Clock::time_point now) {
    if (closed_) return;
    // A hang soon after the GPU passed is the same trouble coming back: wait longer than last time.
    strikes_   = last_pass_ && now - *last_pass_ < kHealthyReset ? strikes_ + 1 : 0;
    closed_    = true;
    request_   = req;
    failed_probes_ = 0;
    open_failures_ = 0;
    missing_since_.reset();
    cpu_allowed_   = false;
    next_probe_    = now + DelayAfter(strikes_);
}

bool HangGate::Blocks(const LUID& luid, EncoderBackend backend) const {
    return closed_ && SameLuid(luid, request_.luid) && backend == request_.backend;
}

void HangGate::Follow(const LUID& luid) {
    request_.luid  = luid;
    open_failures_ = 0;  // those were the old adapter's
    missing_since_.reset();
}

bool HangGate::AwaitMissing(Clock::time_point now) {
    if (!closed_ || cpu_allowed_) return false;
    if (!missing_since_ || now - missing_asked_ > kMissingGap) missing_since_ = now;
    missing_asked_ = now;
    cpu_allowed_   = now - *missing_since_ >= kMissingWait;
    return !cpu_allowed_;
}

void HangGate::Record(HealthVerdict verdict, Clock::time_point now) {
    if (!closed_ || verdict == HealthVerdict::kStopped) return;
    // A GPU mid-reset often has no device or encoder yet: wait like a hang. Only a refusal that
    // lasts goes back to the normal open path, which falls back (other GPU, x264) instead of
    // leaving recording down behind the gate.
    open_failures_ = verdict == HealthVerdict::kOpenFailed ? open_failures_ + 1 : 0;
    if (verdict == HealthVerdict::kPassed || open_failures_ >= kOpenFailuresBeforeOpening) {
        closed_        = false;
        open_failures_ = 0;
        if (verdict == HealthVerdict::kPassed) last_pass_ = now;
        return;
    }
    ++strikes_;
    ++failed_probes_;
    next_probe_ = now + DelayAfter(strikes_);
}

void HangGate::Inherit(int strikes, Clock::time_point now) {
    strikes_   = (std::max)(0, strikes);
    last_pass_ = now;
}

}  // namespace ombra
