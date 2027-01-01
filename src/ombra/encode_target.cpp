#include "ombra/encode_target.h"

namespace ombra {

const char* BackendName(EncoderBackend b) {
    switch (b) {
        case EncoderBackend::Amf: return "AMF";
        case EncoderBackend::X264: return "x264";
        case EncoderBackend::Qsv: return "Quick Sync";
        default: return "NVENC";
    }
}

}  // namespace ombra
