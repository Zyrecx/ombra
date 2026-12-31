// What every FFmpeg reader of a clip needs (Linux): thumbnails (clip_pictures_linux.cpp), the preview's
// picture (clip_player_linux.cpp) and its sound (clip_sound_linux.cpp).
#pragma once

#include "ombra/util.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/intreadwrite.h>
#include <libswscale/swscale.h>
}

#include <cstdint>
#include <string>

namespace ombra_ui {

// 0, or FFmpeg's error. MP4 only: a playlist under a clip's name could make FFmpeg fetch what it lists.
// `file` may come allocated (for an interrupt callback); it is null after a failure.
inline int OpenClipFile(AVFormatContext** file, const std::wstring& path) {
    static const bool quiet = [] { av_log_set_level(AV_LOG_QUIET); return true; }();
    (void)quiet;
    const AVInputFormat* mp4 = av_find_input_format("mov");
    if (!mp4) return AVERROR_DEMUXER_NOT_FOUND;
    return avformat_open_input(file, ("file:" + ombra::NarrowUtf8(path)).c_str(), mp4, nullptr);
}

// The clip's time zero, in the picture's own ticks.
inline int64_t ClipStart(const AVStream* video) { return video->start_time == AV_NOPTS_VALUE ? 0 : video->start_time; }

// The file's clean aperture (`clap`), which the decoder doesn't apply.
struct ClipCrop {
    uint32_t top = 0, bottom = 0, left = 0, right = 0;

    explicit ClipCrop(const AVCodecParameters* par) {
        const AVPacketSideData* crop = av_packet_side_data_get(par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_FRAME_CROPPING);
        if (!crop || crop->size < 16) return;
        top    = AV_RL32(crop->data);
        bottom = AV_RL32(crop->data + 4);
        left   = AV_RL32(crop->data + 8);
        right  = AV_RL32(crop->data + 12);
    }
    bool Apply(AVFrame* frame, const AVCodecParameters* par) const {
        // A frame of another size than the file states was already cropped by the decoder.
        if (frame->width != par->width || frame->height != par->height) return true;
        frame->crop_top    = top;
        frame->crop_bottom = bottom;
        frame->crop_left   = left;
        frame->crop_right  = right;
        return av_frame_apply_cropping(frame, AV_FRAME_CROP_UNALIGNED) >= 0;
    }
};

// The YUV matrix of a frame, one of AVCOL_SPC_BT709, _SMPTE170M and _BT2020_NCL.
inline AVColorSpace MatrixOf(const AVFrame* frame) {
    switch (frame->colorspace) {
        case AVCOL_SPC_BT470BG:
        case AVCOL_SPC_SMPTE170M: return AVCOL_SPC_SMPTE170M;
        case AVCOL_SPC_BT2020_NCL:
        case AVCOL_SPC_BT2020_CL: return AVCOL_SPC_BT2020_NCL;
        case AVCOL_SPC_UNSPECIFIED: return frame->height < 720 ? AVCOL_SPC_SMPTE170M : AVCOL_SPC_BT709;
        default: return AVCOL_SPC_BT709;
    }
}

inline void SetScalerColors(SwsContext* scaler, const AVFrame* frame) {
    const AVColorSpace matrix = MatrixOf(frame);
    const int coefficients = matrix == AVCOL_SPC_SMPTE170M ? SWS_CS_ITU601 : matrix == AVCOL_SPC_BT2020_NCL ? SWS_CS_BT2020 : SWS_CS_ITU709;
    sws_setColorspaceDetails(scaler, sws_getCoefficients(coefficients), frame->color_range == AVCOL_RANGE_JPEG,
                             sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
}

}  // namespace ombra_ui
