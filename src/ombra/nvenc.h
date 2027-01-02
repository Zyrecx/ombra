// NVENC, loaded from the driver at runtime: no import library, no SDK install. The encoder is
// compiled twice, against the vendored API 13.0 header (nvenc13.cpp) and the API 11.1 one
// (nvenc11.cpp), from one body (nvenc_impl.inl). A driver older than 570 stops at an older API and
// refuses 13.0 sessions; NVIDIA keeps older APIs working on newer drivers, so such a driver records
// through the 11.1 copy (H.264 and HEVC: 11.1 has no AV1). Which copy runs is decided here, once, for
// both the encoder and the startup probe.
//
// No NVIDIA header is included here: the two define the same names under the same include guard.
#pragma once

#include "ombra/encoder.h"

#include <cstdint>
#include <memory>
#include <string>

namespace ombra {

// NVENC API versions as NvEncodeAPIGetMaxSupportedVersion reports them: (major << 4) | minor.
inline constexpr uint32_t kNvencApi13_0 = (13u << 4) | 0u;
inline constexpr uint32_t kNvencApi11_1 = (11u << 4) | 1u;

enum class NvencApi {
    V13_0,   // the vendored 13.0 header: H.264, HEVC and AV1
    V11_1,   // the vendored 11.1 header: H.264 and HEVC
    TooOld,  // below 11.1: no copy this build carries will open
};
// The copy that runs on a driver whose maximum API is `driver_max`.
NvencApi NvencApiFor(uint32_t driver_max);

// What the copies compare against: the driver's maximum API, lowered to the test cap below when one is set.
uint32_t NvencEffectiveMaxApi(uint32_t reported);
// Test seam: makes the driver look like it stops at `max_api` (0 lifts the cap), so the 11.1 copy
// and the too-old path run on a current driver. The environment variable OMBRA_NVENC_MAX_API
// ("11.1", "11.0") sets the same cap for a whole engine run.
void SetNvencMaxApiForTest(uint32_t max_api);
// The same cap for a scope, lifted on exit even when a test aborts.
struct NvencApiCapForTest {
    explicit NvencApiCapForTest(uint32_t max_api) { SetNvencMaxApiForTest(max_api); }
    ~NvencApiCapForTest() { SetNvencMaxApiForTest(0); }
    NvencApiCapForTest(const NvencApiCapForTest&)            = delete;
    NvencApiCapForTest& operator=(const NvencApiCapForTest&) = delete;
};

#ifdef _WIN32
// What NVENC reads on Windows: the slots' own BGRA textures, or an NV12 copy of each. Auto: NV12 with hardware-accelerated
// GPU scheduling on, where BGRA makes Windows show the 3D engine as 20-80% busy on an idle desktop; BGRA
// otherwise, where the copy waits behind a game that keeps the GPU full and frames are missed.
enum class NvencInput { Auto, Bgra, Nv12 };
NvencInput NvencInputFor(ID3D11Device* device);  // never Auto
// Test seam: forces one for a scope, whatever this PC's setting.
struct NvencInputForTest {
    explicit NvencInputForTest(NvencInput input);
    ~NvencInputForTest();
    NvencInputForTest(const NvencInputForTest&)            = delete;
    NvencInputForTest& operator=(const NvencInputForTest&) = delete;
};

// One throwaway session on `device`, through the copy NvencApiFor picks; never leaves it open.
struct NvencSessionProbe {
    bool        session_ok = false;
    bool        h264 = false, hevc = false, av1 = false;  // what this build can record there
    // The GPU lists AV1 but the driver's API is older than any copy that encodes it.
    bool        av1_needs_newer_driver = false;
    bool        driver_too_old = false;  // below 11.1: no session tried
    uint32_t    driver_max_api = 0;
    std::string fail_reason;
};
NvencSessionProbe ProbeNvencSession(ID3D11Device* device);
#endif

// The encoder for the copy NvencApiFor picks. Below 11.1 it is the 11.1 copy, whose Open fails
// with IVideoEncoder::kFaultDriverTooOld.
std::unique_ptr<IVideoEncoder> CreateNvencEncoder();

// The two copies (nvenc13.cpp, nvenc11.cpp). CreateEncoder takes over `library`, LoadNvencLibrary's.
namespace nvenc13 {
std::unique_ptr<IVideoEncoder> CreateEncoder(void* library);
#ifdef _WIN32
void ProbeSession(void* create_instance, ID3D11Device* device, NvencSessionProbe& out);
#endif
}  // namespace nvenc13
namespace nvenc11 {
std::unique_ptr<IVideoEncoder> CreateEncoder(void* library);
#ifdef _WIN32
void ProbeSession(void* create_instance, ID3D11Device* device, NvencSessionProbe& out);
#endif
}  // namespace nvenc11

}  // namespace ombra
