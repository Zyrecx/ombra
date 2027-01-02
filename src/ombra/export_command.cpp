#include "ombra/export_command.h"

#include "ombra/clip_ops.h"
#include "ombra/clip_reencode.h"
#include "ombra/crash_upload.h"
#include "ombra/encode_target.h"
#include "ombra/frame_pass.h"
#include "ombra/log.h"
#include "ombra/reconfig.h"
#include "ombra/toast_events.h"
#include "ombra/toasts.h"

#include <windows.h>
#include <objbase.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace ombra {

int RunExport(const Config& cfg, int argc, wchar_t** argv) {
    if (argc < 6) {
        std::printf("error usage: export SRC DST START END [--parts START:END,...] [--tracks 1,0,...] [--gains 1.0,0.5,...] [--crop X,Y,W,H] [--max-bytes N] [--codec h264|av1] [--copy-video] [--replace] [--cancel HANDLE] [--overlay HANDLE] [--frame-pass HANDLE --frame-addon HANDLE --frame-fps N --output HANDLE [--frame-patient]]\n");
        return 2;
    }
    const std::wstring src = argv[2], dst = argv[3];
    const double start_s = _wtof(argv[4]), end_s = _wtof(argv[5]);
    std::vector<bool> tracks;
    std::vector<ClipRange> parts{{start_s, end_s}};
    ReencodeOptions options;
    bool replace = false;
    HANDLE cancel = nullptr;  // an inherited event: set means stop (closing the overlay doesn't)
    HANDLE overlay = nullptr;
    // An add-on's frame pass (AddonHost::FramePass starts this): inherited handles to the pipe to
    // the add-on, the add-on's process and the file to write; the rate the add-on asked for.
    HANDLE   frame_pipe = nullptr, frame_addon = nullptr, output = nullptr;
    uint32_t frame_fps  = 0;
    bool     frame_patient = false;  // a developer's add-on: no deadline on its answers
    const auto handle_arg = [](const wchar_t* text) {
        return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(_wcstoui64(text, nullptr, 10)));
    };
    for (int i = 6; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--replace") replace = true;
        if (arg == L"--copy-video") options.copy_video = true;
        if (arg == L"--frame-patient") frame_patient = true;
        if (i + 1 >= argc) continue;
        if (arg == L"--frame-pass") {
            frame_pipe = handle_arg(argv[i + 1]);
        } else if (arg == L"--frame-addon") {
            frame_addon = handle_arg(argv[i + 1]);
        } else if (arg == L"--frame-fps") {
            frame_fps = static_cast<uint32_t>(_wtoi(argv[i + 1]));
        } else if (arg == L"--output") {
            output = handle_arg(argv[i + 1]);
        } else if (arg == L"--tracks") {
            for (const wchar_t* p = argv[i + 1]; *p; ++p)
                if (*p == L'0' || *p == L'1') tracks.push_back(*p == L'1');
        } else if (arg == L"--gains") {
            std::wistringstream list(argv[i + 1]);
            for (std::wstring gain; std::getline(list, gain, L',');)
                options.gains.push_back(std::clamp(static_cast<float>(_wtof(gain.c_str())), 0.0f, kMaxTrackGain));
        } else if (arg == L"--crop") {
            ClipCrop& c = options.crop;
            if (swscanf_s(argv[i + 1], L"%u,%u,%u,%u", &c.x, &c.y, &c.w, &c.h) != 4 || !c.w || !c.h) {
                std::printf("error --crop takes X,Y,W,H\n");
                return 2;
            }
            c.shape = CropShape::Free;  // the overlay already gave it its shape
        } else if (arg == L"--max-bytes") {
            options.max_bytes = _wcstoui64(argv[i + 1], nullptr, 10);
        } else if (arg == L"--codec") {
            const std::wstring codec = argv[i + 1];
            if (codec != L"h264" && codec != L"av1") {
                std::printf("error --codec takes h264 or av1\n");
                return 2;
            }
            options.codec = codec == L"av1" ? VideoCodec::AV1 : VideoCodec::H264;
        } else if (arg == L"--parts") {
            // Only these parts of START-END, joined: START:END,START:END...
            parts.clear();
            std::wistringstream list(argv[i + 1]);
            for (std::wstring part; std::getline(list, part, L',');) {
                const size_t colon = part.find(L':');
                if (colon == std::wstring::npos) {
                    std::printf("error --parts takes START:END,START:END...\n");
                    return 2;
                }
                parts.push_back({(std::max)(start_s, _wtof(part.c_str())), (std::min)(end_s, _wtof(part.c_str() + colon + 1))});
            }
        } else if (arg == L"--cancel") {
            cancel = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(_wcstoui64(argv[i + 1], nullptr, 10)));
        } else if (arg == L"--overlay") {
            overlay = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(_wcstoui64(argv[i + 1], nullptr, 10)));
        }
    }
    // The Earlier list keeps a problem even when the open overlay showed it.
    const auto toast_if_unseen = [&](const wchar_t* event) {
        NoteIfProblem(event);
        if (!overlay || WaitForSingleObject(overlay, 0) != WAIT_OBJECT_0) return;  // open: it shows the result
        const ToastShow show = ToastShowFor(cfg, event);
        if (show == ToastShow::kNothing) return;
        Log::Info("export: overlay closed, toast %ls", event);
        SpawnToast(event, show);
    };
    // An overlay opened meanwhile leaves the source alone while this holds it (clip_ops.h).
    const ClipBusyLock busy(src);
    std::printf("phase encode\n");
    std::fflush(stdout);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ProbeEncoders(!crash_upload::RunMarkerPresent());  // as the engine: a crash proves it again
    options.adapter = cfg.encode_adapter;
    options.encoder = EncoderOptionsFor(cfg);
    options.keyframe_sec = static_cast<uint32_t>(cfg.encode_keyframe_sec);
    options.av1_unaligned = cfg.encode_amf_av1_unaligned;
    std::optional<AddonFramePass> pass;
    if (frame_pipe || frame_addon || frame_fps) {
        if (!frame_pipe || !frame_addon || !frame_fps || !output) {
            std::printf("error a frame pass needs --frame-pass, --frame-addon, --frame-fps and --output\n");
            return 2;
        }
        pass.emplace(frame_pipe, frame_addon, frame_fps, frame_patient ? INFINITE : kFramePassSyncTimeoutMs);
        options.pass = &*pass;
    }
    options.output = output;
    Log::Info("export: %ls %.3f-%.3f s -> %ls%s", src.c_str(), start_s, end_s, dst.c_str(),
              pass ? " through an add-on's frame pass" : "");
    // A progress line every ~2% is plenty for a bar; the reader may be gone (overlay closed), so
    // write failures are ignored.
    uint32_t last_pct = 101;
    const TrimResult r = ReencodeClip(src, dst, parts, tracks.empty() ? nullptr : &tracks, options,
                                      [&](uint32_t done, uint32_t total) {
                                          const uint32_t pct = done * 50 / (std::max)(total, 1u);
                                          if (pct != last_pct || done == total) {
                                              last_pct = pct;
                                              std::printf("progress %u %u\n", done, total);
                                              std::fflush(stdout);
                                          }
                                          // A frame pass may still hand frames back after the
                                          // last one (no overlay reads this then).
                                          if (done == total && !pass) {
                                              // The mux and the replace follow: too late to cancel.
                                              std::printf("phase finish\n");
                                              std::fflush(stdout);
                                          }
                                          return !cancel || WaitForSingleObject(cancel, 0) != WAIT_OBJECT_0;
                                      });
    if (pass) pass->Done(r.ok, r.error);
    if (!r.ok) {
        Log::Warn("export failed: %s", r.error.c_str());
        std::printf("error %s\n", r.error.c_str());
        std::fflush(stdout);
        if (r.error != "cancelled") toast_if_unseen(L"trim_failed");
        return 1;
    }
    // Replace: the source file is closed by now (the reader is gone with ReencodeClip).
    const char* outcome = "saved";
    if (replace) outcome = ReplaceWithEdited(src, dst) ? "replaced" : "kept";
    Log::Info("export: %s", outcome);
    std::printf("done %.6f %.6f %s\n", r.start_s, r.end_s, outcome);
    std::fflush(stdout);
    toast_if_unseen(!replace ? L"trim_saved" : std::strcmp(outcome, "replaced") == 0 ? L"trim_replaced" : L"trim_kept");
    return 0;
}

}  // namespace ombra
