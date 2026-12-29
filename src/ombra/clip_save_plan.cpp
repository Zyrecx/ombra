#include "ombra/clip_save_plan.h"

#include "ombra/config.h"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace ombra {

bool AudioKept(const std::vector<bool>* keep_audio, size_t track) {
    return !keep_audio || track >= keep_audio->size() || (*keep_audio)[track];
}

bool AudioDecoded(size_t track, size_t tracks, size_t parts, const std::vector<bool>* keep_audio, const AudioLevels& levels) {
    if (!AudioKept(keep_audio, track)) return false;
    if (parts > 1 || levels.Gain(track) != 1.0f) return true;
    if (!levels.mix) return false;
    size_t kept = 0;
    for (size_t t = 0; t < tracks; ++t) kept += AudioKept(keep_audio, t);
    return kept > 1;
}

SmallFilePlan PlanSmallFile(uint64_t max_bytes, double seconds, uint32_t width, uint32_t height, double fps, VideoCodec codec,
                            uint32_t source_kbps, bool audio, double rate) {
    SmallFilePlan plan{false, width, height, 0, 0};
    if (seconds <= 0.0 || fps <= 0.0 || !width || !height) return plan;
    const double total = static_cast<double>(max_bytes) * 8.0 / 1000.0 / seconds;
    if (audio) plan.audio_kbps = total >= 2000.0 ? 160 : 128;
    // The file's own tables: a few bytes a frame. Then 4% for an encoder that lands above its rate.
    const double tables = (fps * 8.0 + (audio ? 47.0 * 8.0 : 0.0)) * 8.0 / 1000.0;
    const double video  = (total - plan.audio_kbps - tables) * 0.96;
    if (video <= 0.0) return plan;
    const double full = source_kbps ? (std::min)(video, static_cast<double>(source_kbps)) : video;
    const double kbps = full * rate;
    plan.video_kbps   = static_cast<uint32_t>(kbps);

    // Fewer pixels look better than starved ones, but only when badly starved. Bits per pixel at 60 fps
    // under which a smaller picture was as good, by VMAF of 1080p game footage through NVENC: H.264
    // about 0.010, AV1 none down to 0.005, near the least the encoder will go. More frames share more.
    // Or half the clip's own rate where that is less: a still desktop needs little.
    const double need = (codec == VideoCodec::H264 ? 0.012 : 0.005) * std::sqrt(60.0 / fps);
    const double own  = source_kbps * 1000.0 / (double(width) * height * fps);
    const double bpp  = source_kbps ? (std::min)(need, own * 0.5) : need;
    const uint32_t shorter = (std::min)(width, height);
    static constexpr uint32_t kSteps[] = {1440, 1080, 720, 540, 480, 360};
    const auto at = [&](uint32_t side) {
        const double scale = static_cast<double>(side) / shorter;
        plan.width  = static_cast<uint32_t>(std::lround(width * scale / 2.0)) * 2;
        plan.height = static_cast<uint32_t>(std::lround(height * scale / 2.0)) * 2;
        return kbps * 1000.0 / (double(plan.width) * plan.height * fps);
    };
    double got = kbps * 1000.0 / (double(width) * height * fps);
    for (uint32_t side : kSteps) {
        if (got >= bpp) break;
        if (side < shorter) got = at(side);
    }
    // Whether it fits is the smallest picture's to say: an encoder has a least it gets down to there
    // (AV1 at 120 fps missed 0.0052).
    const double least = 0.012 * std::sqrt(60.0 / fps), down = (std::min)(1.0, double(kSteps[std::size(kSteps) - 1]) / shorter);
    plan.fits = full * 1000.0 / (double(width) * height * down * down * fps) >= (source_kbps ? (std::min)(least, own * 0.5) : least);
    return plan;
}

uint32_t KeptKbps(const ClipInfo& info, uint32_t width, uint32_t height) {
    if (!info.video_frames || info.duration_s <= 0.0 || !info.picture_width || !info.picture_height) return 0;
    // Per frame, not per second: a frame held for seconds would make the rest look cheap. No more than
    // a bit per pixel that way, or a clip of little but one held keyframe asks for hundreds of Mbps.
    const double pixels    = static_cast<double>(info.picture_width) * info.picture_height;
    const double kbits     = static_cast<double>(info.video_bytes) * 8.0 / 1000.0;
    const double per_frame = kbits * info.fps / static_cast<double>(info.video_frames);
    const double most      = pixels * info.fps / 1000.0;
    const double part      = static_cast<double>(width) * height / pixels;
    return static_cast<uint32_t>((std::max)(part < 1.0 ? 300.0 : 1000.0, (std::max)(kbits / info.duration_s, (std::min)(per_frame, most)) * part));
}

SmallFilePlan PlanSmallClip(const ClipInfo& info, uint32_t width, uint32_t height, double seconds, uint64_t max_bytes,
                            VideoCodec codec, bool audio, double rate) {
    return PlanSmallFile(max_bytes, seconds, width, height, info.fps, codec,
                         BitrateForOpenedCodec(KeptKbps(info, width, height), info.codec, codec), audio, rate);
}

}  // namespace ombra
