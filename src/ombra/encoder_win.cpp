#include "ombra/encoder.h"

#include "ombra/amf_encoder.h"
#include "ombra/nvenc.h"
#include "ombra/qsv_encoder.h"
#include "ombra/x264_encoder.h"

namespace ombra {

std::unique_ptr<IVideoEncoder> CreateVideoEncoder(EncoderBackend backend) {
    switch (backend) {
        case EncoderBackend::Qsv: return std::make_unique<QsvEncoder>();
        case EncoderBackend::Nvenc: return CreateNvencEncoder();
        case EncoderBackend::Amf: return std::make_unique<AmfEncoder>();
        case EncoderBackend::X264: return std::make_unique<X264Encoder>();
    }
    return CreateNvencEncoder();
}

}  // namespace ombra
