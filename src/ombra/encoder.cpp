#include "ombra/encoder.h"

#include "ombra/amf_encoder.h"
#include "ombra/nvenc.h"
#include "ombra/qsv_encoder.h"
#include "ombra/x264_encoder.h"

#include <atomic>

namespace ombra {

namespace {
std::atomic<bool> g_av1_unsupported_for_test{false};
std::atomic<uint32_t> g_encoders_leaked{0};
}  // namespace

namespace {
thread_local uint32_t t_encoders_leaked = 0;
}
uint32_t NoteEncoderLeaked() {
    ++t_encoders_leaked;
    return g_encoders_leaked.fetch_add(1, std::memory_order_relaxed) + 1;
}
uint32_t EncodersLeaked() { return g_encoders_leaked.load(std::memory_order_relaxed); }
uint32_t EncodersLeakedOnThisThread() { return t_encoders_leaked; }

void SetAv1UnsupportedForTest(bool unsupported) { g_av1_unsupported_for_test.store(unsupported); }
bool Av1UnsupportedForTest() { return g_av1_unsupported_for_test.load(); }

bool IsAnnexB(const std::vector<uint8_t>& b) {
    return (b.size() >= 4 && b[0] == 0 && b[1] == 0 && b[2] == 0 && b[3] == 1) ||
           (b.size() >= 3 && b[0] == 0 && b[1] == 0 && b[2] == 1);
}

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
